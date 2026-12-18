// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The session's clipboard (gdp-spec.md §7.9): text copied here, for the
// viewer, and text copied there, put on it; and the files copied here in
// Explorer (CF_HDROP), whose list goes to the viewer instead (§7.12). The
// viewer's own copied files go on the clipboard from the clipboard helper
// (files/files_helper.hpp), whose offer this ignores: it is no copy made
// here.
//
// On a thread of its own with a message-only window, the clipboard
// format listener (WM_CLIPBOARDUPDATE): the threads that follow the input
// desktop must own no window. The clipboard belongs to the window station,
// not the user, so as SYSTEM in the user's Windows session this reaches
// theirs.
//
// A copy made through OLE by another account -- Explorer's, and the
// clipboard helper's own offer, seen from SYSTEM under the service -- shows
// nothing but the "DataObject" format, which can't even be asked for: its
// files and text are the user's to read. Such a copy is read for this
// by the clipboard helper, as the user (needs_user_read, user_read).
//
// The wire's text is UTF-8 with LF line ends; the clipboard's
// CF_UNICODETEXT is UTF-16 with CRLF, which is what Windows programs
// paste properly.
#pragma once

#include <windows.h>

#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace shade {

// What the clipboard held, read as the session's user by the clipboard
// helper.
struct UserClipboard {
	uint32_t sequence = 0; // GetClipboardSequenceNumber() as it was read
	bool ours = false;     // the helper's own offer
	std::vector<std::string> paths;
	std::string text; // UTF-8, the clipboard's line ends
};

class WinClipboard {
public:
	WinClipboard() = default;
	~WinClipboard();
	WinClipboard(const WinClipboard &) = delete;
	WinClipboard &operator=(const WinClipboard &) = delete;

	// Starts the thread and its window; false, with why, if it can't watch
	// the clipboard.
	bool start(std::string *error);

	// The clipboard's text as last read (empty if it holds none), and
	// whether it changed since the last call. Any thread.
	bool take_change(std::string *text);
	std::string current();
	// The same for the paths of the files it holds (UTF-8, absolute; none
	// when it holds no files).
	bool take_files_change(std::vector<std::string> *paths);

	// A copy only the session's user can read has been made since the last
	// call; and whether the clipboard holds one now. Any thread.
	bool take_user_read();
	bool needs_user_read();
	// What the helper read: taken as this copy's text and files if the
	// clipboard hasn't changed since. Any thread.
	void user_read(const UserClipboard &read);
	std::vector<std::string> current_files();

	// Puts `text` (wire form) on the clipboard, on the clipboard thread.
	// Any thread.
	void set_text(const std::string &text);

private:
	static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
	void run(HANDLE ready, std::string *error);
	void read();
	void write(const std::string &text);
	bool open();

	std::thread thread_;
	HWND hwnd_ = nullptr;
	std::mutex mutex_;
	std::string text_; // what the clipboard held, last read
	bool changed_ = false;
	std::vector<std::string> files_;
	bool files_changed_ = false;
	// Clipboard-thread only: reads that couldn't open the clipboard and are
	// being tried again on a timer.
	int read_retries_ = 0;
	// The clipboard's sequence number at the last read, for the poll that
	// catches a change whose WM_CLIPBOARDUPDATE never came.
	DWORD read_sequence_ = 0;
	// Guarded by mutex_: the clipboard holds a copy only the user can read
	// (as of read_sequence_), and whether that's been reported.
	bool opaque_ = false;
	bool user_read_wanted_ = false;
	std::string pending_; // for write(), from set_text()
};

} // namespace shade
