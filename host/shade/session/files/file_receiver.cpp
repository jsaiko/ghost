// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/file_receiver.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "gdp/error_codes.hpp"
#include "gdp/file_list.hpp"

#include <cstring>
#include <random>

namespace shade {

namespace {

// Bytes gathered before a write: few enough calls, little enough held. Well
// under libgdp's 1 MiB initial stream window, so the client never waits on
// a window this side is still holding for a write.
constexpr size_t kWriteChunk = 256 * 1024;
// Free space left over after the file, checked before accepting one: a
// disk filled to the last byte breaks the user's session.
constexpr uint64_t kSpaceMargin = 64ull << 20;
// "name (n).ext" candidates tried before giving up.
constexpr unsigned kMaxNumberedNames = 10000;
// Temporary names tried before giving up (they are random).
constexpr int kTempTries = 16;

const char *file_error_name(gdp::session::FileErrorCode code) {
	switch (code) {
	case gdp::session::FILE_ERROR_UNSUPPORTED: return "unsupported";
	case gdp::session::FILE_ERROR_BAD_NAME: return "bad name";
	case gdp::session::FILE_ERROR_NO_SPACE: return "no space";
	case gdp::session::FILE_ERROR_REFUSED: return "refused";
	case gdp::session::FILE_ERROR_WRITE_FAILED: return "write failed";
	case gdp::session::FILE_ERROR_SIZE_MISMATCH: return "size mismatch";
	default: return "unspecified";
	}
}

bool disk_full(DWORD error) {
	return error == ERROR_DISK_FULL || error == ERROR_HANDLE_DISK_FULL || error == ERROR_DISK_QUOTA_EXCEEDED;
}

// Renames the open file `handle` to `path`, never over an existing file:
// 0, or the Windows error (ERROR_ALREADY_EXISTS when the name is taken).
DWORD rename_no_replace(HANDLE handle, const std::wstring &path) {
	size_t name_bytes = path.size() * sizeof(wchar_t);
	std::vector<uint8_t> buf(sizeof(FILE_RENAME_INFO) + name_bytes);
	auto *info = reinterpret_cast<FILE_RENAME_INFO *>(buf.data());
	info->ReplaceIfExists = FALSE;
	info->RootDirectory = nullptr;
	info->FileNameLength = (DWORD)name_bytes;
	std::memcpy(info->FileName, path.data(), name_bytes);
	if (!SetFileInformationByHandle(handle, FileRenameInfo, info, (DWORD)buf.size())) {
		return GetLastError();
	}
	return 0;
}

} // namespace

FileReceiver::PartFile::~PartFile() {
	if (handle == INVALID_HANDLE_VALUE) {
		return;
	}
	if (!committed) {
		// Through the handle, which was opened with DELETE: no need to act as
		// the user again, wherever this runs.
		FILE_DISPOSITION_INFO dispose{TRUE};
		SetFileInformationByHandle(handle, FileDispositionInfo, &dispose, sizeof dispose);
	}
	CloseHandle(handle);
}

FileReceiver::FileReceiver(std::function<TokenRef()> user, std::function<void(uint64_t)> on_protocol_error)
	: user_(std::move(user)), on_protocol_error_(std::move(on_protocol_error)) {
	writer_ = std::thread([this] { writer_main(); });
}

FileReceiver::~FileReceiver() {
	if (!transfers_.empty()) {
		SHADE_LOG_INFO("file: %zu transfer(s) cancelled: the viewer went away", transfers_.size());
	}
	// Resets every stream still open and lets go of its file; a file the
	// writer still has a job for is deleted when that job is done with it.
	transfers_.clear();
	{
		std::lock_guard<std::mutex> lock(mutex_);
		stopping_ = true;
		jobs_.clear();
	}
	wake_.notify_one();
	writer_.join();
}

void FileReceiver::add_stream(std::unique_ptr<gdp::Stream> stream) {
	auto owned = std::make_unique<Transfer>();
	Transfer *t = owned.get();
	t->id = next_id_++;
	t->stream = std::move(stream);
	t->stream->on_data = [this, t](const uint8_t *data, size_t len) { handle_data(t, data, len); };
	t->stream->on_fin = [this, t] { handle_fin(t); };
	t->stream->on_reset = [this, t](uint64_t code) { handle_reset(t, code); };
	transfers_[t->id] = std::move(owned);
}

void FileReceiver::handle_data(Transfer *t, const uint8_t *data, size_t len) {
	if (!t->opened) {
		switch (t->reader.feed(data, len)) {
		case gdp::FileStreamReader::State::kWaiting:
			// The opening frame: nothing to write, so its window comes
			// straight back.
			t->stream->consume(len);
			return;
		case gdp::FileStreamReader::State::kError: protocol_error(t, t->reader.error_code()); return;
		case gdp::FileStreamReader::State::kOpened: break;
		}
		t->opened = true;
		// What came after the frame is whoever takes the stream's to give
		// back.
		std::vector<uint8_t> first = t->reader.take_data();
		t->stream->consume(len - first.size());
		handle_open(t, std::move(first));
		return;
	}
	if (!t->accepted) {
		// §7.12: not one byte before "accepted".
		protocol_error(t, static_cast<uint64_t>(gdp::ErrorCode::kMalformedFrame));
		return;
	}
	if (len > t->size - t->received) {
		fail(t, gdp::session::FILE_ERROR_SIZE_MISMATCH);
		return;
	}
	t->received += len;
	t->pending.insert(t->pending.end(), data, data + len);
	flush(t);
}

void FileReceiver::handle_fin(Transfer *t) {
	if (!t->accepted) {
		// Its direction is over before the offer was even whole, or before
		// the answer to it.
		protocol_error(t, static_cast<uint64_t>(gdp::ErrorCode::kMalformedFrame));
		return;
	}
	t->fin = true;
	if (t->received != t->size) {
		fail(t, gdp::session::FILE_ERROR_SIZE_MISMATCH);
		return;
	}
	flush(t);
	if (t->writing == 0 && t->pending.empty()) {
		finish(t);
	}
}

void FileReceiver::handle_reset(Transfer *t, uint64_t error_code) {
	if (t->accepted) {
		SHADE_LOG_INFO("file: \"%s\" cancelled by the viewer after %llu of %llu bytes (code %llu)", t->name.c_str(),
			(unsigned long long)t->received, (unsigned long long)t->size, (unsigned long long)error_code);
	}
	remove(t);
}

void FileReceiver::handle_open(Transfer *t, std::vector<uint8_t> first) {
	if (t->reader.kind() != gdp::kStreamKindFile) {
		// gdp-spec.md §2.2: a kind this host doesn't implement.
		SHADE_LOG_INFO("file: refusing a stream of kind \"%s\"", t->reader.kind().c_str());
		t->stream->reset(static_cast<uint64_t>(gdp::ErrorCode::kUnsupported));
		remove(t);
		return;
	}
	gdp::session::FileOpen open;
	if (!open.ParseFromString(t->reader.params())) {
		protocol_error(t, static_cast<uint64_t>(gdp::ErrorCode::kMalformedFrame));
		return;
	}
	// Not ours: the stream goes, the transfer that read it doesn't.
	if (open.has_answer() && on_answer) {
		std::unique_ptr<gdp::Stream> stream = std::move(t->stream);
		transfers_.erase(t->id);
		auto handler = on_answer;
		handler(std::move(stream), open.answer(), std::move(first));
		return;
	}
	if (!first.empty()) {
		// Requests and offers send nothing after the frame but a FIN.
		protocol_error(t, static_cast<uint64_t>(gdp::ErrorCode::kMalformedFrame));
		return;
	}
	if (open.has_request() && on_request) {
		std::unique_ptr<gdp::Stream> stream = std::move(t->stream);
		transfers_.erase(t->id);
		auto handler = on_request;
		handler(std::move(stream), open.request());
		return;
	}
	if (open.has_listing() && on_listing) {
		std::unique_ptr<gdp::Stream> stream = std::move(t->stream);
		transfers_.erase(t->id);
		auto handler = on_listing;
		handler(std::move(stream), open.listing());
		return;
	}
	if (!open.has_offer()) {
		refuse(t, gdp::session::FILE_ERROR_UNSUPPORTED);
		return;
	}
	handle_offer(t, open.offer());
}

void FileReceiver::handle_offer(Transfer *t, const gdp::session::FileOffer &offer) {
	t->name = offer.name();
	t->size = offer.size();
	t->modified_unix_ms = offer.modified_unix_ms();
	// Windows reads more into a name than §7.12 rules out ("a:b" is a stream
	// of "a", NUL is a device): those are refused, not mangled.
	if (!gdp::valid_file_name(t->name) || !gdp::windows_safe(t->name)) {
		refuse(t, gdp::session::FILE_ERROR_BAD_NAME);
		return;
	}
	t->user = user_ ? user_() : nullptr;
	if (!t->user) {
		SHADE_LOG_INFO("file: nobody is signed in to the session yet");
		refuse(t, gdp::session::FILE_ERROR_REFUSED);
		return;
	}
	t->directory = downloads_folder(t->user);
	if (t->directory.empty()) {
		refuse(t, gdp::session::FILE_ERROR_REFUSED);
		return;
	}

	Impersonation as_user(t->user);
	if (!as_user.ok()) {
		refuse(t, gdp::session::FILE_ERROR_REFUSED);
		return;
	}
	ULARGE_INTEGER free_bytes{};
	if (GetDiskFreeSpaceExW(t->directory.c_str(), &free_bytes, nullptr, nullptr) &&
		(free_bytes.QuadPart < kSpaceMargin || free_bytes.QuadPart - kSpaceMargin < t->size)) {
		refuse(t, gdp::session::FILE_ERROR_NO_SPACE);
		return;
	}
	// Hidden, next to where the file will end up, so the rename into place
	// never crosses a volume.
	std::random_device random;
	HANDLE handle = INVALID_HANDLE_VALUE;
	DWORD error = 0;
	for (int i = 0; i < kTempTries && handle == INVALID_HANDLE_VALUE; i++) {
		wchar_t suffix[16];
		swprintf(suffix, 16, L"%08x", random());
		std::wstring path = t->directory + L"\\.ghost-receiving-" + suffix;
		handle = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
			FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		error = handle == INVALID_HANDLE_VALUE ? GetLastError() : 0;
		if (error && error != ERROR_FILE_EXISTS) {
			break;
		}
	}
	if (handle == INVALID_HANDLE_VALUE) {
		SHADE_LOG_ERROR("file: can't create a file in %s: %s", to_utf8(t->directory).c_str(),
			win_error_text(error).c_str());
		refuse(t, gdp::session::FILE_ERROR_WRITE_FAILED);
		return;
	}
	t->part = std::make_shared<PartFile>();
	t->part->handle = handle;
	t->accepted = true;

	gdp::session::FileReply reply;
	reply.mutable_accepted();
	t->stream->send_message(reply);
	SHADE_LOG_INFO("file: receiving \"%s\" (%llu bytes)", t->name.c_str(), (unsigned long long)t->size);
}

void FileReceiver::flush(Transfer *t) {
	if (t->pending.empty() || (t->pending.size() < kWriteChunk && !t->fin)) {
		return;
	}
	WriteJob job;
	job.transfer = t->id;
	job.part = t->part;
	job.data.swap(t->pending);
	t->writing += job.data.size();
	{
		std::lock_guard<std::mutex> lock(mutex_);
		jobs_.push_back(std::move(job));
	}
	wake_.notify_one();
}

void FileReceiver::finish(Transfer *t) {
	PartFile &part = *t->part;
	std::string saved;
	DWORD error = 0;
	{
		Impersonation as_user(t->user);
		if (!as_user.ok()) {
			fail(t, gdp::session::FILE_ERROR_WRITE_FAILED);
			return;
		}
		for (unsigned n = 0; n < kMaxNumberedNames; n++) {
			std::string candidate = n == 0 ? t->name : gdp::numbered_file_name(t->name, n);
			error = rename_no_replace(part.handle, t->directory + L"\\" + from_utf8(candidate));
			if (error == 0) {
				saved = candidate;
				break;
			}
			if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) {
				break;
			}
		}
	}
	if (saved.empty()) {
		SHADE_LOG_ERROR("file: can't put \"%s\" in %s: %s", t->name.c_str(), to_utf8(t->directory).c_str(),
			win_error_text(error).c_str());
		fail(t, gdp::session::FILE_ERROR_WRITE_FAILED);
		return;
	}
	part.committed = true;
	// No longer hidden, and as old as the client's copy.
	FILE_BASIC_INFO basic{};
	basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
	if (t->modified_unix_ms > 0) {
		FILETIME ft = unix_ms_to_filetime(t->modified_unix_ms);
		basic.LastWriteTime.LowPart = ft.dwLowDateTime;
		basic.LastWriteTime.HighPart = (LONG)ft.dwHighDateTime;
	}
	if (!SetFileInformationByHandle(part.handle, FileBasicInfo, &basic, sizeof basic)) {
		SHADE_LOG_INFO("file: \"%s\" keeps its temporary attributes: %s", saved.c_str(),
			win_error_text(GetLastError()).c_str());
	}

	gdp::session::FileReply reply;
	reply.mutable_saved()->set_name(saved);
	reply.mutable_saved()->set_directory(to_utf8(t->directory));
	t->stream->send_message(reply);
	t->stream->send(nullptr, 0, true);
	if (saved == t->name) {
		SHADE_LOG_INFO("file: saved \"%s\" (%llu bytes)", saved.c_str(), (unsigned long long)t->size);
	} else {
		SHADE_LOG_INFO("file: saved \"%s\" as \"%s\" (%llu bytes)", t->name.c_str(), saved.c_str(),
			(unsigned long long)t->size);
	}
	remove(t);
}

void FileReceiver::refuse(Transfer *t, gdp::session::FileErrorCode code) {
	SHADE_LOG_INFO("file: refusing \"%s\": %s", t->name.c_str(), file_error_name(code));
	gdp::session::FileReply reply;
	reply.mutable_refused()->set_code(code);
	t->stream->send_message(reply);
	t->stream->send(nullptr, 0, true);
	remove(t);
}

void FileReceiver::fail(Transfer *t, gdp::session::FileErrorCode code) {
	SHADE_LOG_INFO("file: \"%s\" failed after %llu of %llu bytes: %s", t->name.c_str(),
		(unsigned long long)t->received, (unsigned long long)t->size, file_error_name(code));
	gdp::session::FileReply reply;
	reply.mutable_failed()->set_code(code);
	t->stream->send_message(reply);
	t->stream->send(nullptr, 0, true);
	remove(t);
}

void FileReceiver::protocol_error(Transfer *t, uint64_t error_code) {
	SHADE_LOG_ERROR("file: the viewer broke the file stream's protocol (closing with %llu)",
		(unsigned long long)error_code);
	auto on_protocol_error = on_protocol_error_;
	remove(t);
	if (on_protocol_error) {
		on_protocol_error(error_code);
	}
}

void FileReceiver::remove(Transfer *t) {
	// Our direction already ended with a FIN: the stream goes gracefully,
	// the reply still arrives and the client is only asked to stop sending.
	// Otherwise it is reset (gdp::Stream's destructor).
	transfers_.erase(t->id);
}

void FileReceiver::writer_main() {
	for (;;) {
		WriteJob job;
		{
			std::unique_lock<std::mutex> lock(mutex_);
			wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
			if (stopping_) {
				return;
			}
			job = std::move(jobs_.front());
			jobs_.pop_front();
		}
		DWORD error = 0;
		size_t done = 0;
		while (done < job.data.size()) {
			DWORD n = 0;
			DWORD want = (DWORD)(job.data.size() - done);
			if (!WriteFile(job.part->handle, job.data.data() + done, want, &n, nullptr)) {
				error = GetLastError();
				break;
			}
			done += n;
		}
		{
			std::lock_guard<std::mutex> lock(mutex_);
			done_.push_back({job.transfer, job.data.size(), error});
		}
		// `job` goes here, outside the lock: if its transfer was cancelled
		// meanwhile, this was the last hold on the file, which is deleted.
	}
}

void FileReceiver::poll() {
	std::vector<WriteDone> done;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (done_.empty()) {
			return;
		}
		done.swap(done_);
	}
	for (const WriteDone &d : done) {
		auto it = transfers_.find(d.transfer);
		if (it == transfers_.end()) {
			continue; // cancelled or failed meanwhile
		}
		Transfer *t = it->second.get();
		t->writing -= d.len;
		if (d.error) {
			SHADE_LOG_ERROR("file: writing \"%s\" failed: %s", t->name.c_str(), win_error_text(d.error).c_str());
			fail(t, disk_full(d.error) ? gdp::session::FILE_ERROR_NO_SPACE : gdp::session::FILE_ERROR_WRITE_FAILED);
			continue;
		}
		// On disk: the client may send that much more.
		t->stream->consume(d.len);
		if (t->fin && t->writing == 0 && t->pending.empty()) {
			finish(t);
		}
	}
}

} // namespace shade
