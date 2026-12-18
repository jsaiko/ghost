// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/helper_pipe.hpp"

#include <cstring>
#include <string>
#include <vector>

namespace shade {

HelperPipe::~HelperPipe() {
	CloseHandle(in_);
	close_send();
}

bool HelperPipe::send(const google::protobuf::MessageLite &msg) {
	std::string body;
	if (!msg.SerializeToString(&body) || body.size() > kMaxFrame) {
		return false;
	}
	std::vector<uint8_t> frame(4 + body.size());
	uint32_t len = (uint32_t)body.size();
	for (int i = 0; i < 4; i++) {
		frame[i] = (uint8_t)(len >> (8 * i));
	}
	memcpy(frame.data() + 4, body.data(), body.size());
	std::lock_guard<std::mutex> lock(write_mutex_);
	if (!out_) {
		return false;
	}
	size_t done = 0;
	while (done < frame.size()) {
		DWORD n = 0;
		if (!WriteFile(out_, frame.data() + done, (DWORD)(frame.size() - done), &n, nullptr)) {
			return false;
		}
		done += n;
	}
	return true;
}

bool HelperPipe::read_exact(uint8_t *buf, size_t len) {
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

bool HelperPipe::receive(google::protobuf::MessageLite *msg) {
	uint8_t prefix[4];
	if (!read_exact(prefix, 4)) {
		return false;
	}
	uint32_t len = (uint32_t)prefix[0] | (uint32_t)prefix[1] << 8 | (uint32_t)prefix[2] << 16 |
				   (uint32_t)prefix[3] << 24;
	if (len > max_receive_) {
		return false;
	}
	std::string body(len, '\0');
	if (len && !read_exact(reinterpret_cast<uint8_t *>(body.data()), len)) {
		return false;
	}
	return msg->ParseFromString(body);
}

void HelperPipe::close_send() {
	std::lock_guard<std::mutex> lock(write_mutex_);
	if (out_) {
		CloseHandle(out_);
		out_ = nullptr;
	}
}

} // namespace shade
