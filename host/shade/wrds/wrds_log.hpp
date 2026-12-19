// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// ghost-wrds's log: %ProgramData%\ghost\wrds\wrds.log (the installer makes
// the directory writable by NetworkService, TermService's account), and
// OutputDebugString for a debugger or DebugView.
//
// Its own, not shade_common's: this DLL lives in TermService's process,
// built against the static CRT and nothing else of the Windows host's.

#pragma once

#include <sal.h>

namespace wrds {

void log(_Printf_format_string_ const wchar_t* fmt, ...);

// An HRESULT or Win32 error as text, for log lines.
const wchar_t* hr_text(long hr, wchar_t* buf, unsigned buf_len);

}  // namespace wrds

#define WRDS_LOG(...) ::wrds::log(__VA_ARGS__)
