// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/report/report_server.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "gdp/clock.hpp"
#include "session/report/report_pipe.hpp"
#include "session/session_server.hpp"

#include <sddl.h>

#include <chrono>
#include <cstring>

namespace shade {

namespace {

// How long the viewer has to answer. One that is gone, or older than the
// request, never does; the report then goes ahead without it.
constexpr uint64_t kClientTimeoutUs = 5'000'000;
// How long the thread waits for the network loop on top of that.
constexpr int kLoopMarginMs = 3000;
// How long a connected client has to send its request, and to take the
// answer.
constexpr DWORD kRequestWaitMs = 2000;
constexpr DWORD kAnswerWaitMs = 5000;

// SYSTEM may do anything; any signed-in account may connect (read, write,
// read attributes, synchronize) but not create an instance of its own. Who
// connected is checked by session afterwards.
constexpr wchar_t kPipeSddl[] = L"D:P(A;;GA;;;SY)(A;;0x00100083;;;AU)";

// One overlapped read or write of exactly `len` bytes, given up after
// `timeout_ms` or when `stop` is set.
bool pipe_io(HANDLE pipe, HANDLE stop, bool write, void *data, DWORD len, DWORD timeout_ms) {
	auto *p = static_cast<uint8_t *>(data);
	HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!event) {
		return false;
	}
	bool ok = true;
	while (ok && len > 0) {
		OVERLAPPED ov{};
		ov.hEvent = event;
		ResetEvent(event);
		DWORD n = 0;
		BOOL started = write ? WriteFile(pipe, p, len, nullptr, &ov) : ReadFile(pipe, p, len, nullptr, &ov);
		if (!started && GetLastError() != ERROR_IO_PENDING) {
			ok = false;
			break;
		}
		HANDLE waits[2] = {event, stop};
		DWORD w = WaitForMultipleObjects(2, waits, FALSE, timeout_ms);
		if (w != WAIT_OBJECT_0) {
			CancelIoEx(pipe, &ov);
			GetOverlappedResult(pipe, &ov, &n, TRUE);
			ok = false;
			break;
		}
		if (!GetOverlappedResult(pipe, &ov, &n, FALSE) || n == 0) {
			ok = false;
			break;
		}
		p += n;
		len -= n;
	}
	CloseHandle(event);
	return ok;
}

} // namespace

ReportServer::~ReportServer() {
	stop();
}

bool ReportServer::start() {
	if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id_)) {
		SHADE_LOG_ERROR("report: cannot tell this process's session: %s", win_error_text(GetLastError()).c_str());
		return false;
	}
	PSECURITY_DESCRIPTOR sd = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kPipeSddl, SDDL_REVISION_1, &sd, nullptr)) {
		SHADE_LOG_ERROR("report: %s", win_error_text(GetLastError()).c_str());
		return false;
	}
	SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
	std::wstring name = report::pipe_name(session_id_);
	// FIRST_PIPE_INSTANCE: if someone else serves the name already, this
	// fails rather than queueing behind them.
	pipe_ = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
		PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 64 * 1024, 64 * 1024, 0, &sa);
	DWORD error = GetLastError();
	LocalFree(sd);
	if (pipe_ == INVALID_HANDLE_VALUE) {
		SHADE_LOG_ERROR("report: cannot serve %s: %s", to_utf8(name).c_str(), win_error_text(error).c_str());
		return false;
	}
	stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	thread_ = std::thread(&ReportServer::run, this);
	SHADE_LOG_INFO("report: serving %s", to_utf8(name).c_str());
	return true;
}

void ReportServer::stop() {
	if (thread_.joinable()) {
		SetEvent(stop_event_);
		{
			std::lock_guard<std::mutex> lock(mutex_);
			stopping_ = true;
		}
		done_cv_.notify_all();
		thread_.join();
	}
	if (pipe_ != INVALID_HANDLE_VALUE) {
		CloseHandle(pipe_);
		pipe_ = INVALID_HANDLE_VALUE;
	}
	if (stop_event_) {
		CloseHandle(stop_event_);
		stop_event_ = nullptr;
	}
}

void ReportServer::run() {
	HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	while (WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
		OVERLAPPED ov{};
		ov.hEvent = event;
		ResetEvent(event);
		bool connected = ConnectNamedPipe(pipe_, &ov) != FALSE;
		DWORD error = GetLastError();
		if (!connected && error == ERROR_PIPE_CONNECTED) {
			connected = true;
		} else if (!connected && error == ERROR_IO_PENDING) {
			HANDLE waits[2] = {event, stop_event_};
			if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
				DWORD n = 0;
				CancelIoEx(pipe_, &ov);
				GetOverlappedResult(pipe_, &ov, &n, TRUE);
				break;
			}
			DWORD n = 0;
			connected = GetOverlappedResult(pipe_, &ov, &n, FALSE) != FALSE;
		}
		if (connected) {
			serve(pipe_);
			FlushFileBuffers(pipe_);
		} else {
			SHADE_LOG_ERROR("report: waiting for a client: %s", win_error_text(GetLastError()).c_str());
			WaitForSingleObject(stop_event_, 1000);
		}
		DisconnectNamedPipe(pipe_);
	}
	CloseHandle(event);
}

void ReportServer::serve(HANDLE pipe) {
	ULONG client_session = 0;
	if (!GetNamedPipeClientSessionId(pipe, &client_session) || client_session != session_id_) {
		SHADE_LOG_INFO("report: refused a client from Windows session %lu", client_session);
		return;
	}
	char request[sizeof report::kRequest];
	if (!pipe_io(pipe, stop_event_, false, request, sizeof request, kRequestWaitMs) ||
		memcmp(request, report::kRequest, sizeof request) != 0) {
		SHADE_LOG_INFO("report: a client sent no request");
		return;
	}
	SHADE_LOG_INFO("report: collecting a support report");

	std::string host_text;
	std::string client_text;
	{
		std::unique_lock<std::mutex> lock(mutex_);
		wanted_ = true;
		started_ = false;
		done_ = false;
		done_cv_.wait_for(lock, std::chrono::microseconds(kClientTimeoutUs) + std::chrono::milliseconds(kLoopMarginMs),
			[this] { return done_ || stopping_; });
		if (done_) {
			host_text = std::move(host_text_);
			client_text = std::move(client_text_);
		} else {
			host_text = "shade-session's network loop did not answer\n";
			client_text = "not asked\n";
		}
		wanted_ = false;
		host_text_.clear();
		client_text_.clear();
	}

	std::string answer;
	report::append_text(&answer, host_text);
	report::append_text(&answer, client_text.size() <= report::kMaxTextBytes ? client_text : "(too long)\n");
	report::append_text(&answer, log_recent());
	if (!pipe_io(pipe, stop_event_, true, answer.data(), (DWORD)answer.size(), kAnswerWaitMs)) {
		SHADE_LOG_INFO("report: the client went away before taking the answer");
	}
}

void ReportServer::poll(SessionServer &server) {
	bool start = false;
	bool timed_out = false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!wanted_ || done_) {
			return;
		}
		if (!started_) {
			started_ = true;
			start = true;
			deadline_us_ = gdp::monotonic_us() + kClientTimeoutUs;
		} else {
			timed_out = gdp::monotonic_us() >= deadline_us_;
		}
	}
	// Outside the lock: the viewer's answer may come back through finish()
	// at once.
	if (start) {
		std::string status = server.status_text();
		{
			std::lock_guard<std::mutex> lock(mutex_);
			host_text_ = std::move(status);
		}
		if (!server.request_client_diagnostics([this](std::string text) { finish(text); })) {
			finish("not asked: no viewer is attached\n");
		}
	} else if (timed_out) {
		server.cancel_client_diagnostics();
		finish("not answered within 5 s (a viewer older than this request?)\n");
	}
}

void ReportServer::finish(const std::string &client_text) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (!wanted_ || done_) {
		return;
	}
	client_text_ = client_text;
	done_ = true;
	done_cv_.notify_all();
}

} // namespace shade
