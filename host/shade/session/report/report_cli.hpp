// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// `shade-session --report [directory]`, wraith --report's counterpart: run by
// the user inside the remote Windows session, it collects what a person
// helping with a problem would ask for into
// <directory>\ghost-report-<date>-<time>.zip (default: the user's desktop):
//
//   shade-status.txt  what the running session negotiated, and its rate
//                     control now (via report_pipe.hpp)
//   client.txt        the viewer's own report (gdp-spec.md §7.11)
//   shade-session.log the running shade-session's recent log
//   settings.txt      shade's switches under HKLM\SOFTWARE\ghost\wrds, and
//                     the policies the README asks for
//   system.txt        Windows, the session, its monitors
//   gpu.txt           the display adapters and their drivers
//
// Nothing is sent anywhere. shade.exe's log and ghost-wrds', ghost-idd's
// and ghost-audio's are the whole host's, other users' sessions included,
// and stay with an administrator; the report says so. A missing piece is
// noted in the report, not a reason to fail.
#pragma once

namespace shade {

// The exit status of the command: 0 once the report is written.
int run_report_mode(const char *directory);

} // namespace shade
