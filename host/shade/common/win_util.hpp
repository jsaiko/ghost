// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Small Win32 helpers every shade process uses: UTF-8 <-> UTF-16, error
// text, and the names a session reports about itself.
#pragma once

#include <cstdint>
#include <string>

namespace shade {

std::string to_utf8(const std::wstring &s);
std::wstring from_utf8(const std::string &s);

// "The system cannot find the file specified. (2)"
std::string win_error_text(uint32_t code);
// For HRESULTs: the system message if there is one, else the hex value.
std::string hresult_text(long hr);

// This process's account name (no domain) and the machine's NetBIOS name.
std::string current_user_name();
std::string computer_name();

} // namespace shade
