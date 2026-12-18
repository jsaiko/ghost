// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The pipe `shade-session --report` (report_cli.hpp) asks the running
// shade-session through (report_server.hpp): one per Windows session,
// \\.\pipe\ghost-shade-report-<session id>. A connection sends kRequest and
// gets one answer, three length-prefixed texts (a little-endian uint32 byte
// count, then the bytes): what shade-session knows of the connection, the
// viewer's DiagnosticsReport (gdp-spec.md §7.11) or why there is none, and
// shade-session's recent log. Then the server disconnects it.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

namespace shade::report {

inline constexpr char kRequest[4] = {'G', 'R', 'P', 'T'};
// Past this a text is refused: the viewer's is at most 512 KiB (§7.11), the
// log at most kLogRecentBytes.
inline constexpr uint32_t kMaxTextBytes = 4 * 1024 * 1024;

inline std::wstring pipe_name(DWORD session_id) {
	return L"\\\\.\\pipe\\ghost-shade-report-" + std::to_wstring(session_id);
}

inline void append_text(std::string *out, const std::string &text) {
	uint32_t n = (uint32_t)text.size();
	char len[4] = {(char)(n & 0xff), (char)((n >> 8) & 0xff), (char)((n >> 16) & 0xff), (char)(n >> 24)};
	out->append(len, 4);
	out->append(text);
}

} // namespace shade::report
