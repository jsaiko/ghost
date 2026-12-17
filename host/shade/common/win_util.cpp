// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "common/win_util.hpp"

#include <windows.h>

#include <cstdio>

namespace shade {

std::string to_utf8(const std::wstring &s) {
	if (s.empty()) {
		return {};
	}
	int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
	std::string out((size_t)len, '\0');
	WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), len, nullptr, nullptr);
	return out;
}

std::wstring from_utf8(const std::string &s) {
	if (s.empty()) {
		return {};
	}
	int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
	std::wstring out((size_t)len, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), len);
	return out;
}

std::string win_error_text(uint32_t code) {
	wchar_t *buf = nullptr;
	DWORD len = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
			FORMAT_MESSAGE_IGNORE_INSERTS,
		nullptr, code, 0, (LPWSTR)&buf, 0, nullptr);
	std::wstring text = len ? std::wstring(buf, len) : L"unknown error";
	if (buf) {
		LocalFree(buf);
	}
	while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ' ||
								text.back() == L'.')) {
		text.pop_back();
	}
	return to_utf8(text) + " (" + std::to_string(code) + ")";
}

std::string hresult_text(long hr) {
	char hex[16];
	snprintf(hex, sizeof hex, "0x%08lx", (unsigned long)hr);
	wchar_t *buf = nullptr;
	DWORD len = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
			FORMAT_MESSAGE_IGNORE_INSERTS,
		nullptr, (DWORD)hr, 0, (LPWSTR)&buf, 0, nullptr);
	if (!len) {
		return hex;
	}
	std::wstring text(buf, len);
	LocalFree(buf);
	while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ' ||
								text.back() == L'.')) {
		text.pop_back();
	}
	return to_utf8(text) + " (" + hex + ")";
}

std::string current_user_name() {
	wchar_t name[256];
	DWORD len = 256;
	return GetUserNameW(name, &len) ? to_utf8(std::wstring(name, len ? len - 1 : 0)) : std::string();
}

std::string computer_name() {
	wchar_t name[MAX_COMPUTERNAME_LENGTH + 1];
	DWORD len = MAX_COMPUTERNAME_LENGTH + 1;
	return GetComputerNameW(name, &len) ? to_utf8(std::wstring(name, len)) : std::string();
}

namespace {

std::wstring desktop_name(HDESK desk) {
	wchar_t name[256];
	DWORD len = 0;
	if (!GetUserObjectInformationW(desk, UOI_NAME, name, sizeof name, &len)) {
		return {};
	}
	return name;
}

// The desktop attach_to_input_desktop last attached this thread to, which
// it opened and closes once the thread has moved on.
thread_local HDESK t_attached = nullptr;

// Whether the calling thread is on `desk`.
bool on_desktop(HDESK desk) {
	HDESK current = GetThreadDesktop(GetCurrentThreadId());
	std::wstring name = desktop_name(desk);
	return current && !name.empty() && desktop_name(current) == name;
}

} // namespace

bool input_desktop_changed() {
	HDESK input = OpenInputDesktop(0, FALSE, GENERIC_ALL);
	if (!input) {
		return false;
	}
	bool changed = !on_desktop(input);
	CloseDesktop(input);
	return changed;
}

bool attach_to_input_desktop() {
	HDESK input = OpenInputDesktop(0, FALSE, GENERIC_ALL);
	if (!input) {
		return false;
	}
	if (on_desktop(input)) {
		CloseDesktop(input);
		return true;
	}
	if (!SetThreadDesktop(input)) {
		CloseDesktop(input);
		return false;
	}
	if (t_attached) {
		CloseDesktop(t_attached);
	}
	t_attached = input;
	return true;
}

} // namespace shade
