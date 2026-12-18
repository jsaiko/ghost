// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The host's end of file transfer (gdp-spec.md §7.12): every "file" stream
// the viewer opens, from its offer to the file in the user's Downloads
// folder. Streams that are requests for the host's copied files, or
// answers to its fetches of the client's, are handed on.
//
// A file is written to a hidden temporary file next to where it will end
// up, by a thread of its own so a slow disk never stalls the loop that also
// encodes the desktop, and renamed into place -- never over an existing
// file -- once every byte is down. The stream's receive window is handed
// back only as bytes reach the disk (gdp::Stream::consume()), so a disk
// slower than the network holds the client back instead of filling memory.
//
// Creating and renaming the file are done as the session's user
// (user_token.hpp), so the file is theirs and lands only where they may
// write; the writes go through the handle that opened it.
#pragma once

#include "gdp/file_transfer.hpp"
#include "gdp/transport.hpp"
#include "session.pb.h"
#include "session/files/user_token.hpp"

#include <windows.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace shade {

class FileReceiver {
public:
	// `user`: whose Downloads folder files go to, asked at each offer (a
	// viewer can attach before anyone has signed in to the session); null
	// refuses the offer. `on_protocol_error` gets the gdp-spec.md §12 code
	// to close the connection with when the client breaks §7.12 (a
	// malformed or oversized opening frame, bytes before "accepted"). Called
	// from inside a stream callback: the caller must close later, not from
	// inside it.
	FileReceiver(std::function<TokenRef()> user, std::function<void(uint64_t error_code)> on_protocol_error);
	// Cancels whatever is still arriving; its partial files are deleted.
	~FileReceiver();

	FileReceiver(const FileReceiver &) = delete;
	FileReceiver &operator=(const FileReceiver &) = delete;

	// An additional stream the viewer opened (gdp::Connection::on_stream).
	void add_stream(std::unique_ptr<gdp::Stream> stream);

	// What the writer finished. Every pass of the session's loop.
	void poll();

	// A stream whose FileOpen is a request for a copied file goes here, its
	// callbacks still this receiver's until it sets its own. Unset, requests
	// are refused as unsupported.
	std::function<void(std::unique_ptr<gdp::Stream>, const gdp::session::FileRequest &)> on_request;
	// Likewise a request for a folder's contents (file-clipboard).
	std::function<void(std::unique_ptr<gdp::Stream>, const gdp::session::FileListingRequest &)> on_listing;
	// And the client's answer to a FileFetch (file-clipboard): its FileReply
	// and any bytes follow the opening frame at once, and those that came
	// with it are `data`, whose window hasn't been handed back yet.
	std::function<void(std::unique_ptr<gdp::Stream>, const gdp::session::FileAnswer &, std::vector<uint8_t> data)>
		on_answer;

	size_t active_transfers() const { return transfers_.size(); }

private:
	// A temporary file being written. Shared with the writer thread's queued
	// jobs, so a cancelled transfer's file is deleted only once no write to
	// it is still pending -- whichever side lets go last does it.
	struct PartFile {
		HANDLE handle = INVALID_HANDLE_VALUE;
		bool committed = false; // renamed into place: keep it
		~PartFile();
	};

	struct Transfer {
		uint64_t id = 0;
		std::unique_ptr<gdp::Stream> stream;
		gdp::FileStreamReader reader;
		bool opened = false;   // the opening frame is in
		bool accepted = false;
		bool fin = false;
		std::string name;
		uint64_t size = 0;
		int64_t modified_unix_ms = 0;
		TokenRef user;
		std::wstring directory;
		std::shared_ptr<PartFile> part;
		uint64_t received = 0;        // file bytes off the wire
		std::vector<uint8_t> pending; // received, not yet handed to the writer
		uint64_t writing = 0;         // handed to the writer, not yet written
	};

	struct WriteJob {
		uint64_t transfer = 0;
		std::shared_ptr<PartFile> part;
		std::vector<uint8_t> data;
	};
	struct WriteDone {
		uint64_t transfer = 0;
		size_t len = 0;
		DWORD error = 0; // 0 on success
	};

	void handle_data(Transfer *t, const uint8_t *data, size_t len);
	void handle_fin(Transfer *t);
	void handle_reset(Transfer *t, uint64_t error_code);
	// The StreamOpen is in, with `first`, what followed it: refuse, hand it
	// on, or accept and start the file.
	void handle_open(Transfer *t, std::vector<uint8_t> first);
	void handle_offer(Transfer *t, const gdp::session::FileOffer &offer);
	// Hands what has piled up to the writer: once there is enough for a
	// write worth making, or everything once the FIN is in.
	void flush(Transfer *t);
	// Every byte is on disk: rename into place, answer "saved".
	void finish(Transfer *t);
	void refuse(Transfer *t, gdp::session::FileErrorCode code);
	void fail(Transfer *t, gdp::session::FileErrorCode code);
	void protocol_error(Transfer *t, uint64_t error_code);
	// Drops the transfer: its stream is let go (gracefully once our side
	// ended with a FIN, else reset) and its partial file deleted.
	void remove(Transfer *t);

	void writer_main();

	std::function<TokenRef()> user_;
	std::function<void(uint64_t)> on_protocol_error_;

	std::map<uint64_t, std::unique_ptr<Transfer>> transfers_;
	uint64_t next_id_ = 1;

	// The writer thread: jobs in, completions out to poll().
	std::thread writer_;
	std::mutex mutex_;
	std::condition_variable wake_;
	std::deque<WriteJob> jobs_;
	std::vector<WriteDone> done_;
	bool stopping_ = false;
};

} // namespace shade
