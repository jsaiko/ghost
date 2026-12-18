// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The clipboard helper (`shade-session -F IN OUT`): shade-session started
// again, as the session's user, to put the viewer's copied files on the
// session's clipboard as Explorer's virtual files (client_files.hpp says
// why it is a process of its own). The clipboard holds an IDataObject
// offering
//
// - CFSTR_FILEDESCRIPTORW: every file and folder by its path from the paste
//   target (ClientFileTree), the folders the viewer left unlisted asked for
//   first;
// - CFSTR_FILECONTENTS: an IStream per file, whose reads come from the
//   viewer, through shade-session, as Explorer makes them;
// - CFSTR_PREFERREDDROPEFFECT: always a copy, never a cut;
// - kClientFilesFormat, so shade-session knows the clipboard holds this
//   offer, not something the user copied, and
//   "ExcludeClipboardContentFromMonitorProcessing", which keeps it out of
//   Win+V's history and the cloud clipboard;
//
// and IDataObjectAsyncCapability, so Explorer copies on a thread of its
// own, with its progress dialog, rather than on its UI's.
//
// It is also shade-session's only reader and writer of the clipboard: under
// the service shade-session runs as SYSTEM, which Windows shows a filtered
// clipboard (a copy made through OLE, Explorer's or this offer, is nothing
// but "DataObject" to it). The helper sees what the user's programs do. Its
// window listens for clipboard changes (WM_CLIPBOARDUPDATE) and sends each
// copy's files (CF_HDROP) and text (CF_UNICODETEXT) to shade-session,
// once as it starts too; it puts the viewer's text on the clipboard.
//
// Explorer's calls come in over COM to the helper's main thread (an STA),
// which blocks in a read until the viewer's bytes come. A thread of its own
// reads the pipe: the offers and text it hands to the main thread's window,
// the answers to the main thread's waiting requests. When shade-session closes
// the pipe, the helper takes its offer off the clipboard (never
// OleFlushClipboard: that would fetch every file) and exits.
#pragma once

#include <windows.h>

namespace shade {

// The clipboard format that marks the helper's offer.
inline constexpr const wchar_t *kClientFilesFormat = L"Ghost.ClientFiles";

// Runs the helper on the inherited pipe handles; returns its exit code.
int run_files_helper(HANDLE in, HANDLE out);

} // namespace shade
