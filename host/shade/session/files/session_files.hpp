// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// File transfer for one viewer (gdp-spec.md §7.12), made as it is accepted
// with "file" and gone when it goes, cancelling whatever is under way:
//
// - files the viewer sends, into the user's Downloads (FileReceiver);
// - with "clipboard" too, the files the user copies in Explorer, listed for
//   the viewer and read when it asks (FileSender);
// - with "file-clipboard", what is in copied folders, and the viewer's own
//   copies on the session's clipboard for a paste here (ClientFiles).
//
// Session thread only.
#pragma once

#include "session/files/client_files.hpp"
#include "session/files/file_receiver.hpp"
#include "session/files/file_sender.hpp"
#include "session/files/user_token.hpp"
#include "session/session_server.hpp"

#include <memory>
#include <string>
#include <vector>

namespace shade {

class SessionFiles {
public:
	// `copied`: the files the clipboard holds as the viewer is accepted,
	// listed for it at once (§7.12).
	SessionFiles(SessionServer *server, SessionUser *user, const SessionServer::ViewerTerms &terms,
		const std::vector<std::string> &copied);
	~SessionFiles();
	SessionFiles(const SessionFiles &) = delete;
	SessionFiles &operator=(const SessionFiles &) = delete;

	void add_stream(std::unique_ptr<gdp::Stream> stream);
	// The clipboard now holds these files (none: no longer any).
	void copied_files_changed(const std::vector<std::string> &paths);
	// The viewer's copied files (file-clipboard).
	void client_list(const gdp::session::FileList &list);
	// Has the clipboard helper read the clipboard as the user, for a copy
	// SYSTEM can't read; and its answer, once ready.
	void read_clipboard_as_user();
	bool take_user_clipboard(UserClipboard *out);

	// Every pass of the session's loop.
	void poll();

private:
	SessionServer *server_;
	bool tree_ = false; // file-clipboard
	std::unique_ptr<FileReceiver> receiver_;
	std::unique_ptr<FileSender> sender_;
	std::unique_ptr<ClientFiles> client_files_;
	// A protocol error a stream reported, to close the viewer with outside
	// its callback; 0 if none.
	uint64_t close_code_ = 0;
	// Whether the last list sent (or being built) was empty: an empty one
	// isn't sent again.
	bool last_list_empty_ = true;
};

} // namespace shade
