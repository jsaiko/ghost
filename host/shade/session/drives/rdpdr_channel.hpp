// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// shade's end of the RDPDR static virtual channel (rdpdr_client.hpp): a
// message-mode pipe ghost-wrds made when TermService opened the channel
// (wrds/connection.cpp), duplicated into this process by ghostd.exe, one
// PDU a message. A thread of its own reads it.
//
// Whether TermService frames a static channel's data in CHANNEL_PDU_HEADERs
// for its server isn't documented for a protocol provider: the first PDU
// tells, and each one is unwrapped and wrapped to match.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace shade {

class RdpdrChannel {
public:
	// `on_pdu` with each PDU and `on_closed` once the other end has gone,
	// both from the reading thread.
	using OnPdu = std::function<void(const uint8_t *data, size_t len)>;

	// Takes `pipe` (overlapped).
	RdpdrChannel(HANDLE pipe, OnPdu on_pdu, std::function<void()> on_closed);
	~RdpdrChannel();
	RdpdrChannel(const RdpdrChannel &) = delete;
	RdpdrChannel &operator=(const RdpdrChannel &) = delete;

	// Any thread; false once the channel is closed.
	bool send(const std::vector<uint8_t> &pdu);
	bool open() const { return open_; }

private:
	void read_loop();
	bool write(const uint8_t *data, size_t len);

	HANDLE pipe_;
	HANDLE stop_;
	OnPdu on_pdu_;
	std::function<void()> on_closed_;
	std::atomic<bool> open_{true};
	// Whether TermService wraps PDUs in a CHANNEL_PDU_HEADER; known from the
	// first one.
	std::atomic<int> framed_{-1};
	std::mutex write_mutex_;
	std::thread reader_;
};

} // namespace shade
