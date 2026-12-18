// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The viewer's copied files in the session (gdp-spec.md §7.12,
// file-clipboard): each FileList the viewer sends goes on the session's
// clipboard as Explorer's virtual files, read from the viewer only when
// pasted.
//
// Explorer reads such files by calling into the IDataObject on the
// clipboard, over COM, in whichever process put it there. That must not be
// this one: as SYSTEM, it would be a COM server every program in the
// session could call into. So the clipboard's side runs in a helper, this
// same program started as the session's user (`shade-session -F`,
// files_helper.hpp), and every read it makes comes back here over a pipe
// (proto/shade_files.proto), to a thread that serves it through
// ClientFileReads, which asks the viewer with FileFetch.
//
// The helper also reads the clipboard as the user for shade-session, for a
// copy SYSTEM can't read (win_clipboard.hpp). It starts with the first list
// or such copy, once someone is signed in to the session, and is started
// again if it dies; it ends with this object, or with this process (a job
// object). Session thread only, but for the thread that serves the helper.
#pragma once

#include "session.pb.h"
#include "session/clipboard/win_clipboard.hpp" // UserClipboard
#include "session/files/client_file_reads.hpp"
#include "session/files/helper_pipe.hpp"
#include "session/files/user_token.hpp"

#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace shade {

class ClientFiles {
public:
	// `user`: who the helper runs as (null: nobody signed in yet, and the
	// list waits for the next). `send_fetch` puts a FileFetch on the control
	// stream.
	ClientFiles(std::function<TokenRef()> user, std::function<void(const gdp::session::FileFetch &)> send_fetch);
	// Fails every read under way, takes the offer off the clipboard and
	// ends the helper.
	~ClientFiles();
	ClientFiles(const ClientFiles &) = delete;
	ClientFiles &operator=(const ClientFiles &) = delete;

	// A FileList from the viewer: on the clipboard in place of what is there;
	// an empty one takes the offer back.
	void add_list(const gdp::session::FileList &list);
	// The viewer's answer to one of our FileFetches.
	void answer(std::unique_ptr<gdp::Stream> stream, const gdp::session::FileAnswer &answer,
		std::vector<uint8_t> first);

	// Asks the helper, started if need be, to read the clipboard as the
	// user (a copy SYSTEM can't read: win_clipboard.hpp).
	void read_clipboard();
	// Its answer, once: false until there is one.
	bool take_clipboard(UserClipboard *out);

	// Every pass of the session's loop.
	void poll();

private:
	// The helper's ClipboardContents, from the thread that serves it.
	struct ClipboardSlot {
		std::mutex mutex;
		std::optional<UserClipboard> read;
	};

	bool start_helper();
	void stop_helper();
	static void serve(std::shared_ptr<HelperPipe> pipe, std::shared_ptr<ClientFileReads> reads,
		std::shared_ptr<std::atomic<bool>> alive, std::shared_ptr<ClipboardSlot> clipboard);

	std::function<TokenRef()> user_;
	std::shared_ptr<ClientFileReads> reads_;
	std::shared_ptr<HelperPipe> pipe_;
	std::shared_ptr<std::atomic<bool>> alive_;
	std::shared_ptr<ClipboardSlot> clipboard_ = std::make_shared<ClipboardSlot>();
	HANDLE process_ = nullptr;
	HANDLE job_ = nullptr;
	std::thread server_;
	bool offered_ = false; // the helper holds a list
};

} // namespace shade
