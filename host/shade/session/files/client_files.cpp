// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/client_files.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "gdp/clipboard.hpp"
#include "gdp/file_transfer.hpp"
#include "shade_files.pb.h"

#include <userenv.h>

#include <algorithm>
#include <map>
#include <string>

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
// and the clipboard it reads (ClipboardContents) at most a clipboard's
// text and a list of paths.
constexpr uint32_t kMaxHelperFrame = (uint32_t)gdp::kMaxClipboardBytes + (1u << 20);
// How long the helper gets to take its offer off the clipboard and exit.
constexpr DWORD kHelperExitMs = 2000;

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

ClientFiles::ClientFiles(std::function<TokenRef()> user, std::function<void(const gdp::session::FileFetch &)> send_fetch)
	: user_(std::move(user)) {
	reads_ = std::make_shared<ClientFileReads>(
		[send_fetch = std::move(send_fetch)](uint64_t id, const ClientFileReads::Target &target, uint64_t offset,
			bool listing) {
			gdp::session::FileFetch fetch;
			fetch.set_fetch_id(id);
			fetch.set_list_id(target.list_id);
			fetch.set_index(target.index);
			fetch.set_offset(offset);
			fetch.set_listing(listing);
			send_fetch(fetch);
		});
}

ClientFiles::~ClientFiles() {
	// A read the helper's server thread waits in returns at once.
	reads_->close();
	stop_helper();
}

void ClientFiles::add_list(const gdp::session::FileList &list) {
	if (list.files_size() == 0) {
		if (offered_ && pipe_) {
			files::ToHelper msg;
			msg.mutable_withdraw();
			pipe_->send(msg);
		}
		offered_ = false;
		return;
	}
	if (!start_helper()) {
		return;
	}
	files::ToHelper msg;
	msg.mutable_offer()->set_list(list.SerializeAsString());
	if (!pipe_->send(msg)) {
		SHADE_LOG_ERROR("files: the clipboard helper is gone; the viewer's copy isn't on the clipboard");
		return;
	}
	offered_ = true;
	int count = 0;
	for (const gdp::session::FileListEntry &e : list.files()) {
		count += e.parent() == 0;
	}
	SHADE_LOG_INFO("files: the viewer copied %d file(s) (list %llu)", count, (unsigned long long)list.list_id());
}

void ClientFiles::answer(std::unique_ptr<gdp::Stream> stream, const gdp::session::FileAnswer &answer,
	std::vector<uint8_t> first) {
	reads_->answer(answer.fetch_id(), std::move(stream), std::move(first));
}

void ClientFiles::read_clipboard() {
	if (!start_helper()) {
		return;
	}
	files::ToHelper msg;
	msg.mutable_read_clipboard();
	if (!pipe_->send(msg)) {
		SHADE_LOG_ERROR("files: the clipboard helper is gone; the session's copy can't be read");
	}
}

bool ClientFiles::take_clipboard(UserClipboard *out) {
	std::lock_guard<std::mutex> lock(clipboard_->mutex);
	if (!clipboard_->read) {
		return false;
	}
	*out = std::move(*clipboard_->read);
	clipboard_->read.reset();
	return true;
}

void ClientFiles::poll() {
	reads_->dispatch();
}

bool ClientFiles::start_helper() {
	if (process_ && alive_ && *alive_) {
		return true;
	}
	stop_helper(); // a helper that died: whatever is left of it
	TokenRef user = user_ ? user_() : nullptr;
	if (!user) {
		SHADE_LOG_INFO("files: nobody is signed in to the session yet; the viewer's copy isn't on the clipboard");
		return false;
	}

	// Two pipes: ours to the helper's stdin-like end, and back.
	SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
	HANDLE to_read = nullptr, to_write = nullptr, from_read = nullptr, from_write = nullptr;
	if (!CreatePipe(&to_read, &to_write, &sa, 0)) {
		SHADE_LOG_ERROR("files: CreatePipe: %s", win_error_text(GetLastError()).c_str());
		return false;
	}
	if (!CreatePipe(&from_read, &from_write, &sa, 0)) {
		SHADE_LOG_ERROR("files: CreatePipe: %s", win_error_text(GetLastError()).c_str());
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
		SHADE_LOG_ERROR("files: cannot start the clipboard helper: %s", win_error_text(error).c_str());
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
		SHADE_LOG_INFO("files: the clipboard helper isn't tied to this process: %s",
			win_error_text(GetLastError()).c_str());
	}
	ResumeThread(pi.hThread);
	CloseHandle(pi.hThread);
	process_ = pi.hProcess;
	pipe_ = std::make_shared<HelperPipe>(from_read, to_write, kMaxHelperFrame);
	alive_ = std::make_shared<std::atomic<bool>>(true);
	server_ = std::thread(serve, pipe_, reads_, alive_, clipboard_);
	SHADE_LOG_INFO("files: started the clipboard helper (pid %lu)", pi.dwProcessId);
	return true;
}

void ClientFiles::stop_helper() {
	if (pipe_) {
		// Its end of the channel: it takes its offer back and exits.
		pipe_->close_send();
	}
	if (process_) {
		if (WaitForSingleObject(process_, kHelperExitMs) != WAIT_OBJECT_0) {
			SHADE_LOG_INFO("files: the clipboard helper didn't exit; ending it");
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
	offered_ = false;
}

void ClientFiles::serve(std::shared_ptr<HelperPipe> pipe, std::shared_ptr<ClientFileReads> reads,
	std::shared_ptr<std::atomic<bool>> alive, std::shared_ptr<ClipboardSlot> clipboard) {
	std::map<uint64_t, std::unique_ptr<ClientFileReads::Read>> open;
	std::vector<uint8_t> buf;
	files::FromHelper msg;
	while (pipe->receive(&msg)) {
		SHADE_LOG_DEBUG("files: the clipboard helper asks: %d", (int)msg.msg_case());
		switch (msg.msg_case()) {
		case files::FromHelper::kOpen: {
			const files::Open &o = msg.open();
			if (open.size() >= kMaxOpen && !open.count(o.handle())) {
				open.erase(open.begin());
			}
			open[o.handle()] = reads->post({o.list_id(), o.index()}, o.offset());
			break;
		}
		case files::FromHelper::kRead: {
			files::ToHelper reply;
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
			files::ListingReply *r = reply.mutable_listing();
			std::vector<gdp::session::FileListing> frames;
			if (reads->post_listing({msg.listing().list_id(), msg.listing().index()})
					->listing(&frames, kReadTimeoutMs)) {
				r->set_ok(true);
				for (const gdp::session::FileListing &f : frames) {
					r->add_frames(f.SerializeAsString());
				}
			}
			pipe->send(reply);
			break;
		}
		case files::FromHelper::kClipboard: {
			const files::ClipboardContents &c = msg.clipboard();
			if (!c.ok()) {
				SHADE_LOG_INFO("files: the clipboard helper couldn't open the clipboard to read a copy");
				break;
			}
			UserClipboard read;
			read.sequence = c.sequence();
			read.ours = c.ours();
			read.paths.assign(c.paths().begin(), c.paths().end());
			read.text = c.text();
			std::lock_guard<std::mutex> lock(clipboard->mutex);
			clipboard->read = std::move(read);
			break;
		}
		default: break; // a newer helper's: nothing to answer
		}
	}
	*alive = false;
}

} // namespace shade
