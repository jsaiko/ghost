// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// ghost-audio's log, %ProgramData%\ghost\audio\audio.log: one file for
// every process that loads the DLL (the session's programs, audiosrv,
// audiodg), each line marked with its process. Never from a real-time
// audio thread: it writes a file.
#pragma once

#include <sal.h>

namespace ghost_audio {

void log(_Printf_format_string_ const wchar_t* fmt, ...);

}  // namespace ghost_audio

#define AUDIO_LOG(...) ::ghost_audio::log(__VA_ARGS__)
