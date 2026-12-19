// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The session's audio devices as MMDevAPI asks for them: the enumerator
// GetTSAudioEndpointEnumeratorForSession hands out, its collections, the
// devices and their property stores ("Implementing a Custom Audio Endpoint
// Enumerator", Microsoft Learn). COM-like, not COM: reference counted, but
// never created or freed through COM, and nothing outlives them.
//
// Two devices: the session's output, "Remote Audio (Ghost)", and its
// microphone, "Remote Microphone (Ghost)" (unless AudioCapture is 0).
// IMMDevice::Activate hands the audio engine a RenderEndpoint or a
// CaptureEndpoint; every other interface is E_NOINTERFACE, which tells
// Windows to use its own (IAudioClient and the rest, which end up at the
// engine).
#pragma once

#include <windows.h>

#include <mmdeviceapi.h>

namespace ghost_audio {

// The enumerator for `session`, with one reference.
IMMDeviceEnumerator* create_enumerator(DWORD session);

}  // namespace ghost_audio
