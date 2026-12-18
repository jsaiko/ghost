// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/user_token.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"

#include <cstdlib>

#include <knownfolders.h>
#include <shlobj.h>
#include <wtsapi32.h>

namespace shade {

namespace {

TokenRef wrap(HANDLE token) {
	return TokenRef(token, [](void *h) { CloseHandle(h); });
}

// FILETIME's epoch (1601) to Unix's, in 100 ns units.
constexpr uint64_t kUnixEpochFiletime = 116444736000000000ull;

} // namespace

bool running_as_system() {
	static const bool system = [] {
		HANDLE token = nullptr;
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
			return false;
		}
		BYTE buf[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
		DWORD size = 0;
		bool is_system = false;
		if (GetTokenInformation(token, TokenUser, buf, sizeof buf, &size)) {
			is_system = IsWellKnownSid(reinterpret_cast<TOKEN_USER *>(buf)->User.Sid, WinLocalSystemSid) != FALSE;
		}
		CloseHandle(token);
		return is_system;
	}();
	return system;
}

TokenRef session_user_token() {
	HANDLE token = nullptr;
	if (!running_as_system()) {
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE, &token)) {
			SHADE_LOG_ERROR("files: cannot open this process's token: %s", win_error_text(GetLastError()).c_str());
			return nullptr;
		}
		return wrap(token);
	}
	DWORD session = 0;
	if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) {
		return nullptr;
	}
	// ERROR_NO_TOKEN until someone has signed in.
	if (!WTSQueryUserToken(session, &token)) {
		DWORD error = GetLastError();
		if (error != ERROR_NO_TOKEN) {
			SHADE_LOG_ERROR("files: cannot get the session's user: %s", win_error_text(error).c_str());
		}
		return nullptr;
	}
	return wrap(token);
}

TokenRef SessionUser::token() {
	if (!token_) {
		token_ = session_user_token();
	}
	return token_;
}

Impersonation::Impersonation(const TokenRef &token) {
	if (!token) {
		return;
	}
	ok_ = ImpersonateLoggedOnUser(token.get()) != FALSE;
	if (!ok_) {
		SHADE_LOG_ERROR("files: cannot act as the session's user: %s", win_error_text(GetLastError()).c_str());
	}
}

Impersonation::~Impersonation() {
	if (ok_ && !RevertToSelf()) {
		// The thread would go on as the user, or worse; nothing it does
		// afterwards can be trusted to be what it means.
		SHADE_LOG_ERROR("files: RevertToSelf failed: %s", win_error_text(GetLastError()).c_str());
		std::abort();
	}
}

std::wstring downloads_folder(const TokenRef &token) {
	Impersonation as_user(token);
	if (!as_user.ok()) {
		return {};
	}
	PWSTR path = nullptr;
	HRESULT hr = SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DEFAULT, static_cast<HANDLE>(token.get()), &path);
	std::wstring folder;
	if (SUCCEEDED(hr) && path) {
		folder = path;
	} else {
		SHADE_LOG_INFO("files: the user has no Downloads folder: %s", hresult_text(hr).c_str());
	}
	CoTaskMemFree(path);
	if (!folder.empty()) {
		DWORD attributes = GetFileAttributesW(folder.c_str());
		if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
			SHADE_LOG_INFO("files: the Downloads folder %s isn't there", to_utf8(folder).c_str());
			folder.clear();
		}
	}
	return folder;
}

int64_t filetime_to_unix_ms(const FILETIME &ft) {
	uint64_t t = (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
	if (t < kUnixEpochFiletime) {
		return 0;
	}
	return (int64_t)((t - kUnixEpochFiletime) / 10000);
}

FILETIME unix_ms_to_filetime(int64_t unix_ms) {
	uint64_t t = (uint64_t)unix_ms * 10000 + kUnixEpochFiletime;
	return FILETIME{(DWORD)t, (DWORD)(t >> 32)};
}

} // namespace shade
