// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/drives/share_fs.hpp"

#include <algorithm>

namespace shade {

namespace {

// A file's bytes through ClientFileReads: one request, read on in order,
// and a new one wherever a read seeks to.
class ClientReader : public ShareFs::Reader {
public:
	ClientReader(std::shared_ptr<ClientFileReads> reads, ClientFileReads::Target target)
		: reads_(std::move(reads)), target_(std::move(target)) {}

	int64_t read(uint64_t offset, uint8_t *buf, size_t n) override {
		if (!read_ || offset != position_) {
			read_ = reads_->post(target_, offset);
			position_ = offset;
		}
		size_t got = 0;
		while (got < n) {
			int64_t k = read_->read(buf + got, n - got, ClientShareFs::kReadTimeoutMs);
			if (k < 0) {
				read_.reset(); // the next read asks again
				return got ? static_cast<int64_t>(got) : -1;
			}
			if (k == 0) {
				break; // the end of the file
			}
			got += static_cast<size_t>(k);
		}
		position_ += got;
		return static_cast<int64_t>(got);
	}

private:
	std::shared_ptr<ClientFileReads> reads_;
	ClientFileReads::Target target_;
	std::unique_ptr<ClientFileReads::Read> read_;
	uint64_t position_ = 0;
};

} // namespace

void ClientShareFs::set_reads(std::shared_ptr<ClientFileReads> reads) {
	std::lock_guard<std::mutex> lock(mutex_);
	reads_ = std::move(reads);
	listings_.clear();
}

void ClientShareFs::forget(uint64_t share_id) {
	std::lock_guard<std::mutex> lock(mutex_);
	for (auto it = listings_.begin(); it != listings_.end();) {
		it = it->first.first == share_id ? listings_.erase(it) : std::next(it);
	}
}

std::shared_ptr<ClientFileReads> ClientShareFs::reads() {
	std::lock_guard<std::mutex> lock(mutex_);
	return reads_;
}

bool ClientShareFs::list(uint64_t share_id, const std::string &path, std::vector<ShareEntry> *entries) {
	const auto now = std::chrono::steady_clock::now();
	std::shared_ptr<ClientFileReads> reads;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		auto it = listings_.find({share_id, path});
		if (it != listings_.end() && now - it->second.at < kListingAge) {
			*entries = it->second.entries;
			return true;
		}
		reads = reads_;
	}
	if (!reads) {
		return false;
	}
	ClientFileReads::Target target;
	target.share_id = share_id;
	target.path = path;
	std::vector<gdp::session::FileListing> frames;
	if (!reads->post_listing(target)->listing(&frames, kReadTimeoutMs)) {
		return false;
	}
	entries->clear();
	for (const gdp::session::FileListing &frame : frames) {
		for (const gdp::session::FileListEntry &e : frame.files()) {
			entries->push_back({e.name(), e.size(), e.modified_unix_ms(), e.directory()});
		}
	}
	std::lock_guard<std::mutex> lock(mutex_);
	if (reads_ == reads) { // not a viewer gone meanwhile
		listings_[{share_id, path}] = {*entries, now};
	}
	return true;
}

std::unique_ptr<ShareFs::Reader> ClientShareFs::open(uint64_t share_id, const std::string &path) {
	std::shared_ptr<ClientFileReads> r = reads();
	if (!r) {
		return nullptr;
	}
	ClientFileReads::Target target;
	target.share_id = share_id;
	target.path = path;
	return std::make_unique<ClientReader>(std::move(r), std::move(target));
}

} // namespace shade
