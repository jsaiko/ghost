// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/drives/explorer_drives.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "session/files/user_token.hpp"

#include <windows.h>

#include <objbase.h>
#include <sddl.h>
#include <shlobj.h>

#include <vector>

namespace shade {

namespace {

// The shell's folder shortcut: a folder shown under a name and icon of its
// own, its contents another's (InitPropertyBag's Target).
constexpr wchar_t kFolderShortcut[] = L"{0AFACED1-E828-11D1-9187-B532F1E9575D}";

std::wstring widen(const std::string &s) {
	if (s.empty()) {
		return {};
	}
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	std::wstring w(n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
	return w;
}

// The SID of the user signed in to this session, as text; empty if none.
std::wstring session_user_sid() {
	TokenRef token = session_user_token();
	if (!token) {
		return {};
	}
	BYTE buf[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
	DWORD size = 0;
	if (!GetTokenInformation(token.get(), TokenUser, buf, sizeof buf, &size)) {
		return {};
	}
	wchar_t *text = nullptr;
	if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(buf)->User.Sid, &text)) {
		return {};
	}
	std::wstring sid = text;
	LocalFree(text);
	return sid;
}

// A volatile key under HKEY_USERS, created with what's missing above it
// (as volatile keys: SessionInfo\<session> is one, and a stable key can't
// go under a volatile one); null on failure, with the error logged.
HKEY create_volatile(const std::wstring &path) {
	HKEY key = nullptr;
	LSTATUS err = RegCreateKeyExW(HKEY_USERS, path.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_WRITE, nullptr,
	                              &key, nullptr);
	if (err != ERROR_SUCCESS) {
		SHADE_LOG_ERROR("drives: cannot create HKEY_USERS\\%ls: %s", path.c_str(), win_error_text(err).c_str());
		return nullptr;
	}
	return key;
}

bool set_str(HKEY key, const wchar_t *name, const std::wstring &value, DWORD type = REG_SZ) {
	return RegSetValueExW(key, name, 0, type, reinterpret_cast<const BYTE *>(value.c_str()),
	                      static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

bool set_dword(HKEY key, const wchar_t *name, DWORD value) {
	return RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE *>(&value), sizeof value) ==
	       ERROR_SUCCESS;
}

// One subkey of the class, its values set; false if any of it failed.
bool write_key(const std::wstring &path, const std::vector<std::pair<const wchar_t *, std::wstring>> &strings,
               const std::vector<std::pair<const wchar_t *, DWORD>> &dwords = {}, DWORD string_type = REG_SZ) {
	HKEY key = create_volatile(path);
	if (!key) {
		return false;
	}
	bool ok = true;
	for (const auto &[name, value] : strings) {
		ok = set_str(key, name, value, string_type) && ok;
	}
	for (const auto &[name, value] : dwords) {
		ok = set_dword(key, name, value) && ok;
	}
	RegCloseKey(key);
	return ok;
}

std::wstring session_info_key(const std::wstring &sid) {
	return sid + L"\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\SessionInfo";
}

std::wstring namespace_key(const std::wstring &sid) {
	DWORD session = 0;
	ProcessIdToSessionId(GetCurrentProcessId(), &session);
	return session_info_key(sid) + L"\\" + std::to_wstring(session) + L"\\MyComputer\\Namespace";
}

bool key_exists(const std::wstring &path) {
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_USERS, path.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
		return false;
	}
	RegCloseKey(key);
	return true;
}

// A string value under HKEY_USERS; empty if there's none.
std::wstring read_str(const std::wstring &path, const wchar_t *name) {
	wchar_t buf[MAX_PATH];
	DWORD size = sizeof buf;
	if (RegGetValueW(HKEY_USERS, path.c_str(), name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) {
		return {};
	}
	return buf;
}

// How often the watch looks even without a change notice: one can be
// missed while the key it watches is replaced.
constexpr DWORD kWatchPollMs = 5000;

// Tells Explorer This PC changed, as the user: the shell's notifications go
// to the windows of whoever sends them.
void notify_this_pc() {
	TokenRef token = session_user_token();
	Impersonation as_user(token);
	if (!as_user.ok()) {
		return;
	}
	PIDLIST_ABSOLUTE pidl = nullptr;
	if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_ComputerFolder, 0, token.get(), &pidl))) {
		SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_IDLIST, pidl, nullptr);
		CoTaskMemFree(pidl);
	}
}

} // namespace

ExplorerDrives::~ExplorerDrives() {
	if (watcher_.joinable()) {
		SetEvent(stop_);
		watcher_.join();
	}
	if (stop_) {
		CloseHandle(stop_);
	}
	hide_all();
}

void ExplorerDrives::restore() {
	bool restored = false;
	for (const auto &[name, e] : shown_) {
		const std::wstring path = namespace_key(e.sid) + L"\\" + e.clsid;
		if (key_exists(path)) {
			continue;
		}
		if (write_key(path, {})) {
			SHADE_LOG_INFO("drives: put \\\\tsclient\\%s back in This PC", name.c_str());
			restored = true;
		}
	}
	if (restored) {
		notify_this_pc();
	}
}

void ExplorerDrives::sweep(const std::wstring &sid) {
	const std::wstring ns = namespace_key(sid);
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_USERS, ns.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
		return;
	}
	std::vector<std::wstring> stale;
	wchar_t clsid[64];
	for (DWORD i = 0;; ++i) {
		DWORD len = 64;
		if (RegEnumKeyExW(key, i, clsid, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
			break;
		}
		bool ours = false;
		for (const auto &[name, e] : shown_) {
			ours = ours || (e.sid == sid && e.clsid == clsid);
		}
		const std::wstring target =
		    read_str(sid + L"_Classes\\CLSID\\" + clsid + L"\\Instance\\InitPropertyBag", L"Target");
		if (!ours && target.rfind(L"\\\\tsclient\\", 0) == 0) {
			stale.emplace_back(clsid);
		}
	}
	RegCloseKey(key);
	for (const std::wstring &c : stale) {
		remove(Entry{sid, c});
		SHADE_LOG_INFO("drives: took %ls, left by an earlier shade, out of This PC", c.c_str());
	}
}

void ExplorerDrives::watch(std::wstring sid) {
	HANDLE changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!changed) {
		return;
	}
	HKEY key = nullptr;
	for (;;) {
		// SessionInfo itself, which Explorer leaves alone: the session's key
		// under it is what it replaces.
		if (!key) {
			RegOpenKeyExW(HKEY_USERS, session_info_key(sid).c_str(), 0, KEY_NOTIFY, &key);
		}
		if (key && RegNotifyChangeKeyValue(key, TRUE, REG_NOTIFY_CHANGE_NAME, changed, TRUE) != ERROR_SUCCESS) {
			RegCloseKey(key);
			key = nullptr;
		}
		HANDLE waits[] = {stop_, changed};
		if (WaitForMultipleObjects(2, waits, FALSE, kWatchPollMs) == WAIT_OBJECT_0) {
			break;
		}
		std::lock_guard<std::mutex> lock(mutex_);
		restore();
	}
	if (key) {
		RegCloseKey(key);
	}
	CloseHandle(changed);
}

void ExplorerDrives::show(const std::string &dos_name, const std::string &label) {
	std::wstring sid = session_user_sid();
	if (sid.empty()) {
		SHADE_LOG_ERROR("drives: nobody is signed in to list \\\\tsclient\\%s for", dos_name.c_str());
		return;
	}
	GUID guid;
	wchar_t clsid[64];
	if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, clsid, 64)) {
		return;
	}
	std::lock_guard<std::mutex> lock(mutex_);
	sweep(sid);
	if (auto it = shown_.find(dos_name); it != shown_.end()) {
		remove(it->second);
		shown_.erase(it);
	}
	const std::wstring cls = sid + L"_Classes\\CLSID\\" + clsid;
	const std::wstring target = L"\\\\tsclient\\" + widen(dos_name);
	// As UmRdpService writes a redirected drive's: SHDID_REMOTE_DESKTOP_DRIVE (22),
	// and the attributes of a file-system folder with subfolders that can be
	// copied (0xF0000008).
	bool ok = write_key(cls, {{nullptr, widen(label)}, {L"InfoTip", L"Drive or folder redirected using Remote Desktop"}},
	                    {{L"DescriptionID", 22}});
	ok = ok && write_key(cls + L"\\DefaultIcon", {{nullptr, L"%SystemRoot%\\system32\\umrdp.dll,0"}}, {}, REG_EXPAND_SZ);
	ok = ok && write_key(cls + L"\\InProcServer32", {{nullptr, L"%SystemRoot%\\system32\\shdocvw.dll"}}, {},
	                     REG_EXPAND_SZ);
	ok = ok && write_key(cls + L"\\InProcServer32", {{L"ThreadingModel", L"Apartment"}, {L"LoadWithoutCOM", L""}});
	ok = ok && write_key(cls + L"\\Instance", {{L"CLSID", kFolderShortcut}, {L"LoadWithoutCOM", L""}});
	ok = ok && write_key(cls + L"\\Instance\\InitPropertyBag", {{L"Target", target}},
	                     {{L"Attributes", FILE_ATTRIBUTE_DIRECTORY}, {L"ResolveLinkFlags", 0x50}});
	ok = ok && write_key(cls + L"\\ShellFolder", {{L"PinToNameSpaceTree", L""}, {L"WantsFORPARSING", L""}},
	                     {{L"Attributes", 0xF0000008}});
	Entry entry{sid, clsid};
	if (ok) {
		ok = write_key(namespace_key(sid) + L"\\" + clsid, {});
	}
	if (!ok) {
		remove(entry);
		return;
	}
	shown_[dos_name] = entry;
	SHADE_LOG_INFO("drives: \\\\tsclient\\%s is in This PC as \"%s\"", dos_name.c_str(), label.c_str());
	notify_this_pc();
	if (!watcher_.joinable()) {
		stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (stop_) {
			watcher_ = std::thread([this, sid] { watch(sid); });
		}
	}
}

void ExplorerDrives::hide(const std::string &dos_name) {
	std::lock_guard<std::mutex> lock(mutex_);
	auto it = shown_.find(dos_name);
	if (it == shown_.end()) {
		return;
	}
	remove(it->second);
	shown_.erase(it);
	notify_this_pc();
}

void ExplorerDrives::hide_all() {
	std::lock_guard<std::mutex> lock(mutex_);
	if (shown_.empty()) {
		return;
	}
	for (const auto &[name, entry] : shown_) {
		remove(entry);
	}
	shown_.clear();
	notify_this_pc();
}

void ExplorerDrives::remove(const Entry &e) {
	RegDeleteTreeW(HKEY_USERS, (namespace_key(e.sid) + L"\\" + e.clsid).c_str());
	RegDeleteTreeW(HKEY_USERS, (e.sid + L"_Classes\\CLSID\\" + e.clsid).c_str());
}

} // namespace shade
