// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/drives/rdpdr_channel.hpp"

#include "common/log.hpp"

#include <cstring>
#include <string>

namespace shade {

namespace {

// CHANNEL_PDU_HEADER ([MS-RDPBCGR] 2.2.6.1.1): the message's whole length,
// then flags.
constexpr size_t kHeader = 8;
constexpr uint32_t kFirst = 0x1;
constexpr uint32_t kLast = 0x2;

bool is_rdpdr(const uint8_t *p, size_t n) {
	return n >= 4 && p[0] == 0x72 && p[1] == 0x44; // RDPDR_CTYP_CORE, "rD"
}

uint32_t u32_at(const uint8_t *p) {
	uint32_t v;
	std::memcpy(&v, p, 4);
	return v;
}

std::string hex(const uint8_t *p, size_t n) {
	static const char kDigits[] = "0123456789abcdef";
	std::string s;
	for (size_t i = 0; i < n && i < 24; ++i) {
		s += kDigits[p[i] >> 4];
		s += kDigits[p[i] & 15];
	}
	return s;
}

} // namespace

RdpdrChannel::RdpdrChannel(HANDLE pipe, OnPdu on_pdu, std::function<void()> on_closed)
	: pipe_(pipe), stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr)), on_pdu_(std::move(on_pdu)),
	  on_closed_(std::move(on_closed)) {
	reader_ = std::thread([this] { read_loop(); });
}

RdpdrChannel::~RdpdrChannel() {
	SetEvent(stop_);
	CancelIoEx(pipe_, nullptr);
	if (reader_.joinable()) {
		reader_.join();
	}
	CloseHandle(pipe_);
	CloseHandle(stop_);
}

void RdpdrChannel::read_loop() {
	OVERLAPPED ov{};
	ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	std::vector<uint8_t> buf(64 * 1024);
	std::vector<uint8_t> message;  // one message, as it comes in pieces
	std::vector<uint8_t> chunks;   // a framed PDU, as it comes in chunks
	for (;;) {
		ResetEvent(ov.hEvent);
		DWORD n = 0;
		BOOL ok = ReadFile(pipe_, buf.data(), (DWORD)buf.size(), nullptr, &ov);
		DWORD error = ok ? ERROR_SUCCESS : GetLastError();
		if (!ok && error == ERROR_IO_PENDING) {
			HANDLE waits[] = {ov.hEvent, stop_};
			if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
				CancelIoEx(pipe_, &ov);
				GetOverlappedResult(pipe_, &ov, &n, TRUE);
				break;
			}
			ok = GetOverlappedResult(pipe_, &ov, &n, FALSE);
			error = ok ? ERROR_SUCCESS : GetLastError();
		} else if (ok) {
			GetOverlappedResult(pipe_, &ov, &n, FALSE);
		}
		if (!ok && error != ERROR_MORE_DATA) {
			if (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
				SHADE_LOG_INFO("drives: the RDPDR channel closed (%lu)", error);
			}
			break;
		}
		message.insert(message.end(), buf.begin(), buf.begin() + n);
		if (error == ERROR_MORE_DATA) {
			continue; // the rest of this message
		}
		const uint8_t *p = message.data();
		size_t len = message.size();
		if (framed_ < 0) {
			SHADE_LOG_INFO("drives: the RDPDR channel's first message: %zu bytes, %s", len, hex(p, len).c_str());
			framed_ = !is_rdpdr(p, len) && len > kHeader && is_rdpdr(p + kHeader, len - kHeader) ? 1 : 0;
			if (framed_) {
				SHADE_LOG_INFO("drives: TermService frames the channel's data in CHANNEL_PDU_HEADERs");
			}
		}
		if (framed_ == 1) {
			if (len < kHeader) {
				message.clear();
				continue;
			}
			uint32_t flags = u32_at(p + 4);
			if (flags & kFirst) {
				chunks.clear();
			}
			chunks.insert(chunks.end(), p + kHeader, p + len);
			if (flags & kLast) {
				on_pdu_(chunks.data(), chunks.size());
				chunks.clear();
			}
		} else if (len) {
			on_pdu_(p, len);
		}
		message.clear();
	}
	CloseHandle(ov.hEvent);
	open_ = false;
	if (on_closed_) {
		on_closed_();
	}
}

bool RdpdrChannel::send(const std::vector<uint8_t> &pdu) {
	if (!open_) {
		return false;
	}
	std::lock_guard<std::mutex> lock(write_mutex_);
	if (framed_ != 1) {
		return write(pdu.data(), pdu.size());
	}
	std::vector<uint8_t> framed(kHeader + pdu.size());
	uint32_t length = (uint32_t)pdu.size();
	uint32_t flags = kFirst | kLast;
	std::memcpy(framed.data(), &length, 4);
	std::memcpy(framed.data() + 4, &flags, 4);
	std::memcpy(framed.data() + kHeader, pdu.data(), pdu.size());
	return write(framed.data(), framed.size());
}

bool RdpdrChannel::write(const uint8_t *data, size_t len) {
	OVERLAPPED ov{};
	ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	DWORD n = 0;
	BOOL ok = WriteFile(pipe_, data, (DWORD)len, nullptr, &ov);
	if (!ok && GetLastError() == ERROR_IO_PENDING) {
		HANDLE waits[] = {ov.hEvent, stop_};
		if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
			CancelIoEx(pipe_, &ov);
		}
		ok = GetOverlappedResult(pipe_, &ov, &n, TRUE);
	} else if (ok) {
		ok = GetOverlappedResult(pipe_, &ov, &n, TRUE);
	}
	CloseHandle(ov.hEvent);
	if (!ok) {
		SHADE_LOG_ERROR("drives: writing to the RDPDR channel failed: %lu", GetLastError());
	}
	return ok && n == len;
}

} // namespace shade
