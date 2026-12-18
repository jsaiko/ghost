// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The session's clipboard (gdp-spec.md §7.9) as the clipboard helper
// (files/clipboard_helper.hpp) last saw it: the text copied here, for the
// viewer, and the files copied here in Explorer (CF_HDROP), whose list goes
// to the viewer instead (§7.12). The viewer's text goes on the clipboard
// through the helper too (ClipboardHelper::set_text).
//
// shade-session never touches the clipboard itself: under the service it
// runs as SYSTEM, which Windows shows a filtered clipboard (a copy made
// through OLE, Explorer's, is nothing but "DataObject" to it). The helper
// runs as the session's user and sees what their programs do.
//
// The helper's own offer of the viewer's files is no copy made here: it
// clears the files, unreported, so the viewer holds its own copy and the
// session copying the same files again still sends them.
#pragma once

#include "shade_files.pb.h"

#include <mutex>
#include <string>
#include <vector>

namespace shade {

class UserClipboard {
public:
	// What the helper says the clipboard holds now. Any thread (the one
	// that serves the helper).
	void changed(const files::ClipboardChanged &now);

	// The clipboard's text (wire form) as last read (empty if it holds
	// none), and whether it changed since the last call. Any thread.
	bool take_change(std::string *text);
	std::string current();
	// The same for the paths of the files it holds (UTF-8, absolute; none
	// when it holds no files).
	bool take_files_change(std::vector<std::string> *paths);
	std::vector<std::string> current_files();

private:
	std::mutex mutex_;
	std::string text_;
	bool changed_ = false;
	std::vector<std::string> files_;
	bool files_changed_ = false;
};

} // namespace shade
