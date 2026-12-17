// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The audio engine's own format, 32-bit float at 48 kHz, which the
// session's devices take as they are: stereo out, mono in.
#pragma once

#include <windows.h>

#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>

#include <cstdint>

#include "audio_ring.h"

namespace ghost_audio {

// With CoTaskMemAlloc, as IAudioEndpoint::GetFrameFormat and the device
// format properties hand it out; null if out of memory.
inline WAVEFORMATEXTENSIBLE* new_float_format(uint32_t channels)
{
    auto* f = static_cast<WAVEFORMATEXTENSIBLE*>(CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE)));
    if (!f) {
        return nullptr;
    }
    *f = {};
    f->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    f->Format.nChannels = static_cast<WORD>(channels);
    f->Format.nSamplesPerSec = kRingRate;
    f->Format.wBitsPerSample = 32;
    f->Format.nBlockAlign = static_cast<WORD>(channels * sizeof(float));
    f->Format.nAvgBytesPerSec = kRingRate * f->Format.nBlockAlign;
    f->Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    f->Samples.wValidBitsPerSample = 32;
    f->dwChannelMask = channels == 1 ? KSAUDIO_SPEAKER_MONO : KSAUDIO_SPEAKER_STEREO;
    f->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return f;
}

// The QPC in 100 ns units, as AE_CURRENT_POSITION wants it.
inline int64_t qpc_hns()
{
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<int64_t>(static_cast<double>(now.QuadPart) * 10'000'000 / freq.QuadPart);
}

}  // namespace ghost_audio
