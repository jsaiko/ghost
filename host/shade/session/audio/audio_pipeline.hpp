// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The session's audio, the host's side of gdp-spec.md §10: what Windows
// plays on the session's output device, "Remote Audio (Ghost)"
// (ghost-audio.dll, audio/dllmain.cpp), encoded as Opus in 10 ms packets
// while a viewer is attached, for the main loop to send.
//
// The audio engine writes what it plays into a ring this makes for the
// Windows session (audio/audio_ring.h); a thread of its own reads it.
// Nothing plays while nothing is being played: the engine stops the
// device, and no packets come.
#pragma once

#include "gdp/audio_format.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct OpusEncoder;

namespace ghost_audio {
struct RingHeader;
}

namespace shade {

class AudioPipeline {
public:
	struct Packet {
		std::vector<uint8_t> data; // one Opus packet
		int64_t capture_us = 0;    // gdp::monotonic_us() of its last sample
	};

	AudioPipeline();
	~AudioPipeline();

	AudioPipeline(const AudioPipeline &) = delete;
	AudioPipeline &operator=(const AudioPipeline &) = delete;

	// Opens the encoder and the session's ring, and starts reading it.
	bool open(std::string *error);

	// Whether what Windows plays is encoded and queued: only while a viewer
	// is attached. Otherwise it's skipped as it comes.
	void set_encoding(bool encoding) { encoding_.store(encoding); }

	const gdp::AudioFormat &format() const { return format_; }

	// The next packet to send, if any. Main thread.
	bool pop(Packet *out);

private:
	void run();
	void encode(const float *pcm, size_t frames);

	gdp::AudioFormat format_;
	OpusEncoder *encoder_ = nullptr;
	std::atomic<bool> encoding_{false};

	HANDLE mapping_ = nullptr;
	ghost_audio::RingHeader *ring_ = nullptr;
	HANDLE stop_ = nullptr;
	std::thread thread_;

	// The reading thread's: samples short of a whole packet.
	std::vector<float> pending_;

	std::mutex queue_mutex_;
	std::deque<Packet> queue_;
};

} // namespace shade
