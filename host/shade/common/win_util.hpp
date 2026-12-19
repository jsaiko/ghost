// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Small Win32 helpers every C++ program of the Windows host uses: UTF-8
// <-> UTF-16, error text, the names a session reports about itself, and
// its input desktop.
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

// Attaches the calling thread to the desktop that has input now -- Default,
// or Winlogon while sign-in, the lock screen or UAC is up -- unless it is
// on it already: capture and SendInput reach only their thread's desktop.
// Winlogon is open to SYSTEM alone, and the thread must own no windows or
// hooks. False if the input desktop can't be opened or attached to.
bool attach_to_input_desktop();
// Whether the input desktop is one the calling thread could attach to but
// isn't on.
bool input_desktop_changed();

} // namespace shade
