// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/clipboard/win_clipboard.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "gdp/clipboard.hpp"
#include "session/files/files_helper.hpp"

#include <shellapi.h>

#include <cstring>

namespace shade {

namespace {

constexpr UINT kMsgWrite = WM_APP + 1;
// OpenClipboard fails while another program has it open: how often, and
// how far apart, to try again.
constexpr int kOpenTries = 10;
constexpr DWORD kOpenRetryMs = 10;
// A change it couldn't read even so -- Explorer holds the clipboard open
// while it renders a file list -- is read again on a timer, this often and
// this many times, rather than lost.
constexpr UINT_PTR kReadRetryTimer = 1;
constexpr UINT kReadRetryMs = 100;
constexpr int kReadRetries = 20;
// The clipboard's sequence number is also polled this often: a change made
// by a program at another integrity level than this one (SYSTEM, under the
// service) isn't always announced to it.
constexpr UINT_PTR kPollTimer = 2;
constexpr UINT kPollMs = 250;

// The formats a clipboard holds, for a log line. The clipboard is open.
std::string format_names() {
	std::string out;
	for (UINT f = EnumClipboardFormats(0); f != 0; f = EnumClipboardFormats(f)) {
		wchar_t name[128];
		int n = GetClipboardFormatNameW(f, name, 128);
		out += (out.empty() ? "" : ", ") + (n > 0 ? to_utf8(std::wstring(name, (size_t)n)) : std::to_string(f));
	}
	return out.empty() ? "none" : out;
}

// Wire text (LF) to the clipboard's (CRLF), and back. A lone CR is left
// as it is either way.
std::string to_crlf(const std::string &s) {
	std::string out;
	out.reserve(s.size() + s.size() / 16);
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] == '\n' && (i == 0 || s[i - 1] != '\r')) {
			out += '\r';
		}
		out += s[i];
	}
	return out;
}

std::string to_lf(const std::string &s) {
	std::string out;
	out.reserve(s.size());
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') {
			continue;
		}
		out += s[i];
	}
	return out;
}

} // namespace

WinClipboard::~WinClipboard() {
	if (hwnd_) {
		PostMessageW(hwnd_, WM_CLOSE, 0, 0);
	}
	if (thread_.joinable()) {
		thread_.join();
	}
}

bool WinClipboard::start(std::string *error) {
	HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!ready) {
		*error = "CreateEvent: " + win_error_text(GetLastError());
		return false;
	}
	std::string why;
	thread_ = std::thread([this, ready, &why] { run(ready, &why); });
	WaitForSingleObject(ready, INFINITE);
	CloseHandle(ready);
	if (!hwnd_) {
		thread_.join();
		*error = why;
		return false;
	}
	return true;
}

void WinClipboard::run(HANDLE ready, std::string *error) {
	WNDCLASSW wc{};
	wc.lpfnWndProc = window_proc;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"shade-session-clipboard";
	RegisterClassW(&wc);
	HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, this);
	if (!hwnd) {
		*error = "cannot create the clipboard window: " + win_error_text(GetLastError());
		SetEvent(ready);
		return;
	}
	// The notification comes from whoever changed the clipboard, which
	// under the service is a program of lower integrity than SYSTEM.
	ChangeWindowMessageFilterEx(hwnd, WM_CLIPBOARDUPDATE, MSGFLT_ALLOW, nullptr);
	SetTimer(hwnd, kPollTimer, kPollMs, nullptr);
	if (!AddClipboardFormatListener(hwnd)) {
		*error = "cannot watch the clipboard: " + win_error_text(GetLastError());
		DestroyWindow(hwnd);
		SetEvent(ready);
		return;
	}
	read(); // what it holds already, for the first viewer (§7.9)
	hwnd_ = hwnd;
	SetEvent(ready); // `error` is gone from here on
	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		DispatchMessageW(&msg);
	}
}

LRESULT CALLBACK WinClipboard::window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
	if (msg == WM_NCCREATE) {
		auto *cs = reinterpret_cast<CREATESTRUCTW *>(lparam);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
	}
	auto *self = reinterpret_cast<WinClipboard *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
	switch (msg) {
	case WM_CLIPBOARDUPDATE:
		SHADE_LOG_DEBUG("clipboard: changed (WM_CLIPBOARDUPDATE, sequence %lu)", GetClipboardSequenceNumber());
		self->read_retries_ = 0;
		self->read();
		return 0;
	case WM_TIMER:
		if (wparam == kReadRetryTimer) {
			KillTimer(hwnd, kReadRetryTimer);
			self->read();
		} else if (wparam == kPollTimer && GetClipboardSequenceNumber() != self->read_sequence_ &&
				   self->read_retries_ == 0) {
			SHADE_LOG_DEBUG("clipboard: changed (poll, sequence %lu, last read %lu)", GetClipboardSequenceNumber(),
				self->read_sequence_);
			self->read();
		}
		return 0;
	case kMsgWrite: {
		std::string text;
		{
			std::lock_guard<std::mutex> lock(self->mutex_);
			text.swap(self->pending_);
		}
		if (!text.empty()) {
			self->write(text);
		}
		return 0;
	}
	case WM_DESTROY:
		RemoveClipboardFormatListener(hwnd);
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool WinClipboard::open() {
	for (int i = 0; i < kOpenTries; ++i) {
		if (i > 0) {
			Sleep(kOpenRetryMs);
		}
		if (OpenClipboard(hwnd_)) {
			return true;
		}
	}
	return false;
}

void WinClipboard::read() {
	// The viewer's own files, which the clipboard helper offers: nothing
	// copied here, and nothing to send back.
	static const UINT client_files = RegisterClipboardFormatW(kClientFilesFormat);
	if (IsClipboardFormatAvailable(client_files)) {
		SHADE_LOG_DEBUG("clipboard: holds the viewer's own files");
		// Forgotten, not reported: the viewer holds its own copy now, and
		// the session copying the same files again must still send them.
		std::lock_guard<std::mutex> lock(mutex_);
		files_.clear();
		return;
	}
	// Taken before reading: a change while it reads is read again.
	DWORD sequence = GetClipboardSequenceNumber();
	if (!open()) {
		DWORD error = GetLastError();
		SHADE_LOG_DEBUG("clipboard: cannot open it (try %d): %s", read_retries_ + 1, win_error_text(error).c_str());
		if (read_retries_ < kReadRetries) {
			read_retries_++;
			SetTimer(hwnd_, kReadRetryTimer, kReadRetryMs, nullptr);
		} else {
			SHADE_LOG_INFO("clipboard: cannot open it to read a copy: %s", win_error_text(error).c_str());
		}
		return;
	}
	{
		std::lock_guard<std::mutex> lock(mutex_);
		read_sequence_ = sequence;
	}
	read_retries_ = 0;
	std::vector<std::string> files;
	if (HDROP drop = static_cast<HDROP>(GetClipboardData(CF_HDROP))) {
		UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
		for (UINT i = 0; i < count; i++) {
			UINT len = DragQueryFileW(drop, i, nullptr, 0);
			std::wstring path(len + 1, L'\0');
			path.resize(DragQueryFileW(drop, i, path.data(), len + 1));
			if (!path.empty()) {
				files.push_back(to_utf8(path));
			}
		}
	}
	std::wstring wide;
	bool too_big = false;
	if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
		if (const auto *p = static_cast<const wchar_t *>(GlobalLock(data))) {
			size_t len = wcsnlen(p, GlobalSize(data) / sizeof(wchar_t));
			// Each UTF-16 unit is at least one byte of UTF-8.
			too_big = len > gdp::kMaxClipboardBytes;
			if (!too_big) {
				wide.assign(p, len);
			}
			GlobalUnlock(data);
		}
	}
	// A copy whose content only its owner's account sees: something is on
	// the clipboard, but nothing this can read. Windows lists another
	// account's OLE copy to SYSTEM as "DataObject" and nothing else, and
	// even IsClipboardFormatAvailable on that says no, so the test is that
	// anything is there at all.
	bool opaque = files.empty() && wide.empty() && !too_big && EnumClipboardFormats(0) != 0;
	if (files.empty() && wide.empty() && !too_big) {
		SHADE_LOG_DEBUG("clipboard: a copy with no text or files we can read (%s)", format_names().c_str());
	}
	CloseClipboard();
	if (opaque) {
		SHADE_LOG_INFO("clipboard: a copy only the session's user can read; asking the clipboard helper");
		std::lock_guard<std::mutex> lock(mutex_);
		opaque_ = true;
		user_read_wanted_ = true;
		return;
	}
	std::string text = to_lf(to_utf8(wide));
	if (too_big || text.size() > gdp::kMaxClipboardBytes) {
		SHADE_LOG_DEBUG("clipboard: too much text to send");
		text.clear();
	}
	std::lock_guard<std::mutex> lock(mutex_);
	opaque_ = false;
	// One copy can tell the listener more than once.
	if (text != text_) {
		text_ = std::move(text);
		changed_ = true;
	}
	if (files != files_) {
		SHADE_LOG_INFO("clipboard: %zu file(s) and folder(s) copied in the session", files.size());
		files_ = std::move(files);
		files_changed_ = true;
	}
}

void WinClipboard::write(const std::string &text) {
	std::wstring wide = from_utf8(to_crlf(text));
	size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
	HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (!mem) {
		return;
	}
	if (void *p = GlobalLock(mem)) {
		memcpy(p, wide.c_str(), bytes);
		GlobalUnlock(mem);
	}
	if (!open()) {
		SHADE_LOG_INFO("clipboard: cannot open it to paste the viewer's text: %s",
			win_error_text(GetLastError()).c_str());
		GlobalFree(mem);
		return;
	}
	EmptyClipboard();
	if (!SetClipboardData(CF_UNICODETEXT, mem)) {
		SHADE_LOG_INFO("clipboard: cannot set it: %s", win_error_text(GetLastError()).c_str());
		GlobalFree(mem);
	}
	CloseClipboard();
}

bool WinClipboard::take_change(std::string *text) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (!changed_) {
		return false;
	}
	changed_ = false;
	*text = text_;
	return true;
}

std::string WinClipboard::current() {
	std::lock_guard<std::mutex> lock(mutex_);
	return text_;
}

bool WinClipboard::take_files_change(std::vector<std::string> *paths) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (!files_changed_) {
		return false;
	}
	files_changed_ = false;
	*paths = files_;
	return true;
}

bool WinClipboard::take_user_read() {
	std::lock_guard<std::mutex> lock(mutex_);
	bool wanted = user_read_wanted_;
	user_read_wanted_ = false;
	return wanted;
}

bool WinClipboard::needs_user_read() {
	std::lock_guard<std::mutex> lock(mutex_);
	return opaque_;
}

void WinClipboard::user_read(const UserClipboard &read) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (!opaque_ || read.sequence != read_sequence_) {
		return; // changed since
	}
	opaque_ = false;
	if (read.ours) {
		// The helper's offer of the viewer's files, which SYSTEM can't tell
		// from a copy: forgotten, as read() does when it can.
		files_.clear();
		return;
	}
	std::string text = to_lf(read.text);
	if (text.size() > gdp::kMaxClipboardBytes) {
		text.clear();
	}
	if (text != text_) {
		text_ = std::move(text);
		changed_ = true;
	}
	if (read.paths != files_) {
		SHADE_LOG_INFO("clipboard: %zu file(s) and folder(s) copied in the session (read as its user)",
			read.paths.size());
		files_ = read.paths;
		files_changed_ = true;
	}
}

std::vector<std::string> WinClipboard::current_files() {
	std::lock_guard<std::mutex> lock(mutex_);
	return files_;
}

void WinClipboard::set_text(const std::string &text) {
	if (!hwnd_) {
		return;
	}
	{
		std::lock_guard<std::mutex> lock(mutex_);
		pending_ = text;
	}
	PostMessageW(hwnd_, kMsgWrite, 0, 0);
}

} // namespace shade
