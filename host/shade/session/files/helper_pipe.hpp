// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// HelperPipe: one end of the channel between shade-session and its
// clipboard helper (proto/shade_files.proto): frames out on one pipe, in on
// the other. Sending is any thread's, one frame at a time; receiving
// belongs to one thread, which blocks.
#pragma once

#include <google/protobuf/message_lite.h>

#include <windows.h>

#include <mutex>

namespace shade {

class HelperPipe {
public:
	// The most either end sends in one frame: a listing of a large folder
	// (gdp::kMaxFileListTotal entries at most) is the biggest.
	static constexpr uint32_t kMaxFrame = 64u << 20;

	// Takes both handles. `max_receive`: the largest frame receive() takes.
	// shade-session holds what the helper sends (requests, a few bytes) far
	// below kMaxFrame: the helper runs as the user, and SYSTEM's memory isn't
	// theirs to fill.
	HelperPipe(HANDLE in, HANDLE out, uint32_t max_receive = kMaxFrame)
		: in_(in), out_(out), max_receive_(max_receive) {}
	~HelperPipe();
	HelperPipe(const HelperPipe &) = delete;
	HelperPipe &operator=(const HelperPipe &) = delete;

	// False once the other end is gone.
	bool send(const google::protobuf::MessageLite &msg);
	// Blocks for the next frame. False once the other end is gone, or on a
	// frame that is too big or doesn't parse.
	bool receive(google::protobuf::MessageLite *msg);

	// Closes the sending end: the other end's receive() sees the end of the
	// channel. send() fails from here on.
	void close_send();

private:
	bool read_exact(uint8_t *buf, size_t len);

	HANDLE in_;
	HANDLE out_;
	uint32_t max_receive_;
	std::mutex write_mutex_;
};

} // namespace shade
