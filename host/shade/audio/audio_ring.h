// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The two rings between a GDP session's audio engine and shade-session,
// each a section named for the Windows session, both made by shade-session
// (SYSTEM) for the audio engine (LocalService) to map:
//
// - Global\ghost-audio-<session id>: what the session's output device
//   plays, 32-bit float, 48 kHz stereo. ghost-audio.dll, in the audio
//   engine, writes each processing pass into it while the device plays;
//   shade-session reads it.
// - Global\ghost-mic-<session id>: the viewer's microphone, 32-bit float,
//   48 kHz mono. shade-session writes what it decodes; ghost-audio.dll
//   reads it while the session's microphone records.
//
// The writer never waits: a reader that falls more than the ring behind
// skips ahead. Both sides only ever move their own position; the frames
// between read and write are the reader's.
//
// Shared by ghost-audio (system libraries only) and shade-session.
#pragma once

#include <atomic>
#include <cstdint>
#include <cwchar>

namespace ghost_audio {

constexpr uint32_t kRingMagic = 0x47415231;     // "GAR1"
constexpr uint32_t kMicRingMagic = 0x474D5231;  // "GMR1"
constexpr uint32_t kRingRate = 48000;
constexpr uint32_t kRingChannels = 2;
constexpr uint32_t kMicRingChannels = 1;
// Half a second: far more than a reader polling every few milliseconds
// lags.
constexpr uint32_t kRingFrames = kRingRate / 2;

struct RingHeader {
    uint32_t magic;
    uint32_t rate;
    uint32_t channels;
    uint32_t frames;  // the ring's length, in frames
    // Frames written since the ring was made; the next one goes at
    // write % frames. Only the writer moves it, after the frames are in.
    std::atomic<uint64_t> write;
    uint64_t reserved[3];
};
static_assert(std::atomic<uint64_t>::is_always_lock_free, "the ring needs lock-free 64-bit atomics");

constexpr size_t kRingBytes = sizeof(RingHeader) + size_t{kRingFrames} * kRingChannels * sizeof(float);
constexpr size_t kMicRingBytes = sizeof(RingHeader) + size_t{kRingFrames} * kMicRingChannels * sizeof(float);

inline float* ring_samples(RingHeader* h)
{
    return reinterpret_cast<float*>(h + 1);
}

inline const float* ring_samples(const RingHeader* h)
{
    return reinterpret_cast<const float*>(h + 1);
}

inline void ring_name(wchar_t (&out)[64], unsigned long session)
{
    swprintf_s(out, L"Global\\ghost-audio-%lu", session);
}

inline void mic_ring_name(wchar_t (&out)[64], unsigned long session)
{
    swprintf_s(out, L"Global\\ghost-mic-%lu", session);
}

}  // namespace ghost_audio
