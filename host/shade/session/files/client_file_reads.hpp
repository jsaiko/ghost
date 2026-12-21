// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// ClientFileReads: the viewer's copied files (gdp-spec.md §7.12,
// file-clipboard), read from a thread other than the session's. Any thread
// posts a request -- a file's bytes from an offset, or what is in a folder --
// and waits on the Read it gets back. The session's thread, the only one
// that touches the connection, asks the client for each in dispatch()
// (Requester: a FileFetch on the control stream) and moves the answer
// across when the client's answering stream comes (FileAnswer, answer()).
//
// What it is for: pasting the viewer's files in the session's Explorer,
// whose reads arrive from the clipboard helper (files_helper_link.hpp) on
// a thread of their own and wait on the network, which the session's
// thread never may.
//
// A file's bytes get their stream's window back (gdp::Stream::consume())
// only once the reading thread has taken them, so a slow paste target holds
// the client back rather than filling memory: what is buffered is at most
// the stream's window.
#pragma once

#include "gdp/file_transfer.hpp"
#include "gdp/framing.hpp"
#include "gdp/transport.hpp"
#include "session.pb.h"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace shade {

class ClientFileReads {
public:
	// An entry of one of the client's lists, or (file-share) with a
	// share_id, a path in one of its shared folders.
	struct Target {
		uint64_t list_id = 0;
		uint32_t index = 0;
		uint64_t share_id = 0;
		std::string path; // '/'-separated; "" the shared folder itself
	};

	struct Shared;

	// One request, for the thread that posted it. Destroying it cancels the
	// request. One thread at a time.
	class Read {
	public:
		explicit Read(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}
		~Read();
		Read(const Read &) = delete;
		Read &operator=(const Read &) = delete;

		// A file's next bytes, up to `n`, waiting up to `timeout_ms` for
		// some: how many came (> 0), 0 at the end of the file, -1 if the
		// request failed or nothing came in time.
		int64_t read(uint8_t *buf, size_t n, uint32_t timeout_ms);
		// A folder's listing, waiting up to `timeout_ms` for all of it.
		// False if the request failed or didn't finish in time.
		bool listing(std::vector<gdp::session::FileListing> *frames, uint32_t timeout_ms);

	private:
		std::shared_ptr<Shared> shared_;
	};

	// Asks the client for `target`: its bytes from `offset`, or with
	// `listing` what is in the folder, as fetch `id`. Answer with answer(id,
	// ...) once its stream comes, or fail(id).
	using Requester = std::function<void(uint64_t id, const Target &target, uint64_t offset, bool listing)>;

	explicit ClientFileReads(Requester requester);
	~ClientFileReads();
	ClientFileReads(const ClientFileReads &) = delete;
	ClientFileReads &operator=(const ClientFileReads &) = delete;

	// Any thread. After close(), what is posted fails at once.
	std::unique_ptr<Read> post(const Target &target, uint64_t offset);
	std::unique_ptr<Read> post_listing(const Target &target);

	// Session thread, every loop pass: asks the client for what was posted,
	// lets go what was cancelled, gives back the window of what was taken,
	// and fails requests the client hasn't answered within
	// gdp::kFileReplyTimeoutMs, or whose reader has waited that long for a
	// byte that hasn't come.
	void dispatch();
	// Fails everything, now and from here on: the viewer is gone. A reader
	// waiting returns at once.
	void close();

	// The client's answering stream for fetch `id`, and what came with its
	// opening frame (whose window hasn't been given back). Reset if the
	// fetch is no longer wanted.
	void answer(uint64_t id, std::unique_ptr<gdp::Stream> stream, std::vector<uint8_t> first);

	size_t active() const { return requests_.size(); }

private:
	struct Request;
	void data(uint64_t id, const uint8_t *bytes, size_t len);
	void fin(uint64_t id);
	void finish(uint64_t id, bool ok);
	void expire(uint64_t now_us);

	Requester requester_;
	// Any thread's: what was posted and not yet asked for, and whether the
	// viewer is gone.
	std::mutex posted_mutex_;
	std::vector<std::shared_ptr<Shared>> posted_;
	bool closed_ = false;
	// Session thread's.
	std::map<uint64_t, std::unique_ptr<Request>> requests_;
	uint64_t next_id_ = 1;
	uint64_t last_expiry_us_ = 0;
};

// What a Read and the session's thread share, under `mutex`.
struct ClientFileReads::Shared {
	Target target;
	uint64_t offset = 0;
	bool is_listing = false;

	std::mutex mutex;
	std::condition_variable changed;
	// The session thread's: bytes not yet taken (from `head` on), a
	// listing's frames, and how it ended.
	std::vector<uint8_t> bytes;
	size_t head = 0;
	std::vector<gdp::session::FileListing> frames;
	bool ended = false;
	bool failed = false;
	// The reader's: it let go, and how many bytes it took since the session
	// thread last gave their window back.
	bool cancelled = false;
	size_t taken = 0;
};

} // namespace shade
