// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/client_file_reads.hpp"

#include "gdp/clock.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace shade {

namespace {

constexpr uint64_t kReplyTimeoutUs = gdp::kFileReplyTimeoutMs * 1000ull;
// How often dispatch() looks for requests gone quiet.
constexpr uint64_t kExpiryIntervalUs = 1'000'000;

} // namespace

struct ClientFileReads::Request {
	std::shared_ptr<Shared> shared;
	std::unique_ptr<gdp::Stream> stream;
	uint64_t deadline_us = 0;      // waiting for the answer until then; 0 once it came
	uint64_t last_progress_us = 0; // when bytes last came or were taken
	// A file's bytes: one FileReply, then raw bytes.
	gdp::FrameThenRawReader reader{gdp::kMaxFileOpenFrameSize};
	uint64_t fed = 0;
	bool replied = false;
	uint64_t size = 0;
	uint64_t received = 0;
	// A listing: FileReply frames until FIN.
	gdp::FrameReader frames;
};

ClientFileReads::Read::~Read() {
	std::lock_guard<std::mutex> lock(shared_->mutex);
	shared_->cancelled = true;
}

int64_t ClientFileReads::Read::read(uint8_t *buf, size_t n, uint32_t timeout_ms) {
	Shared &s = *shared_;
	std::unique_lock<std::mutex> lock(s.mutex);
	s.changed.wait_for(lock, std::chrono::milliseconds(timeout_ms),
		[&] { return s.head < s.bytes.size() || s.ended || s.failed; });
	if (s.head < s.bytes.size()) {
		// What came before a failure is still the file's: it goes first.
		size_t k = std::min(n, s.bytes.size() - s.head);
		std::memcpy(buf, s.bytes.data() + s.head, k);
		s.head += k;
		s.taken += k;
		if (s.head == s.bytes.size()) {
			s.bytes.clear();
			s.head = 0;
		}
		return static_cast<int64_t>(k);
	}
	return s.ended && !s.failed ? 0 : -1;
}

bool ClientFileReads::Read::listing(std::vector<gdp::session::FileListing> *frames, uint32_t timeout_ms) {
	Shared &s = *shared_;
	std::unique_lock<std::mutex> lock(s.mutex);
	s.changed.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return s.ended || s.failed; });
	if (!s.ended || s.failed) {
		return false;
	}
	*frames = std::move(s.frames);
	s.frames.clear();
	return true;
}

ClientFileReads::ClientFileReads(Requester requester) : requester_(std::move(requester)) {}

ClientFileReads::~ClientFileReads() {
	close();
}

std::unique_ptr<ClientFileReads::Read> ClientFileReads::post(const Target &target, uint64_t offset) {
	auto shared = std::make_shared<Shared>();
	shared->target = target;
	shared->offset = offset;
	std::lock_guard<std::mutex> lock(posted_mutex_);
	if (closed_) {
		shared->failed = true;
	} else {
		posted_.push_back(shared);
	}
	return std::make_unique<Read>(std::move(shared));
}

std::unique_ptr<ClientFileReads::Read> ClientFileReads::post_listing(const Target &target) {
	auto shared = std::make_shared<Shared>();
	shared->target = target;
	shared->is_listing = true;
	std::lock_guard<std::mutex> lock(posted_mutex_);
	if (closed_) {
		shared->failed = true;
	} else {
		posted_.push_back(shared);
	}
	return std::make_unique<Read>(std::move(shared));
}

void ClientFileReads::dispatch() {
	std::vector<std::shared_ptr<Shared>> posted;
	{
		std::lock_guard<std::mutex> lock(posted_mutex_);
		posted.swap(posted_);
	}
	uint64_t now = gdp::monotonic_us();
	for (std::shared_ptr<Shared> &shared : posted) {
		{
			std::lock_guard<std::mutex> lock(shared->mutex);
			if (shared->cancelled) {
				continue; // let go before it was asked for
			}
		}
		uint64_t id = next_id_++;
		auto req = std::make_unique<Request>();
		req->shared = shared;
		req->deadline_us = now + kReplyTimeoutUs;
		req->last_progress_us = now;
		requests_[id] = std::move(req);
		requester_(id, shared->target, shared->offset, shared->is_listing);
	}

	std::vector<uint64_t> cancelled;
	for (auto &[id, req] : requests_) {
		size_t taken = 0;
		{
			std::lock_guard<std::mutex> lock(req->shared->mutex);
			if (req->shared->cancelled) {
				cancelled.push_back(id);
				continue;
			}
			taken = req->shared->taken;
			req->shared->taken = 0;
		}
		if (taken > 0) {
			req->last_progress_us = now;
			if (req->stream) {
				req->stream->consume(taken);
			}
		}
	}
	for (uint64_t id : cancelled) {
		auto it = requests_.find(id);
		if (it->second->stream) {
			it->second->stream->reset(0);
		}
		requests_.erase(it);
	}
	if (now - last_expiry_us_ >= kExpiryIntervalUs) {
		last_expiry_us_ = now;
		expire(now);
	}
}

void ClientFileReads::expire(uint64_t now_us) {
	std::vector<uint64_t> late;
	for (const auto &[id, req] : requests_) {
		if (req->deadline_us != 0) {
			if (now_us >= req->deadline_us) {
				late.push_back(id);
			}
			continue;
		}
		if (now_us < req->last_progress_us + kReplyTimeoutUs) {
			continue;
		}
		// Silent this long: late if its reader is waiting on it, not just
		// slow to take what came.
		std::lock_guard<std::mutex> lock(req->shared->mutex);
		if (req->shared->is_listing || req->shared->head == req->shared->bytes.size()) {
			late.push_back(id);
		}
	}
	for (uint64_t id : late) {
		auto it = requests_.find(id);
		if (it != requests_.end() && it->second->stream) {
			it->second->stream->reset(0);
		}
		finish(id, false);
	}
}

void ClientFileReads::close() {
	std::vector<std::shared_ptr<Shared>> posted;
	{
		std::lock_guard<std::mutex> lock(posted_mutex_);
		closed_ = true;
		posted.swap(posted_);
	}
	for (std::shared_ptr<Shared> &shared : posted) {
		std::lock_guard<std::mutex> lock(shared->mutex);
		shared->failed = true;
		shared->changed.notify_all();
	}
	while (!requests_.empty()) {
		auto it = requests_.begin();
		if (it->second->stream) {
			it->second->stream->reset(0);
		}
		finish(it->first, false);
	}
}

void ClientFileReads::answer(uint64_t id, std::unique_ptr<gdp::Stream> stream, std::vector<uint8_t> first) {
	auto it = requests_.find(id);
	if (it == requests_.end() || it->second->stream) {
		stream->reset(0); // given up on, or answered twice (§7.12)
		return;
	}
	stream->on_data = [this, id](const uint8_t *d, size_t len) { data(id, d, len); };
	stream->on_fin = [this, id] { fin(id); };
	stream->on_reset = [this, id](uint64_t) { finish(id, false); };
	it->second->stream = std::move(stream);
	if (!first.empty()) {
		data(id, first.data(), first.size());
	}
}

void ClientFileReads::data(uint64_t id, const uint8_t *bytes, size_t len) {
	auto it = requests_.find(id);
	if (it == requests_.end()) {
		return;
	}
	Request &req = *it->second;
	Shared &shared = *req.shared;
	req.last_progress_us = gdp::monotonic_us();

	if (shared.is_listing) {
		req.stream->consume(len);
		gdp::session::FileReply reply;
		bool refused = false;
		std::vector<gdp::session::FileListing> got;
		bool ok = req.frames.feed_and_drain(bytes, len, &reply, [&] {
			req.deadline_us = 0;
			if (!reply.has_listing()) {
				refused = true; // refused, or not a listing at all
				return false;
			}
			got.push_back(std::move(*reply.mutable_listing()));
			return true;
		});
		if (!ok || refused) {
			finish(id, false);
			return;
		}
		std::lock_guard<std::mutex> lock(shared.mutex);
		for (gdp::session::FileListing &l : got) {
			shared.frames.push_back(std::move(l));
		}
		return;
	}

	req.fed += len;
	gdp::FrameThenRawReader::State state = req.reader.feed(bytes, len);
	if (state == gdp::FrameThenRawReader::State::kError) {
		finish(id, false);
		return;
	}
	if (state != gdp::FrameThenRawReader::State::kFramed) {
		return;
	}
	std::vector<uint8_t> raw = req.reader.take_data();
	if (!req.replied) {
		req.replied = true;
		req.deadline_us = 0;
		req.stream->consume(static_cast<size_t>(req.fed - raw.size())); // the reply frame
		gdp::session::FileReply reply;
		// A FileFetch names its offset; the client answers from it.
		if (!reply.ParseFromString(req.reader.frame()) || !reply.has_sending() ||
			reply.sending().offset() != shared.offset) {
			finish(id, false); // refused, or not what was asked for
			return;
		}
		req.size = reply.sending().size();
	}
	if (raw.empty()) {
		return;
	}
	if (req.received + raw.size() > req.size) {
		finish(id, false); // more than it said
		return;
	}
	req.received += raw.size();
	std::lock_guard<std::mutex> lock(shared.mutex);
	if (shared.head > 0 && shared.head >= shared.bytes.size() / 2) {
		shared.bytes.erase(shared.bytes.begin(), shared.bytes.begin() + static_cast<ptrdiff_t>(shared.head));
		shared.head = 0;
	}
	shared.bytes.insert(shared.bytes.end(), raw.begin(), raw.end());
	shared.changed.notify_all();
}

void ClientFileReads::fin(uint64_t id) {
	auto it = requests_.find(id);
	if (it == requests_.end()) {
		return;
	}
	const Request &req = *it->second;
	if (req.shared->is_listing) {
		finish(id, req.deadline_us == 0); // at least one frame
	} else {
		finish(id, req.replied && req.received == req.size);
	}
}

void ClientFileReads::finish(uint64_t id, bool ok) {
	auto it = requests_.find(id);
	if (it == requests_.end()) {
		return;
	}
	std::unique_ptr<Request> req = std::move(it->second);
	requests_.erase(it);
	{
		std::lock_guard<std::mutex> lock(req->shared->mutex);
		req->shared->ended = true;
		req->shared->failed = !ok;
		req->shared->changed.notify_all();
	}
	// The stream goes with the request: gracefully once the client finished,
	// else reset.
}

} // namespace shade
