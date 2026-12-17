// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// ghost-audio.dll: the audio devices of GDP sessions, a Remote Desktop
// audio endpoint enumerator ("Implementing a Custom Audio Endpoint
// Enumerator", Microsoft Learn), as Horizon's vmwrdsaudio.dll is.
// ghost-wrds names it to TermService (WTS_QUERY_AUDIOENUM_DLL), and
// MMDevAPI loads it in every process of the session that uses audio, and
// in the audio engine (audiodg), and asks it for the session's devices.
//
// It loads into other people's processes: no CRT of its own to share, no
// dependencies beyond the system's, and a failure is no device, never a
// crash.

#include <windows.h>

#include <mmdeviceapi.h>

#include "audio_log.hpp"
#include "devices.hpp"

// The entry point, by name; the signature is the documentation's.
extern "C" HRESULT WINAPI GetTSAudioEndpointEnumeratorForSession(DWORD session, IMMDeviceEnumerator** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = ghost_audio::create_enumerator(session);
    if (!*out) {
        AUDIO_LOG(L"GetTSAudioEndpointEnumeratorForSession(%lu): out of memory", session);
    }
    return *out ? S_OK : E_OUTOFMEMORY;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}
