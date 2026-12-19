// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/clipboard_helper.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "gdp/clipboard.hpp"
#include "gdp/clock.hpp"
#include "gdp/file_transfer.hpp"

#include <userenv.h>

#include <algorithm>
#include <map>
#include <vector>

namespace shade {

namespace {

// How long one read waits on the viewer. ClientFileReads fails a request
// the viewer has gone quiet on well before; this is the backstop.
constexpr uint32_t kReadTimeoutMs = 2 * gdp::kFileReplyTimeoutMs;
// The most a Read asks for at once: the size of a ReadReply.
constexpr uint32_t kMaxRead = 1u << 20;
// Reads the helper may have open at once. Explorer reads one file at a
// time; more than this is a helper that forgets to close them.
constexpr size_t kMaxOpen = 64;
// The largest frame taken from the helper: its requests are a few bytes,
// and what the clipboard holds (ClipboardChanged) at most a clipboard's
// text and a list of paths.
constexpr uint32_t kMaxHelperFrame = (uint32_t)gdp::kMaxClipboardBytes + (1u << 20);
// How long the helper gets to take its offer off the clipboard and exit.
constexpr DWORD kHelperExitMs = 2000;
// How often poll() tries again to start a helper that couldn't start, or
// died.
constexpr uint64_t kRetryUs = 1'000'000;

// A handle the helper inherits, made for it.
HANDLE inheritable(HANDLE h) {
	HANDLE dup = nullptr;
	if (!h || h == INVALID_HANDLE_VALUE ||
		!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
		return nullptr;
	}
	return dup;
}

} // namespace

ClipboardHelper::ClipboardHelper(std::function<TokenRef()> user, ClipboardListener on_clipboard)
	: user_(std::move(user)) {
	shared_->on_clipboard = std::move(on_clipboard);
}

ClipboardHelper::~ClipboardHelper() {
	stop();
}

void ClipboardHelper::want() {
	wanted_ = true;
}

bool ClipboardHelper::running() const {
	return process_ && alive_ && *alive_;
}

void ClipboardHelper::poll() {
	if (!wanted_ || running()) {
		return;
	}
	uint64_t now = gdp::monotonic_us();
	if (now < next_try_us_) {
		return;
	}
	if (process_) {
		SHADE_LOG_INFO("clipboard: the clipboard helper exited; starting it again");
	}
	if (!start()) {
		next_try_us_ = now + kRetryUs;
	}
}

bool ClipboardHelper::send(const files::ToHelper &msg) {
	return running() && pipe_->send(msg);
}

void ClipboardHelper::set_text(const std::string &text) {
	files::ToHelper msg;
	msg.mutable_set_text()->set_text(text);
	if (send(msg)) {
		pending_text_.reset();
		return;
	}
	if (!pending_text_) {
		SHADE_LOG_INFO("clipboard: no clipboard helper running yet; the viewer's text goes on the clipboard when "
					   "it starts");
	}
	pending_text_ = text; // only the latest counts
}

void ClipboardHelper::set_reads(std::shared_ptr<ClientFileReads> reads) {
	std::lock_guard<std::mutex> lock(shared_->mutex);
	shared_->reads = std::move(reads);
}

bool ClipboardHelper::start() {
	if (running()) {
		return true;
	}
	stop(); // a helper that died: whatever is left of it
	TokenRef user = user_ ? user_() : nullptr;
	if (!user) {
		if (!told_no_user_) {
			SHADE_LOG_INFO("clipboard: nobody is signed in to the session yet; no clipboard until someone is");
			told_no_user_ = true;
		}
		return false;
	}

	// Two pipes: ours to the helper's stdin-like end, and back.
	SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
	HANDLE to_read = nullptr, to_write = nullptr, from_read = nullptr, from_write = nullptr;
	if (!CreatePipe(&to_read, &to_write, &sa, 0)) {
		SHADE_LOG_ERROR("clipboard: CreatePipe: %s", win_error_text(GetLastError()).c_str());
		return false;
	}
	if (!CreatePipe(&from_read, &from_write, &sa, 0)) {
		SHADE_LOG_ERROR("clipboard: CreatePipe: %s", win_error_text(GetLastError()).c_str());
		CloseHandle(to_read);
		CloseHandle(to_write);
		return false;
	}
	// Ours stay here.
	SetHandleInformation(to_write, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(from_read, HANDLE_FLAG_INHERIT, 0);
	// Its log lines go where ours do.
	HANDLE err = inheritable(GetStdHandle(STD_ERROR_HANDLE));

	wchar_t exe[MAX_PATH];
	GetModuleFileNameW(nullptr, exe, MAX_PATH);
	std::wstring cmd = L"\"" + std::wstring(exe) + L"\" -F " + std::to_wstring((uintptr_t)to_read) + L" " +
		std::to_wstring((uintptr_t)from_write);
	if (log_enabled(LogLevel::Debug)) {
		cmd += L" -v";
	}

	// Only the pipes (and the log) are inherited, nothing else of SYSTEM's.
	HANDLE inherit[3] = {to_read, from_write, err};
	DWORD inherit_count = err ? 3 : 2;
	SIZE_T attr_size = 0;
	InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
	std::vector<uint8_t> attr_buf(attr_size);
	auto *attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
	InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size);
	UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, inherit_count * sizeof(HANDLE),
		nullptr, nullptr);

	STARTUPINFOEXW si{};
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdError = err;
	wchar_t desktop[] = L"winsta0\\default";
	si.StartupInfo.lpDesktop = desktop;
	si.lpAttributeList = attrs;
	PROCESS_INFORMATION pi{};
	DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
	BOOL created = FALSE;
	if (running_as_system()) {
		// As the user, with their environment: the token is the one Explorer
		// runs with, so the helper is no more than another of their programs.
		void *env = nullptr;
		CreateEnvironmentBlock(&env, user.get(), FALSE);
		created = CreateProcessAsUserW(static_cast<HANDLE>(user.get()), exe, cmd.data(), nullptr, nullptr, TRUE,
			flags, env, nullptr, &si.StartupInfo, &pi);
		if (env) {
			DestroyEnvironmentBlock(env);
		}
	} else {
		created = CreateProcessW(exe, cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si.StartupInfo,
			&pi);
	}
	DWORD error = created ? 0 : GetLastError();
	DeleteProcThreadAttributeList(attrs);
	// The helper's ends are its own now; with ours of them closed, its exit
	// ends the channel.
	CloseHandle(to_read);
	CloseHandle(from_write);
	if (err) {
		CloseHandle(err);
	}
	if (!created) {
		SHADE_LOG_ERROR("clipboard: cannot start the clipboard helper: %s", win_error_text(error).c_str());
		CloseHandle(to_write);
		CloseHandle(from_read);
		return false;
	}

	// It goes with this process, however this process ends.
	job_ = CreateJobObjectW(nullptr, nullptr);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
	limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!job_ || !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
		!AssignProcessToJobObject(job_, pi.hProcess)) {
		SHADE_LOG_INFO("clipboard: the clipboard helper isn't tied to this process: %s",
			win_error_text(GetLastError()).c_str());
	}
	ResumeThread(pi.hThread);
	CloseHandle(pi.hThread);
	process_ = pi.hProcess;
	pipe_ = std::make_shared<HelperPipe>(from_read, to_write, kMaxHelperFrame);
	alive_ = std::make_shared<std::atomic<bool>>(true);
	server_ = std::thread(serve, pipe_, shared_, alive_);
	told_no_user_ = false;
	SHADE_LOG_INFO("clipboard: started the clipboard helper (pid %lu)", pi.dwProcessId);
	if (pending_text_) {
		std::string text = std::move(*pending_text_);
		pending_text_.reset();
		set_text(text);
	}
	return true;
}

void ClipboardHelper::stop() {
	if (pipe_) {
		// Its end of the channel: it takes its offer back and exits.
		pipe_->close_send();
	}
	if (process_) {
		if (WaitForSingleObject(process_, kHelperExitMs) != WAIT_OBJECT_0) {
			SHADE_LOG_INFO("clipboard: the clipboard helper didn't exit; ending it");
			TerminateProcess(process_, 1);
			WaitForSingleObject(process_, kHelperExitMs);
		}
		CloseHandle(process_);
		process_ = nullptr;
	}
	// Its end of the pipe went with it: the server thread's receive() fails.
	if (server_.joinable()) {
		server_.join();
	}
	if (job_) {
		CloseHandle(job_);
		job_ = nullptr;
	}
	pipe_.reset();
	alive_.reset();
}

void ClipboardHelper::serve(std::shared_ptr<HelperPipe> pipe, std::shared_ptr<Shared> shared,
	std::shared_ptr<std::atomic<bool>> alive) {
	auto reads = [&shared] {
		std::lock_guard<std::mutex> lock(shared->mutex);
		return shared->reads;
	};
	std::map<uint64_t, std::unique_ptr<ClientFileReads::Read>> open;
	std::vector<uint8_t> buf;
	files::FromHelper msg;
	while (pipe->receive(&msg)) {
		switch (msg.msg_case()) {
		case files::FromHelper::kOpen: {
			const files::Open &o = msg.open();
			if (open.size() >= kMaxOpen && !open.count(o.handle())) {
				open.erase(open.begin());
			}
			// With no viewer to read from, nothing: its Reads fail.
			if (std::shared_ptr<ClientFileReads> r = reads()) {
				open[o.handle()] = r->post({o.list_id(), o.index()}, o.offset());
			} else {
				open.erase(o.handle());
			}
			break;
		}
		case files::FromHelper::kRead: {
			files::ToHelper reply;
			reply.set_request(msg.request());
			files::ReadReply *r = reply.mutable_read();
			auto it = open.find(msg.read().handle());
			if (it == open.end()) {
				r->set_failed(true);
			} else {
				buf.resize(std::clamp<uint32_t>(msg.read().max(), 1, kMaxRead));
				int64_t n = it->second->read(buf.data(), buf.size(), kReadTimeoutMs);
				if (n > 0) {
					r->set_data(buf.data(), (size_t)n);
				} else if (n == 0) {
					r->set_end(true);
				} else {
					r->set_failed(true);
				}
			}
			pipe->send(reply);
			break;
		}
		case files::FromHelper::kClose: open.erase(msg.close().handle()); break;
		case files::FromHelper::kListing: {
			files::ToHelper reply;
			reply.set_request(msg.request());
			files::ListingReply *r = reply.mutable_listing();
			std::vector<gdp::session::FileListing> frames;
			std::shared_ptr<ClientFileReads> source = reads();
			if (source &&
				source->post_listing({msg.listing().list_id(), msg.listing().index()})->listing(&frames, kReadTimeoutMs)) {
				r->set_ok(true);
				for (gdp::session::FileListing &f : frames) {
					*r->add_frames() = std::move(f);
				}
			}
			pipe->send(reply);
			break;
		}
		case files::FromHelper::kClipboardChanged:
			if (shared->on_clipboard) {
				shared->on_clipboard(msg.clipboard_changed());
			}
			break;
		default: break; // a newer helper's: nothing to answer
		}
	}
	*alive = false;
}

} // namespace shade
