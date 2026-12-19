// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The viewer's shared folders (gdp-spec.md §7.12, file-share) in the
// session, as \\tsclient\<name>: Windows' drive redirection, with this
// process as the RDP client (rdpdr_client.hpp) on the RDPDR channel
// ghost-wrds opens for a GDP session (rdpdr_channel.hpp), reading from the
// viewer (share_fs.hpp).
//
// Lives as long as the session process: the channel comes from ghostd.exe
// when TermService opens it, before any viewer, and again when the Windows
// session is reconnected. Viewers come and go; their shares go with them.
// Under `ghostd serve`, or with ghost-wrds's DriveRedirection off, there is
// no channel, and "file-share" isn't offered.
//
// Session thread, but set_reads, from SessionFiles.
#pragma once

#include "session/drives/explorer_drives.hpp"
#include "session/drives/rdpdr_channel.hpp"
#include "session/drives/rdpdr_client.hpp"
#include "session/drives/share_fs.hpp"
#include "session.pb.h"

#include <windows.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace shade {

class Drives {
public:
	Drives();
	~Drives();
	Drives(const Drives &) = delete;
	Drives &operator=(const Drives &) = delete;

	// ghostd.exe's SessionChannel "RDPDR": the channel, in place of any
	// before it. Takes `pipe`.
	void set_channel(HANDLE pipe);
	// The channel will come: the session is one ghost-wrds connected, with
	// drive redirection on, whose RDPDR channel TermService opens a moment
	// after a viewer may already be attached. Until it does, shared folders
	// wait for it.
	void expect_channel();
	// Whether shared folders can be shown: a channel is open, or coming.
	bool available() const;

	// A viewer with "file-share" was accepted: its name for the drives.
	void viewer_attached(const std::string &client_name);
	// Its FileShare: a folder shared, or taken back.
	void share(const gdp::session::FileShare &msg);
	// It left: its shares go.
	void viewer_left();

	// What reads the viewer's files (SessionFiles's); null fails them. Any
	// thread.
	void set_reads(std::shared_ptr<ClientFileReads> reads);

	std::string describe();

private:
	void run(std::function<void()> work);
	void worker();

	ClientShareFs fs_;
	// The drives Windows took, in Explorer's This PC.
	ExplorerDrives explorer_;
	std::shared_ptr<RdpdrChannel> channel_;
	std::shared_ptr<RdpdrClient> client_;
	bool channel_expected_ = false;
	std::string client_name_;
	// The viewer's shares, by id: its name.
	std::map<uint64_t, std::string> shares_;

	// I/O requests, which wait on the viewer, run here, a few at once.
	std::mutex work_mutex_;
	std::condition_variable work_ready_;
	std::deque<std::function<void()>> work_;
	bool stopping_ = false;
	std::vector<std::thread> workers_;
};

} // namespace shade
