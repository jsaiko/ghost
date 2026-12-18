// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The account whose files a session's file transfers touch (gdp-spec.md
// §7.12). Under the service shade-session runs as SYSTEM in the user's
// Windows session; reading what the user copied, or writing what the viewer
// sends, as SYSTEM would let a viewer reach files the user can't (any
// program can put any path on the clipboard) and leave files in Downloads
// the user doesn't own. So every file operation runs impersonating the user
// signed in to this Windows session (WTSQueryUserToken); under `shade
// serve`, where the process runs as the user, as itself.
#pragma once

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>

namespace shade {

// A token handle, closed when the last copy goes: shared with the threads
// that do the file work.
using TokenRef = std::shared_ptr<void>;

// Whether this process runs as LocalSystem.
bool running_as_system();

// The token of the user signed in to this process's Windows session (the
// filtered one of an administrator, as Explorer runs with), or null if
// nobody is signed in yet: a viewer can attach to a session while Windows
// is still signing its user in. As anyone but SYSTEM, this process's own.
TokenRef session_user_token();

// The same, kept once there is one: a signed-in session keeps its user
// until it ends, and this process with it. Main thread.
class SessionUser {
public:
	TokenRef token();

private:
	TokenRef token_;
};

// Impersonates `token` on the calling thread for its lifetime. Callers check
// ok() and refuse the operation when it is false: file work never falls back
// to this process's own account.
class Impersonation {
public:
	explicit Impersonation(const TokenRef &token);
	~Impersonation();
	Impersonation(const Impersonation &) = delete;
	Impersonation &operator=(const Impersonation &) = delete;

	bool ok() const { return ok_; }

private:
	bool ok_ = false;
};

// The user's Downloads folder, as Explorer shows it: empty if it can't be
// found, or isn't a folder they can get to.
std::wstring downloads_folder(const TokenRef &token);

int64_t filetime_to_unix_ms(const FILETIME &ft);
FILETIME unix_ms_to_filetime(int64_t unix_ms);

} // namespace shade
