// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// shade's end of its channel to ghostd.exe (proto/shade_control.proto):
// frames in on stdin, frames out on stdout. Used under -S, when the service
// started this process; logs stay on stderr.
#pragma once

#include "shade_control.pb.h"

#include <windows.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace shade {

class ServiceChannel {
public:
	ServiceChannel();
	~ServiceChannel();

	// Blocks for the service's SessionInit, the first frame. False if stdin
	// closes first or carries something else.
	bool read_init(control::SessionInit *out, std::string *error);

	void send(const control::SessionToService &msg);

	// After read_init: watches stdin on a thread of its own and calls, from
	// that thread, `on_input` with each SessionInput, `on_channel` with each
	// SessionChannel, and `on_end` once, with the service's SessionEnd, or
	// with null when stdin closes -- the service is gone.
	void watch(std::function<void(const control::SessionEnd *end)> on_end,
		std::function<void(const control::SessionInput &input)> on_input,
		std::function<void(const control::SessionChannel &channel)> on_channel);

private:
	bool read_exact(uint8_t *buf, size_t len);
	bool read_frame(control::ServiceToSession *out, std::string *error);

	HANDLE in_ = nullptr;
	HANDLE out_ = nullptr;
	std::mutex write_mutex_;
	std::thread watcher_;
};

} // namespace shade
