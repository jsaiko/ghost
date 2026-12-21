// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/file_sender.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "gdp/clock.hpp"
#include "gdp/file_transfer.hpp"
#include "gdp/framing.hpp"

#include <algorithm>

namespace shade {

namespace {

// Read pieces: few calls, small against the window.
constexpr size_t kReadChunk = 256 * 1024;
// RTT samples at most this often.
constexpr uint64_t kSampleIntervalUs = 50000;

void send_refused(gdp::Stream &stream, gdp::session::FileErrorCode code) {
	gdp::session::FileReply reply;
	reply.mutable_refused()->set_code(code);
	stream.send_message(reply);
	stream.send(nullptr, 0, true);
}

} // namespace

void FileWindow::update(uint32_t rtt_us, uint64_t now_us) {
	if (rtt_us == 0) {
		return;
	}
	base_rtt_us_ = base_rtt_us_ == 0 ? rtt_us : std::min(base_rtt_us_, rtt_us);
	if (rtt_us > base_rtt_us_ + kTargetDelayUs) {
		// At most once a round trip: one queue, one cut.
		if (decreased_ && now_us - last_decrease_us_ < rtt_us) {
			return;
		}
		bytes_ = std::max(kMinimum, bytes_ / 2);
		last_decrease_us_ = now_us;
		decreased_ = true;
	} else {
		bytes_ = std::min(kMaximum, bytes_ + kStep);
	}
}

FileSender::OpenFile::~OpenFile() {
	if (handle != INVALID_HANDLE_VALUE) {
		CloseHandle(handle);
	}
}

FileSender::FileSender(std::function<TokenRef()> user, std::function<uint32_t()> rtt_us,
	std::function<bool()> video_queue_clear)
	: user_(std::move(user)), rtt_us_(std::move(rtt_us)), video_queue_clear_(std::move(video_queue_clear)) {
	reader_ = std::thread([this] { reader_main(); });
}

FileSender::~FileSender() {
	// Whatever is still going is reset (gdp::Stream's destructor).
	transfers_.clear();
	{
		std::lock_guard<std::mutex> lock(mutex_);
		stopping_ = true;
		jobs_.clear();
	}
	wake_.notify_one();
	reader_.join();
}

void FileSender::set_list(const std::vector<std::string> &paths, bool tree, ListReady ready) {
	uint64_t id = ++requested_list_;
	TokenRef user = paths.empty() ? nullptr : user_();
	if (!paths.empty() && !user) {
		SHADE_LOG_INFO("file: %zu file(s) copied, but nobody is signed in to list them as", paths.size());
	}
	folders_.run<gdp::LocalFileList>(
		[id, paths, tree, user] {
			// Listed as the user, or not at all: nothing goes to the viewer
			// that they couldn't open themselves.
			Impersonation as_user(user);
			if (!as_user.ok()) {
				return gdp::LocalFileList::build(id, {}, tree);
			}
			return gdp::LocalFileList::build(id, paths, tree);
		},
		[this, id, n_paths = paths.size(), ready = std::move(ready)](gdp::LocalFileList files) {
			if (id != requested_list_) {
				return; // the user copied something else while this was read
			}
			uint64_t now = gdp::monotonic_us();
			auto latest = lists_.find(list_id_);
			if (latest != lists_.end()) {
				latest->second.replaced_us = now;
			}
			list_id_ = id;
			List &list = lists_[id];
			list.files = std::move(files);
			list.last_used_us = now;
			if (list.files.size() == 0 && n_paths > 0) {
				SHADE_LOG_INFO("file: none of the %zu copied file(s) could be listed as the session's user", n_paths);
			}
			if (list.files.size() > 0) {
				SHADE_LOG_INFO("file: the clipboard holds %d copied file(s) for the viewer (%zu entries listed)",
					(int)std::count_if(list.files.listing().files().begin(), list.files.listing().files().end(),
						[](const gdp::session::FileListEntry &e) { return e.parent() == 0; }),
					list.files.size());
			}
			expire_lists(now);
			ready(list.files.listing());
		});
}

void FileSender::expire_lists(uint64_t now_us) {
	// An earlier list lasts kKeptListUs past whichever came later: being
	// replaced, or its last request. Past kKeptLists of them, the one read
	// from least recently goes first.
	std::vector<std::pair<uint64_t, uint64_t>> earlier; // (last active, id)
	std::vector<uint64_t> gone;
	for (const auto &[id, list] : lists_) {
		if (list.replaced_us == 0) {
			continue; // the latest
		}
		uint64_t active = std::max(list.replaced_us, list.last_used_us);
		if (now_us - active >= kKeptListUs) {
			gone.push_back(id);
		} else {
			earlier.emplace_back(active, id);
		}
	}
	if (earlier.size() > kKeptLists) {
		std::sort(earlier.begin(), earlier.end());
		for (size_t i = 0; i < earlier.size() - kKeptLists; i++) {
			gone.push_back(earlier[i].second);
		}
	}
	for (uint64_t id : gone) {
		lists_.erase(id);
	}
}

FileSender::List *FileSender::use_list(uint64_t list_id) {
	uint64_t now = gdp::monotonic_us();
	expire_lists(now);
	auto it = lists_.find(list_id);
	if (it == lists_.end()) {
		return nullptr;
	}
	it->second.last_used_us = now;
	return &it->second;
}

void FileSender::serve_listing(std::unique_ptr<gdp::Stream> stream, const gdp::session::FileListingRequest &request) {
	uint32_t index = request.index();
	List *list = use_list(request.list_id());
	if (!list || !list->files.is_directory(index)) {
		send_refused(*stream, gdp::session::FILE_ERROR_GONE);
		return;
	}
	if (list->files.listed(index)) {
		send_listing(*stream, list->files, index);
		return;
	}
	TokenRef user = user_();
	if (!user) {
		send_refused(*stream, gdp::session::FILE_ERROR_READ_FAILED);
		return;
	}
	// Dropped once answered: our side ended with the FIN, so the frames
	// still go. A reset by the viewer meanwhile just makes that a no-op.
	std::shared_ptr<gdp::Stream> held(std::move(stream));
	uint64_t list_id = request.list_id();
	folders_.run<std::vector<gdp::LocalEntry>>(
		[path = list->files.path(index), user] {
			Impersonation as_user(user);
			return as_user.ok() ? gdp::read_local_folder(path) : std::vector<gdp::LocalEntry>();
		},
		[this, held, list_id, index](std::vector<gdp::LocalEntry> entries) {
			List *list = use_list(list_id);
			if (!list || !list->files.add_folder(index, entries)) {
				send_refused(*held, gdp::session::FILE_ERROR_GONE);
				return;
			}
			send_listing(*held, list->files, index);
		});
}

void FileSender::send_listing(gdp::Stream &stream, gdp::LocalFileList &list, uint32_t index) {
	std::vector<gdp::session::FileListing> frames;
	if (!list.list_folder(index, &frames)) {
		send_refused(stream, gdp::session::FILE_ERROR_GONE);
		return;
	}
	for (auto &frame : frames) {
		gdp::session::FileReply reply;
		*reply.mutable_listing() = std::move(frame);
		stream.send_message(reply);
	}
	stream.send(nullptr, 0, true);
}

void FileSender::serve(std::unique_ptr<gdp::Stream> stream, const gdp::session::FileRequest &request) {
	uint32_t index = request.index();
	List *kept = use_list(request.list_id());
	if (!kept || index >= kept->files.size() || kept->files.is_directory(index)) {
		refuse(std::move(stream), gdp::session::FILE_ERROR_GONE);
		return;
	}
	const std::string &path = kept->files.path(index);
	bool top_level = kept->files.is_top_level(index);
	auto file = std::make_shared<OpenFile>();
	DWORD error = 0;
	{
		TokenRef user = user_();
		Impersonation as_user(user);
		if (!as_user.ok()) {
			refuse(std::move(stream), gdp::session::FILE_ERROR_READ_FAILED);
			return;
		}
		// Only what was copied itself may be reached through a link: a file
		// inside a copied folder that became one since it was listed is
		// opened as the link, and refused below.
		file->handle = CreateFileW(from_utf8(path).c_str(), GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
			FILE_FLAG_SEQUENTIAL_SCAN | (top_level ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
		error = file->handle == INVALID_HANDLE_VALUE ? GetLastError() : 0;
	}
	BY_HANDLE_FILE_INFORMATION info{};
	bool usable = !error && GetFileInformationByHandle(file->handle, &info) &&
		!(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
		GetFileType(file->handle) == FILE_TYPE_DISK;
	if (!usable) {
		bool gone = !error || error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
		SHADE_LOG_INFO("file: can't send \"%s\": %s", path.c_str(),
			error ? win_error_text(error).c_str() : "not a file");
		refuse(std::move(stream), gone ? gdp::session::FILE_ERROR_GONE : gdp::session::FILE_ERROR_READ_FAILED);
		return;
	}

	auto owned = std::make_unique<Transfer>();
	Transfer *t = owned.get();
	t->id = next_transfer_++;
	t->stream = std::move(stream);
	t->file = std::move(file);
	t->name = kept->files.listing().files((int)index).name();
	// gdp-spec.md §7.12: from `offset`, `length` bytes (0: to the end), cut
	// short at the end of the file; an offset past it is no bytes at all.
	uint64_t file_size = (uint64_t)info.nFileSizeHigh << 32 | info.nFileSizeLow;
	t->start = std::min<uint64_t>(request.offset(), file_size);
	uint64_t left = file_size - t->start;
	t->size = request.length() == 0 ? left : std::min<uint64_t>(request.length(), left);

	gdp::session::FileReply reply;
	auto *sending = reply.mutable_sending();
	sending->set_name(t->name);
	sending->set_size(t->size);
	sending->set_modified_unix_ms(filetime_to_unix_ms(info.ftLastWriteTime));
	sending->set_offset(t->start);
	sending->set_file_size(file_size);
	std::vector<uint8_t> frame;
	gdp::encode_frame(reply, &frame);
	t->header = frame.size();
	t->stream->send(frame.data(), frame.size(), t->size == 0);

	// The viewer sends nothing after its request but its FIN.
	t->stream->on_data = [](const uint8_t *, size_t) {};
	t->stream->on_fin = [] {};
	t->stream->on_reset = [this, t](uint64_t) {
		SHADE_LOG_INFO("file: the viewer stopped \"%s\" after %llu of %llu bytes", t->name.c_str(),
			(unsigned long long)t->acked, (unsigned long long)t->size);
		remove(t);
	};
	t->stream->on_acked = [this, t](uint64_t total) { acknowledged(t, total); };
	if (t->start == 0 && t->size == file_size) {
		SHADE_LOG_INFO("file: sending \"%s\" (%llu bytes)", t->name.c_str(), (unsigned long long)t->size);
	} else {
		SHADE_LOG_INFO("file: sending \"%s\" bytes %llu-%llu of %llu", t->name.c_str(),
			(unsigned long long)t->start, (unsigned long long)(t->start + t->size), (unsigned long long)file_size);
	}
	if (t->size == 0) {
		return; // its FIN went with the reply; the stream goes gracefully
	}
	transfers_[t->id] = std::move(owned);
	pump();
}

void FileSender::refuse(std::unique_ptr<gdp::Stream> stream, gdp::session::FileErrorCode code) {
	send_refused(*stream, code);
	// Dropped here: our side ended with the FIN, so the reply still goes.
}

void FileSender::acknowledged(Transfer *t, uint64_t total) {
	uint64_t file_bytes = total > t->header ? total - t->header : 0;
	t->acked = std::max(t->acked, std::min(file_bytes, t->size));
	uint64_t now = gdp::monotonic_us();
	if (now - last_sample_us_ >= kSampleIntervalUs) {
		last_sample_us_ = now;
		window_.update(rtt_us_(), now);
	}
	pump();
}

uint64_t FileSender::in_flight() const {
	uint64_t total = 0;
	for (const auto &[id, t] : transfers_) {
		total += t->asked - std::min(t->acked, t->asked);
	}
	return total;
}

void FileSender::pump() {
	// The video first: file data queued now would only wait in front of its
	// frames. poll() tries again on the loop's next pass.
	if (transfers_.empty() || !video_queue_clear_()) {
		return;
	}
	for (auto &[id, t] : transfers_) {
		if (t->reading || t->asked >= t->size) {
			continue;
		}
		uint64_t flying = in_flight();
		if (flying >= window_.bytes()) {
			break;
		}
		size_t len = (size_t)std::min<uint64_t>({kReadChunk, t->size - t->asked, window_.bytes() - flying});
		ReadJob job{t->id, t->file, t->start + t->asked, len};
		t->asked += len;
		t->reading = true;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			jobs_.push_back(std::move(job));
		}
		wake_.notify_one();
	}
}

void FileSender::poll() {
	folders_.dispatch();
	drain_reads();
	pump();
}

void FileSender::drain_reads() {
	std::vector<ReadDone> done;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		done.swap(done_);
	}
	for (ReadDone &d : done) {
		auto it = transfers_.find(d.transfer);
		if (it == transfers_.end()) {
			continue; // cancelled meanwhile
		}
		Transfer *t = it->second.get();
		t->reading = false;
		if (d.short_read) {
			// The file shrank, or a read failed: what was promised in
			// FileSending can't be kept.
			SHADE_LOG_ERROR("file: \"%s\" ended early while being sent; resetting it", t->name.c_str());
			t->stream->reset(0);
			remove(t);
			continue;
		}
		t->sent += d.data.size();
		bool last = t->sent == t->size;
		t->stream->send(d.data.data(), d.data.size(), last);
		if (last) {
			SHADE_LOG_INFO("file: sent \"%s\" (%llu bytes)", t->name.c_str(), (unsigned long long)t->size);
			remove(t); // gracefully: the FIN is in
		}
	}
}

void FileSender::remove(Transfer *t) {
	transfers_.erase(t->id);
}

void FileSender::reader_main() {
	for (;;) {
		ReadJob job;
		{
			std::unique_lock<std::mutex> lock(mutex_);
			wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
			if (stopping_) {
				return;
			}
			job = std::move(jobs_.front());
			jobs_.pop_front();
		}
		ReadDone done{job.transfer, std::vector<uint8_t>(job.len), false};
		size_t got = 0;
		while (got < job.len) {
			// A positioned read on a handle opened for synchronous I/O: the
			// handle's own position is never relied on.
			OVERLAPPED at{};
			uint64_t offset = job.offset + got;
			at.Offset = (DWORD)offset;
			at.OffsetHigh = (DWORD)(offset >> 32);
			DWORD n = 0;
			if (!ReadFile(job.file->handle, done.data.data() + got, (DWORD)(job.len - got), &n, &at) || n == 0) {
				break;
			}
			got += n;
		}
		done.short_read = got < job.len;
		std::lock_guard<std::mutex> lock(mutex_);
		done_.push_back(std::move(done));
	}
}

} // namespace shade
