// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The clipboard helper (files_helper.hpp), as shade runs it: this
// same program started again as the session's user (`shade -F`),
// which does all clipboard work. It watches the clipboard and tells this
// process what each copy holds (on_clipboard), puts the viewer's text on it
// (set_text), and puts the viewer's copied files on it (ClientFiles, which
// serves the reads a paste makes, set_reads).
//
// Why a process of its own: under the service this one runs as SYSTEM,
// which Windows shows a filtered clipboard (a copy made through OLE is
// nothing but "DataObject" to it), and the virtual files a paste reads by
// calling into the clipboard's object over COM must not come from SYSTEM
// either (client_files.hpp).
//
// It starts once a viewer with "clipboard" has come (want()) and someone is
// signed in to the session, and keeps running, so the clipboard's state
// here stays current while no viewer is attached; it is started again if it
// dies. It ends with this object, or with this process (a job object).
// Session thread only, but on_clipboard, which the thread that serves the
// helper calls, and set_reads.
#pragma once

#include "session/files/client_file_reads.hpp"
#include "session/files/helper_pipe.hpp"
#include "session/files/user_token.hpp"
#include "shade_files.pb.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace shade {

class ClipboardHelper {
public:
	// What the clipboard holds now, from the helper's thread.
	using ClipboardListener = std::function<void(const files::ClipboardChanged &)>;

	// `user`: who the helper runs as (null: nobody signed in yet).
	ClipboardHelper(std::function<TokenRef()> user, ClipboardListener on_clipboard);
	// Ends the helper, which takes its offer off the clipboard.
	~ClipboardHelper();
	ClipboardHelper(const ClipboardHelper &) = delete;
	ClipboardHelper &operator=(const ClipboardHelper &) = delete;

	// Keeps the helper running from here on: started by poll(), now or as
	// soon as someone is signed in.
	void want();
	// Starts the helper now if it isn't running; false if it can't be.
	bool start();
	// Every pass of the session's loop: starts it if wanted and not running,
	// at most once a second.
	void poll();

	// To the helper, if it is running; false if not.
	bool send(const files::ToHelper &msg);
	// Puts the viewer's text (wire form) on the clipboard; if the helper
	// isn't running yet (a viewer sends its text as it attaches, often
	// before Windows has signed the user in), once it starts.
	void set_text(const std::string &text);

	// What serves the helper's reads of the viewer's files; null fails them.
	// Any thread.
	void set_reads(std::shared_ptr<ClientFileReads> reads);

private:
	// What the thread that serves the helper shares with this object.
	struct Shared {
		ClipboardListener on_clipboard;
		std::mutex mutex;
		std::shared_ptr<ClientFileReads> reads; // under `mutex`
	};

	bool running() const;
	void stop();
	static void serve(std::shared_ptr<HelperPipe> pipe, std::shared_ptr<Shared> shared,
		std::shared_ptr<std::atomic<bool>> alive);

	std::function<TokenRef()> user_;
	std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
	std::shared_ptr<HelperPipe> pipe_;
	std::shared_ptr<std::atomic<bool>> alive_;
	HANDLE process_ = nullptr;
	HANDLE job_ = nullptr;
	std::thread server_;
	bool wanted_ = false;
	uint64_t next_try_us_ = 0;  // poll()'s next start, after one that failed or died
	bool told_no_user_ = false; // "nobody is signed in" is logged once
	std::optional<std::string> pending_text_; // set_text()'s, for a helper not yet started
};

} // namespace shade
