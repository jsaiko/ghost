// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/audio/audio_pipeline.hpp"

#include "audio/audio_ring.h"
#include "common/log.hpp"
#include "gdp/clock.hpp"

#include <sddl.h>

#include <opus/opus.h>

namespace shade {

namespace {

// A second of packets: more means nobody is sending them.
constexpr size_t kMaxQueued = 100;
// How often the ring is read: twice a processing pass of the engine's.
constexpr DWORD kPollMs = 5;
// The audio engine, LocalService, writes the ring; only SYSTEM else.
constexpr wchar_t kRingSddl[] = L"D:P(A;;GA;;;SY)(A;;GRGW;;;LS)";

} // namespace

AudioPipeline::AudioPipeline() = default;

AudioPipeline::~AudioPipeline() {
	if (stop_) {
		SetEvent(stop_);
	}
	if (thread_.joinable()) {
		thread_.join();
	}
	if (stop_) {
		CloseHandle(stop_);
	}
	if (ring_) {
		UnmapViewOfFile(ring_);
	}
	if (mapping_) {
		CloseHandle(mapping_);
	}
	if (encoder_) {
		opus_encoder_destroy(encoder_);
	}
}

bool AudioPipeline::open(std::string *error) {
	// RESTRICTED_LOWDELAY: no look-ahead, for a live stream; as wraith's.
	int err = 0;
	encoder_ = opus_encoder_create((opus_int32)format_.sample_rate_hz, (int)format_.channels,
		OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
	if (err != OPUS_OK || !encoder_) {
		encoder_ = nullptr;
		*error = std::string("cannot open the Opus encoder: ") + opus_strerror(err);
		return false;
	}
	opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(64000 * (int)format_.channels));

	DWORD session = 0;
	ProcessIdToSessionId(GetCurrentProcessId(), &session);
	wchar_t name[64];
	ghost_audio::ring_name(name, session);
	PSECURITY_DESCRIPTOR sd = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kRingSddl, SDDL_REVISION_1, &sd, nullptr)) {
		*error = "cannot make the audio ring's security descriptor: " + std::to_string(GetLastError());
		return false;
	}
	SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
	mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, (DWORD)ghost_audio::kRingBytes, name);
	DWORD created = GetLastError();
	LocalFree(sd);
	if (!mapping_) {
		*error = "cannot make the audio ring: " + std::to_string(created);
		return false;
	}
	ring_ = static_cast<ghost_audio::RingHeader *>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, 0));
	if (!ring_) {
		*error = "cannot map the audio ring: " + std::to_string(GetLastError());
		return false;
	}
	if (created != ERROR_ALREADY_EXISTS) {
		ring_->rate = ghost_audio::kRingRate;
		ring_->channels = ghost_audio::kRingChannels;
		ring_->frames = ghost_audio::kRingFrames;
		ring_->write.store(0);
		ring_->magic = ghost_audio::kRingMagic;
	} else if (ring_->magic != ghost_audio::kRingMagic || ring_->rate != ghost_audio::kRingRate ||
			   ring_->channels != ghost_audio::kRingChannels || ring_->frames != ghost_audio::kRingFrames) {
		// The audio engine still holds the last session process's ring:
		// it's taken over as it is, but this one isn't one.
		*error = "the existing audio ring is not one of ours";
		return false;
	}

	stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	thread_ = std::thread([this] { run(); });
	SHADE_LOG_INFO("audio: reading the session's output from the ring (%s)",
		created == ERROR_ALREADY_EXISTS ? "taken over" : "new");
	return true;
}

void AudioPipeline::run() {
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
	const float *samples = ghost_audio::ring_samples(ring_);
	const uint64_t ring_frames = ghost_audio::kRingFrames;
	uint64_t read = ring_->write.load(std::memory_order_acquire);
	uint64_t frames_read = 0;
	bool logged_first = false;
	while (WaitForSingleObject(stop_, kPollMs) == WAIT_TIMEOUT) {
		uint64_t write = ring_->write.load(std::memory_order_acquire);
		if (write < read || write - read > ring_frames) {
			// Fell a whole ring behind (or the writer started over): what's
			// there now is all that's left.
			read = write > ring_frames / 2 ? write - ring_frames / 2 : 0;
			pending_.clear();
		}
		bool encoding = encoding_.load();
		while (read < write) {
			uint64_t at = read % ring_frames;
			uint64_t n = write - read;
			if (n > ring_frames - at) {
				n = ring_frames - at;
			}
			if (encoding) {
				encode(samples + at * ghost_audio::kRingChannels, (size_t)n);
			}
			read += n;
			frames_read += n;
		}
		if (!encoding) {
			pending_.clear();
		}
		if (!logged_first && frames_read > 0) {
			logged_first = true;
			SHADE_LOG_INFO("audio: the session is playing");
		}
	}
}

void AudioPipeline::encode(const float *pcm, size_t frames) {
	pending_.insert(pending_.end(), pcm, pcm + frames * ghost_audio::kRingChannels);
	size_t frame_samples = format_.samples_per_frame_all_channels();
	size_t pos = 0;
	while (pending_.size() - pos >= frame_samples) {
		Packet packet;
		packet.data.resize(4000);
		int n = opus_encode_float(encoder_, pending_.data() + pos, (int)format_.samples_per_frame(),
			packet.data.data(), (opus_int32)packet.data.size());
		pos += frame_samples;
		if (n < 0) {
			SHADE_LOG_DEBUG("audio: opus_encode_float: %s", opus_strerror(n));
			continue;
		}
		packet.data.resize((size_t)n);
		packet.capture_us = (int64_t)gdp::monotonic_us();
		std::lock_guard<std::mutex> lock(queue_mutex_);
		if (queue_.size() >= kMaxQueued) {
			queue_.pop_front();
		}
		queue_.push_back(std::move(packet));
	}
	pending_.erase(pending_.begin(), pending_.begin() + (ptrdiff_t)pos);
}

bool AudioPipeline::pop(Packet *out) {
	std::lock_guard<std::mutex> lock(queue_mutex_);
	if (queue_.empty()) {
		return false;
	}
	*out = std::move(queue_.front());
	queue_.pop_front();
	return true;
}

} // namespace shade
