// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The viewer's shared folders in Explorer's This PC, as "Home on <viewer>"
// beside the session's disks, as an RDP session shows its client's drives.
//
// A drive Windows took (rdpdr_client.hpp) is reachable at \\tsclient\<name>
// at once, but Explorer lists it only once something adds it to This PC:
// for Windows' own RDP, UmRdpService does, and it ignores GDP sessions. So
// this does what it does: for each drive, a folder shortcut class of its
// own in the session user's classes (HKEY_USERS\<sid>_Classes\CLSID\{id},
// a target of \\tsclient\<name>), listed in This PC for this Windows
// session only (HKEY_USERS\<sid>\...\Explorer\SessionInfo\<session>\
// MyComputer\Namespace\{id}). Both keys are volatile: gone when the user
// signs out, whatever becomes of this process. Then Explorer is told This
// PC changed.
//
// Explorer resets SessionInfo\<session> as it starts, which at sign-in is
// just after Windows takes the drives: a thread watches the key and puts
// back what it loses, as long as anything is shown.
//
// The keys outlive a shade that ends without hiding its drives (as when
// ghostd's restart has the session reconnected): showing a drive first
// takes out any \\tsclient entry in the session's This PC that this one
// didn't add. Windows' own RDP doesn't serve a GDP session, so none is its.
//
// shade runs as SYSTEM, which may write the user's hive; the user is the
// one signed in to the session when a drive is shown. Any thread.
#pragma once

#include <windows.h>

#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace shade {

class ExplorerDrives {
public:
	ExplorerDrives() = default;
	~ExplorerDrives();
	ExplorerDrives(const ExplorerDrives &) = delete;
	ExplorerDrives &operator=(const ExplorerDrives &) = delete;

	// Lists \\tsclient\<dos_name> in This PC as `label`, in place of what
	// was listed for it before.
	void show(const std::string &dos_name, const std::string &label);
	// Takes it out of This PC.
	void hide(const std::string &dos_name);
	// Takes every drive shown out.
	void hide_all();

private:
	struct Entry {
		std::wstring sid;   // the user whose hive holds it
		std::wstring clsid; // {...}
	};

	void remove(const Entry &e);
	// Takes out the \\tsclient entries in the session's This PC that aren't
	// in shown_; under mutex_.
	void sweep(const std::wstring &sid);
	// Puts back the This PC entries Explorer dropped; under mutex_.
	void restore();
	void watch(std::wstring sid);

	std::mutex mutex_;
	std::map<std::string, Entry> shown_; // by DOS name
	// The watch, started with the first drive shown.
	std::thread watcher_;
	HANDLE stop_ = nullptr;
};

} // namespace shade
