// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The running shade-session's end of `shade-session --report`
// (report_pipe.hpp), wraith's ReportServer for Windows. A thread of its own
// waits on the pipe; each request is handed to the network loop, which
// alone may touch the SessionServer, through poll(): the connection's
// status, and the viewer's DiagnosticsReport (gdp-spec.md §7.11), waited for
// up to kClientTimeoutMs. The thread adds this process's recent log and
// answers.
//
// shade-session may run as SYSTEM, and the log and the viewer's report are
// the session's user's business only: the pipe answers only a process in
// this Windows session (GetNamedPipeClientSessionId), takes no remote
// clients, and is created first so nobody else can serve its name.
#pragma once

#include <windows.h>

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace shade {

class SessionServer;

class ReportServer {
public:
	ReportServer() = default;
	~ReportServer();
	ReportServer(const ReportServer &) = delete;
	ReportServer &operator=(const ReportServer &) = delete;

	// Creates this Windows session's pipe and starts the thread. False, with
	// the reason logged, leaves the session without reports.
	bool start();
	void stop();

	// On the network loop, as often as it runs: starts a waiting request,
	// and finishes one whose viewer answered or ran out of time.
	void poll(SessionServer &server);

private:
	void run();
	// Answers one connected client.
	void serve(HANDLE pipe);
	// Hands the network loop's half to the waiting thread.
	void finish(const std::string &client_text);

	HANDLE pipe_ = INVALID_HANDLE_VALUE;
	HANDLE stop_event_ = nullptr;
	DWORD session_id_ = 0;
	std::thread thread_;

	// The request in flight, guarded by mutex_.
	std::mutex mutex_;
	std::condition_variable done_cv_;
	bool wanted_ = false;  // the thread waits for poll() to take it
	bool started_ = false; // poll() asked the viewer
	bool done_ = false;
	bool stopping_ = false;
	uint64_t deadline_us_ = 0;
	std::string host_text_;
	std::string client_text_;
};

} // namespace shade
