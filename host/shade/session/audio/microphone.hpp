// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The session's microphone, the host's side of gdp-spec.md §10.1: Opus
// packets the viewer captured arrive on datagram channel 0x03 and come out
// of the session's recording device, "Remote Microphone (Ghost)"
// (ghost-audio.dll, audio/capture_endpoint.hpp).
//
// This decodes them, concealing a short gap with Opus packet loss
// concealment, into the session's mic ring (audio/audio_ring.h), which the
// audio engine reads while something records. The jitter buffer is the
// reader's: it keeps a few packets behind what this writes.
#pragma once

#include "gdp/audio_format.hpp"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct OpusDecoder;

namespace ghost_audio {
struct RingHeader;
}

namespace shade {

class Microphone {
public:
	Microphone() = default;
	~Microphone();

	Microphone(const Microphone &) = delete;
	Microphone &operator=(const Microphone &) = delete;

	// Opens the decoder and makes the session's mic ring.
	bool open(std::string *error);

	// SessionAccept.microphone: what the viewer encodes to.
	const gdp::AudioFormat &format() const { return format_; }

	// One Opus packet off the wire, seq as sent. Main thread. A late or
	// duplicate packet is dropped; a gap is concealed.
	void on_packet(uint16_t seq, const uint8_t *data, size_t len);

	// A new viewer: its seq starts at 0.
	void reset();

private:
	void write(const float *pcm, size_t frames);

	gdp::AudioFormat format_ = gdp::microphone_format();
	OpusDecoder *decoder_ = nullptr;
	bool have_seq_ = false;
	uint16_t expected_seq_ = 0;
	std::vector<float> pcm_;
	uint64_t packets_ = 0;

	HANDLE mapping_ = nullptr;
	ghost_audio::RingHeader *ring_ = nullptr;
};

} // namespace shade
