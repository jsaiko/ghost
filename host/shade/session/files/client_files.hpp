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
// session could call into. So the clipboard's side runs in the clipboard
// helper, this same program started as the session's user
// (clipboard_helper.hpp, files_helper.hpp), and every read it makes comes
// back here over a pipe (proto/shade_files.proto), to the thread that
// serves it, which reads through ClientFileReads, which asks the viewer
// with FileFetch.
//
// One per viewer with file-clipboard: going, it fails every read under way
// and takes the offer off the clipboard. Session thread only.
#pragma once

#include "session.pb.h"
#include "session/files/client_file_reads.hpp"
#include "session/files/clipboard_helper.hpp"

#include <functional>
#include <memory>
#include <vector>

namespace shade {

class ClientFiles {
public:
	// `reads` asks the viewer for what a paste reads (SessionFiles's, which
	// it dispatches and answers). `helper` outlives this.
	ClientFiles(ClipboardHelper *helper, std::shared_ptr<ClientFileReads> reads);
	~ClientFiles();
	ClientFiles(const ClientFiles &) = delete;
	ClientFiles &operator=(const ClientFiles &) = delete;

	// A FileList from the viewer: on the clipboard in place of what is there;
	// an empty one takes the offer back.
	void add_list(const gdp::session::FileList &list);
	// The viewer's answer to one of our FileFetches.
	void answer(std::unique_ptr<gdp::Stream> stream, const gdp::session::FileAnswer &answer,
		std::vector<uint8_t> first);

	// Every pass of the session's loop.
	void poll();

private:
	ClipboardHelper *helper_;
	std::shared_ptr<ClientFileReads> reads_;
	bool offered_ = false; // the helper holds a list
};

} // namespace shade
