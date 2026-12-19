// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/audio/microphone.hpp"

#include "audio/audio_ring.h"
#include "common/log.hpp"

#include <sddl.h>

#include <opus/opus.h>

#include <cstring>

namespace shade {

namespace {

// A gap longer than this is a restart or a long outage, not loss worth
// concealing frame by frame (as wraith's microphone source).
constexpr int kMaxConcealFrames = 5;
// The audio engine, LocalService, reads the ring; only SYSTEM else.
constexpr wchar_t kRingSddl[] = L"D:P(A;;GA;;;SY)(A;;GR;;;LS)";

} // namespace

Microphone::~Microphone() {
	if (ring_) {
		UnmapViewOfFile(ring_);
	}
	if (mapping_) {
		CloseHandle(mapping_);
	}
	if (decoder_) {
		opus_decoder_destroy(decoder_);
	}
}

bool Microphone::open(std::string *error) {
	if (format_.channels != ghost_audio::kMicRingChannels || format_.sample_rate_hz != ghost_audio::kRingRate) {
		*error = "the microphone's format is not the mic ring's";
		return false;
	}
	int err = 0;
	decoder_ = opus_decoder_create((opus_int32)format_.sample_rate_hz, (int)format_.channels, &err);
	if (err != OPUS_OK || !decoder_) {
		decoder_ = nullptr;
		*error = std::string("cannot open the Opus decoder: ") + opus_strerror(err);
		return false;
	}
	pcm_.resize(format_.samples_per_frame_all_channels());

	DWORD session = 0;
	ProcessIdToSessionId(GetCurrentProcessId(), &session);
	wchar_t name[64];
	ghost_audio::mic_ring_name(name, session);
	PSECURITY_DESCRIPTOR sd = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kRingSddl, SDDL_REVISION_1, &sd, nullptr)) {
		*error = "cannot make the mic ring's security descriptor: " + std::to_string(GetLastError());
		return false;
	}
	SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
	mapping_ =
		CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, (DWORD)ghost_audio::kMicRingBytes, name);
	DWORD created = GetLastError();
	LocalFree(sd);
	if (!mapping_) {
		*error = "cannot make the mic ring: " + std::to_string(created);
		return false;
	}
	ring_ = static_cast<ghost_audio::RingHeader *>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, 0));
	if (!ring_) {
		*error = "cannot map the mic ring: " + std::to_string(GetLastError());
		return false;
	}
	if (created != ERROR_ALREADY_EXISTS) {
		ring_->rate = ghost_audio::kRingRate;
		ring_->channels = ghost_audio::kMicRingChannels;
		ring_->frames = ghost_audio::kRingFrames;
		ring_->write.store(0);
		ring_->magic = ghost_audio::kMicRingMagic;
	} else if (ring_->magic != ghost_audio::kMicRingMagic || ring_->rate != ghost_audio::kRingRate ||
			   ring_->channels != ghost_audio::kMicRingChannels || ring_->frames != ghost_audio::kRingFrames) {
		*error = "the existing mic ring is not one of ours";
		return false;
	}
	// Taken over, the audio engine's reader goes on from where it was.
	SHADE_LOG_INFO("microphone: writing the viewer's microphone to the mic ring (%s)",
		created == ERROR_ALREADY_EXISTS ? "taken over" : "new");
	return true;
}

void Microphone::reset() {
	if (!decoder_) {
		return;
	}
	opus_decoder_ctl(decoder_, OPUS_RESET_STATE);
	have_seq_ = false;
	packets_ = 0;
}

void Microphone::on_packet(uint16_t seq, const uint8_t *data, size_t len) {
	if (!decoder_ || !ring_) {
		return;
	}
	const int frame = (int)format_.samples_per_frame();
	if (have_seq_) {
		int16_t delta = (int16_t)(seq - expected_seq_);
		if (delta < 0) {
			return; // late or duplicate: its slot has gone by as concealment
		}
		if (delta > kMaxConcealFrames) {
			// Too long a gap to paper over: start the stream afresh.
			opus_decoder_ctl(decoder_, OPUS_RESET_STATE);
		} else {
			for (int16_t k = 0; k < delta; k++) {
				if (opus_decode_float(decoder_, nullptr, 0, pcm_.data(), frame, 0) == frame) {
					write(pcm_.data(), (size_t)frame);
				}
			}
		}
	}
	int n = opus_decode_float(decoder_, data, (opus_int32)len, pcm_.data(), frame, 0);
	if (n != frame) {
		return; // malformed: dropped (gdp-spec.md §3.2)
	}
	have_seq_ = true;
	expected_seq_ = (uint16_t)(seq + 1);
	write(pcm_.data(), (size_t)frame);
	if (packets_++ == 0) {
		SHADE_LOG_INFO("microphone: the viewer is sending its microphone");
	}
}

void Microphone::write(const float *pcm, size_t frames) {
	float *samples = ghost_audio::ring_samples(ring_);
	const uint64_t ring_frames = ghost_audio::kRingFrames;
	uint64_t w = ring_->write.load(std::memory_order_relaxed);
	for (size_t done = 0; done < frames;) {
		uint64_t at = (w + done) % ring_frames;
		size_t n = frames - done;
		if (n > ring_frames - at) {
			n = (size_t)(ring_frames - at);
		}
		std::memcpy(samples + at, pcm + done, n * sizeof(float));
		done += n;
	}
	ring_->write.store(w + frames, std::memory_order_release);
}

} // namespace shade
