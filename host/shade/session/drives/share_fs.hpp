// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The viewer's shared folders (gdp-spec.md §7.12, file-share) as drive
// redirection reads them (rdpdr_client.hpp): what is in a folder, and a
// file's bytes. ShareFs is what the protocol needs; ClientShareFs answers
// it from the viewer, through ClientFileReads (a FileFetch by share_id and
// path for each), and keeps each listing for a few seconds, as wraith's
// FUSE mount does, since Explorer asks the same folder over and over.
//
// Any thread; calls wait on the network.
#pragma once

#include "session/files/client_file_reads.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace shade {

// One entry of a shared folder.
struct ShareEntry {
	std::string name; // UTF-8, §7.12's name rules
	uint64_t size = 0;
	int64_t modified_unix_ms = 0; // 0: unknown
	bool directory = false;
};

class ShareFs {
public:
	// Reads one file, from wherever it is asked to.
	class Reader {
	public:
		virtual ~Reader() = default;
		// Up to `n` bytes from `offset`, fewer only at the end of the file:
		// how many, or -1 if the read failed.
		virtual int64_t read(uint64_t offset, uint8_t *buf, size_t n) = 0;
	};

	virtual ~ShareFs() = default;
	// What is in folder `path` ('/'-separated, "" the shared folder itself)
	// of share `share_id`; false if it can't be listed.
	virtual bool list(uint64_t share_id, const std::string &path, std::vector<ShareEntry> *entries) = 0;
	virtual std::unique_ptr<Reader> open(uint64_t share_id, const std::string &path) = 0;
};

class ClientShareFs : public ShareFs {
public:
	// How long a listing is answered from memory.
	static constexpr std::chrono::seconds kListingAge{5};
	// How long a read waits for the viewer's next bytes.
	static constexpr uint32_t kReadTimeoutMs = 2 * gdp::kFileReplyTimeoutMs;

	// The viewer's, while one with file-share is attached; null fails
	// everything. Forgets the listings.
	void set_reads(std::shared_ptr<ClientFileReads> reads);
	// Share `share_id` is gone: its listings with it.
	void forget(uint64_t share_id);

	bool list(uint64_t share_id, const std::string &path, std::vector<ShareEntry> *entries) override;
	std::unique_ptr<Reader> open(uint64_t share_id, const std::string &path) override;

private:
	struct Listing {
		std::vector<ShareEntry> entries;
		std::chrono::steady_clock::time_point at;
	};

	std::shared_ptr<ClientFileReads> reads();

	std::mutex mutex_;
	std::shared_ptr<ClientFileReads> reads_;
	std::map<std::pair<uint64_t, std::string>, Listing> listings_;
};

} // namespace shade
