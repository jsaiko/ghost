// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/service_channel.hpp"

#include "common/log.hpp"
#include "gdp/framing.hpp"

#include <vector>

namespace shade {

namespace {

// Control frames are a few dozen bytes; anything much bigger is a broken
// peer.
constexpr uint32_t kMaxFrame = 64 * 1024;

} // namespace

ServiceChannel::ServiceChannel() {
	in_ = GetStdHandle(STD_INPUT_HANDLE);
	out_ = GetStdHandle(STD_OUTPUT_HANDLE);
}

ServiceChannel::~ServiceChannel() {
	if (watcher_.joinable()) {
		// The watcher blocks in ReadFile until the service closes our stdin;
		// at exit there's nothing to wait for.
		watcher_.detach();
	}
}

bool ServiceChannel::read_exact(uint8_t *buf, size_t len) {
	while (len > 0) {
		DWORD got = 0;
		if (!ReadFile(in_, buf, (DWORD)len, &got, nullptr) || got == 0) {
			return false;
		}
		buf += got;
		len -= got;
	}
	return true;
}

bool ServiceChannel::read_init(control::SessionInit *out, std::string *error) {
	uint8_t prefix[4];
	if (!read_exact(prefix, 4)) {
		*error = "the service closed the channel before SessionInit";
		return false;
	}
	uint32_t len = (uint32_t)prefix[0] | (uint32_t)prefix[1] << 8 | (uint32_t)prefix[2] << 16 |
				   (uint32_t)prefix[3] << 24;
	if (len > kMaxFrame) {
		*error = "oversized frame from the service";
		return false;
	}
	std::vector<uint8_t> body(len);
	if (len && !read_exact(body.data(), len)) {
		*error = "the service closed the channel mid-frame";
		return false;
	}
	control::ServiceToSession msg;
	if (!msg.ParseFromArray(body.data(), (int)len) || !msg.has_init()) {
		*error = "the service's first frame is not a SessionInit";
		return false;
	}
	*out = msg.init();
	return true;
}

void ServiceChannel::send(const control::SessionToService &msg) {
	std::vector<uint8_t> frame;
	if (!gdp::encode_frame(msg, &frame)) {
		return;
	}
	std::lock_guard<std::mutex> lock(write_mutex_);
	const uint8_t *p = frame.data();
	size_t left = frame.size();
	while (left > 0) {
		DWORD wrote = 0;
		if (!WriteFile(out_, p, (DWORD)left, &wrote, nullptr) || wrote == 0) {
			SHADE_LOG_DEBUG("cannot write to the service: %lu", GetLastError());
			return;
		}
		p += wrote;
		left -= wrote;
	}
}

void ServiceChannel::watch(std::function<void()> on_closed) {
	watcher_ = std::thread([this, on_closed = std::move(on_closed)] {
		// Nothing more is expected from the service; any read returning
		// means it went away (or broke the protocol, which ends us too).
		uint8_t buf[256];
		DWORD got = 0;
		while (ReadFile(in_, buf, sizeof buf, &got, nullptr) && got > 0) {
		}
		on_closed();
	});
}

} // namespace shade
