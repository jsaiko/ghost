// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/files_helper.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "gdp/clipboard.hpp"
#include "gdp/file_transfer.hpp"
#include "session.pb.h"
#include "session/files/client_file_tree.hpp"
#include "session/files/helper_pipe.hpp"
#include "session/files/user_token.hpp"
#include "shade_files.pb.h"

#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace shade {

namespace {

// Listing the folders a list left unlisted, at paste time: past this,
// nothing is pasted rather than half a tree.
constexpr auto kFillTimeout = std::chrono::seconds(60);
// How long a request waits for shade's answer: past its own
// backstop on the viewer (twice gdp::kFileReplyTimeoutMs), so an answer
// always comes first unless shade is stuck.
constexpr uint32_t kCallTimeoutMs = 3 * gdp::kFileReplyTimeoutMs;
// The most one request asks for: what shade answers at most.
constexpr ULONG kMaxRead = 1u << 20;
// OleSetClipboard while another program has the clipboard open
// (CLIPBRD_E_CANT_OPEN): tries.
constexpr int kClipboardTries = 10;

// A change is read this long after the clipboard says so, not at once: the
// program that copied may not be done with it (OleSetClipboard is often
// followed by OleFlushClipboard, which can't open a clipboard someone is
// reading), and one copy often tells the listener more than once.
constexpr UINT_PTR kReadTimer = 1;
constexpr UINT kReadDelayMs = 50;
// A copy whose clipboard can't be opened -- the program that copied holds it
// open while it renders, as Explorer does a file list -- is read again on
// the same timer, this many times (about a second), rather than lost. A
// timer, not a wait: the main thread serves Explorer's pastes.
constexpr int kReadRetries = 20;

constexpr UINT kOfferMessage = WM_APP + 1;
constexpr UINT kWithdrawMessage = WM_APP + 2;
constexpr UINT kQuitMessage = WM_APP + 3;
constexpr UINT kSetTextMessage = WM_APP + 4;

// Wire text (LF) to the clipboard's (CRLF), and back. A lone CR is left
// as it is either way.
std::string to_crlf(const std::string &s) {
	std::string out;
	out.reserve(s.size() + s.size() / 16);
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] == '\n' && (i == 0 || s[i - 1] != '\r')) {
			out += '\r';
		}
		out += s[i];
	}
	return out;
}

std::string to_lf(const std::string &s) {
	std::string out;
	out.reserve(s.size());
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') {
			continue;
		}
		out += s[i];
	}
	return out;
}

// The formats a clipboard holds, for a log line. The clipboard is open.
std::string format_names() {
	std::string out;
	for (UINT f = EnumClipboardFormats(0); f != 0; f = EnumClipboardFormats(f)) {
		wchar_t name[128];
		int n = GetClipboardFormatNameW(f, name, 128);
		out += (out.empty() ? "" : ", ") + (n > 0 ? to_utf8(std::wstring(name, (size_t)n)) : std::to_string(f));
	}
	return out.empty() ? "none" : out;
}

struct Formats {
	CLIPFORMAT descriptor = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
	CLIPFORMAT contents = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILECONTENTS));
	CLIPFORMAT drop_effect = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT));
	CLIPFORMAT ours = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(kClientFilesFormat));
	CLIPFORMAT no_history =
		static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing"));
};

const Formats &formats() {
	static const Formats f;
	return f;
}

FORMATETC format_of(CLIPFORMAT cf, DWORD tymed) {
	return FORMATETC{cf, nullptr, DVASPECT_CONTENT, -1, tymed};
}

HRESULT hglobal_medium(const void *data, size_t size, STGMEDIUM *medium) {
	HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, size);
	if (!h) {
		return E_OUTOFMEMORY;
	}
	std::memcpy(GlobalLock(h), data, size);
	GlobalUnlock(h);
	medium->tymed = TYMED_HGLOBAL;
	medium->hGlobal = h;
	medium->pUnkForRelease = nullptr;
	return S_OK;
}

// shade, as the main thread sees it: one request at a time, each
// waiting for its answer, which the pipe's reader thread hands over. Each
// request that waits is numbered, so an answer that comes after its
// request timed out is dropped rather than taken for the next one's.
class Session {
public:
	explicit Session(HelperPipe *pipe) : pipe_(pipe) {}

	// Sends `request` and, if `reply`, waits for the answer. False if
	// shade is gone, or didn't answer in time.
	bool call(files::FromHelper request, files::ToHelper *reply) {
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (broken_) {
				return false;
			}
			answer_.reset();
			awaited_ = reply ? ++next_request_ : 0;
			request.set_request(awaited_);
		}
		if (!pipe_->send(request)) {
			std::lock_guard<std::mutex> lock(mutex_);
			broken_ = true;
			return false;
		}
		if (!reply) {
			return true;
		}
		std::unique_lock<std::mutex> lock(mutex_);
		if (!changed_.wait_for(lock, std::chrono::milliseconds(kCallTimeoutMs),
				[&] { return answer_.has_value() || broken_; })) {
			SHADE_LOG_ERROR("files: shade didn't answer request %llu", (unsigned long long)awaited_);
		}
		awaited_ = 0;
		if (!answer_) {
			return false;
		}
		*reply = std::move(*answer_);
		answer_.reset();
		return true;
	}

	// From the reader thread.
	void answered(files::ToHelper msg) {
		std::lock_guard<std::mutex> lock(mutex_);
		if (msg.request() == 0 || msg.request() != awaited_) {
			SHADE_LOG_DEBUG("files: dropping the answer to request %llu", (unsigned long long)msg.request());
			return;
		}
		answer_ = std::move(msg);
		changed_.notify_all();
	}
	void gone() {
		std::lock_guard<std::mutex> lock(mutex_);
		broken_ = true;
		changed_.notify_all();
	}

	uint64_t next_handle() { return ++next_handle_; }

private:
	HelperPipe *pipe_;
	std::mutex mutex_;
	std::condition_variable changed_;
	std::optional<files::ToHelper> answer_;
	bool broken_ = false;
	uint64_t awaited_ = 0; // the request being waited for; 0: none
	uint64_t next_request_ = 0;
	uint64_t next_handle_ = 0; // the main thread's
};

// One read of a file through shade, from an offset on.
class RemoteRead {
public:
	RemoteRead(Session *session, uint64_t list_id, uint32_t index, uint64_t offset)
		: session_(session), handle_(session->next_handle()) {
		files::FromHelper msg;
		files::Open *o = msg.mutable_open();
		o->set_handle(handle_);
		o->set_list_id(list_id);
		o->set_index(index);
		o->set_offset(offset);
		session_->call(msg, nullptr);
	}
	~RemoteRead() {
		files::FromHelper msg;
		msg.mutable_close()->set_handle(handle_);
		session_->call(msg, nullptr);
	}
	RemoteRead(const RemoteRead &) = delete;
	RemoteRead &operator=(const RemoteRead &) = delete;

	// How many bytes came (> 0), 0 at the end of the file, -1 if it failed.
	int64_t read(uint8_t *buf, ULONG n) {
		files::FromHelper msg;
		msg.mutable_read()->set_handle(handle_);
		msg.mutable_read()->set_max(std::min(n, kMaxRead));
		files::ToHelper reply;
		if (!session_->call(msg, &reply) || !reply.has_read() || reply.read().failed()) {
			return -1;
		}
		const std::string &data = reply.read().data();
		if (data.empty()) {
			return reply.read().end() ? 0 : -1;
		}
		size_t k = std::min<size_t>(data.size(), n);
		std::memcpy(buf, data.data(), k);
		return static_cast<int64_t>(k);
	}

private:
	Session *session_;
	uint64_t handle_;
};

bool remote_listing(Session *session, uint64_t list_id, uint32_t index,
	std::vector<gdp::session::FileListing> *frames) {
	files::FromHelper msg;
	msg.mutable_listing()->set_list_id(list_id);
	msg.mutable_listing()->set_index(index);
	files::ToHelper reply;
	if (!session->call(msg, &reply) || !reply.has_listing() || !reply.listing().ok()) {
		return false;
	}
	auto *got = reply.mutable_listing()->mutable_frames();
	frames->assign(std::make_move_iterator(got->begin()), std::make_move_iterator(got->end()));
	return true;
}

// One file's bytes, read from the viewer as Explorer asks: in order from
// where it last read, a new request from wherever it seeks to.
class FileStream : public IStream {
public:
	FileStream(Session *session, uint64_t list_id, const ClientFileTree::File &file)
		: session_(session), list_id_(list_id), index_(file.index), size_(file.size),
		  modified_unix_ms_(file.modified_unix_ms), name_(from_utf8(file.name)), path_(file.path) {}

	// IUnknown
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
		if (!out) {
			return E_POINTER;
		}
		if (riid == IID_IUnknown || riid == IID_ISequentialStream || riid == IID_IStream) {
			*out = static_cast<IStream *>(this);
			AddRef();
			return S_OK;
		}
		*out = nullptr;
		return E_NOINTERFACE;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
	ULONG STDMETHODCALLTYPE Release() override {
		LONG n = InterlockedDecrement(&refs_);
		if (n == 0) {
			delete this; // the read, if any, is closed with it
		}
		return static_cast<ULONG>(n);
	}

	// ISequentialStream
	HRESULT STDMETHODCALLTYPE Read(void *pv, ULONG cb, ULONG *pcb_read) override {
		if (!pv) {
			return STG_E_INVALIDPOINTER;
		}
		ULONG got = 0;
		// A short read means the end to many callers: fill it all, unless
		// the file ends or fails first.
		while (got < cb && !failed_ && !ended_) {
			if (!read_) {
				read_ = std::make_unique<RemoteRead>(session_, list_id_, index_, pos_);
			}
			int64_t n = read_->read(static_cast<uint8_t *>(pv) + got, cb - got);
			if (n > 0) {
				got += static_cast<ULONG>(n);
				pos_ += static_cast<uint64_t>(n);
			} else if (n == 0) {
				ended_ = true;
				read_.reset();
				if (pos_ < size_) {
					// Shorter than listed: it changed on the viewer's side.
					// What came is passed on, then an error.
					SHADE_LOG_ERROR("files: %s: the viewer sent %llu of its %llu bytes", path_.c_str(),
						(unsigned long long)pos_, (unsigned long long)size_);
					failed_ = true;
				}
			} else {
				SHADE_LOG_ERROR("files: %s: reading it from the viewer failed at byte %llu", path_.c_str(),
					(unsigned long long)pos_);
				failed_ = true;
				read_.reset();
			}
		}
		if (pcb_read) {
			*pcb_read = got;
		}
		return got == 0 && failed_ ? STG_E_READFAULT : S_OK;
	}
	HRESULT STDMETHODCALLTYPE Write(const void *, ULONG, ULONG *) override { return STG_E_ACCESSDENIED; }

	// IStream
	HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER *new_position) override {
		int64_t base = 0;
		switch (origin) {
		case STREAM_SEEK_SET: base = 0; break;
		case STREAM_SEEK_CUR: base = static_cast<int64_t>(pos_); break;
		case STREAM_SEEK_END: base = static_cast<int64_t>(size_); break;
		default: return STG_E_INVALIDFUNCTION;
		}
		int64_t to = base + move.QuadPart;
		if (to < 0) {
			return STG_E_INVALIDFUNCTION;
		}
		if (static_cast<uint64_t>(to) != pos_) {
			pos_ = static_cast<uint64_t>(to);
			read_.reset(); // cancelled; the next read asks from here
			ended_ = false;
			failed_ = false;
		}
		if (new_position) {
			new_position->QuadPart = pos_;
		}
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }
	HRESULT STDMETHODCALLTYPE CopyTo(IStream *to, ULARGE_INTEGER cb, ULARGE_INTEGER *read,
		ULARGE_INTEGER *written) override {
		if (!to) {
			return STG_E_INVALIDPOINTER;
		}
		std::vector<uint8_t> buf(256 * 1024);
		uint64_t left = cb.QuadPart, total_read = 0, total_written = 0;
		HRESULT hr = S_OK;
		while (left > 0) {
			ULONG want = static_cast<ULONG>(std::min<uint64_t>(left, buf.size()));
			ULONG got = 0;
			hr = Read(buf.data(), want, &got);
			if (FAILED(hr) || got == 0) {
				break;
			}
			total_read += got;
			ULONG put = 0;
			hr = to->Write(buf.data(), got, &put);
			total_written += put;
			if (FAILED(hr)) {
				break;
			}
			left -= got;
		}
		if (read) {
			read->QuadPart = total_read;
		}
		if (written) {
			written->QuadPart = total_written;
		}
		return FAILED(hr) ? hr : S_OK;
	}
	HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE Revert() override { return S_OK; }
	HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
		return STG_E_INVALIDFUNCTION;
	}
	HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
		return STG_E_INVALIDFUNCTION;
	}
	HRESULT STDMETHODCALLTYPE Stat(STATSTG *stat, DWORD flag) override {
		if (!stat) {
			return STG_E_INVALIDPOINTER;
		}
		std::memset(stat, 0, sizeof *stat);
		stat->type = STGTY_STREAM;
		stat->cbSize.QuadPart = size_;
		stat->grfMode = STGM_READ;
		if (modified_unix_ms_ > 0) {
			stat->mtime = unix_ms_to_filetime(modified_unix_ms_);
		}
		if (!(flag & STATFLAG_NONAME)) {
			size_t bytes = (name_.size() + 1) * sizeof(wchar_t);
			stat->pwcsName = static_cast<LPOLESTR>(CoTaskMemAlloc(bytes));
			if (!stat->pwcsName) {
				return STG_E_INSUFFICIENTMEMORY;
			}
			std::memcpy(stat->pwcsName, name_.c_str(), bytes);
		}
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE Clone(IStream **) override { return E_NOTIMPL; }

private:
	~FileStream() = default;

	LONG refs_ = 1;
	Session *session_;
	uint64_t list_id_;
	uint32_t index_;
	uint64_t size_;
	int64_t modified_unix_ms_;
	std::wstring name_;
	std::string path_; // for logs
	uint64_t pos_ = 0;
	std::unique_ptr<RemoteRead> read_;
	bool ended_ = false;
	bool failed_ = false;
};

// One of the viewer's lists, as the clipboard holds it.
class DataObject : public IDataObject, public IDataObjectAsyncCapability {
public:
	DataObject(Session *session, gdp::session::FileList list) : session_(session), list_(std::move(list)) {}

	// IUnknown
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
		if (!out) {
			return E_POINTER;
		}
		if (riid == IID_IUnknown || riid == IID_IDataObject) {
			*out = static_cast<IDataObject *>(this);
		} else if (riid == __uuidof(IDataObjectAsyncCapability)) {
			*out = static_cast<IDataObjectAsyncCapability *>(this);
		} else {
			*out = nullptr;
			return E_NOINTERFACE;
		}
		AddRef();
		return S_OK;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
	ULONG STDMETHODCALLTYPE Release() override {
		LONG n = InterlockedDecrement(&refs_);
		if (n == 0) {
			delete this;
		}
		return static_cast<ULONG>(n);
	}

	// IDataObject
	HRESULT STDMETHODCALLTYPE GetData(FORMATETC *in, STGMEDIUM *medium) override {
		if (!in || !medium) {
			return E_INVALIDARG;
		}
		std::memset(medium, 0, sizeof *medium);
		HRESULT hr = check(in);
		if (log_enabled(LogLevel::Debug)) {
			wchar_t name[128] = L"?";
			GetClipboardFormatNameW(in->cfFormat, name, 128);
			SHADE_LOG_DEBUG("files: GetData %ls (%u), index %ld, tymed %lu: %s", name, in->cfFormat, in->lindex,
				in->tymed, FAILED(hr) ? "not offered" : "offered");
		}
		if (FAILED(hr)) {
			return hr;
		}
		const Formats &f = formats();
		if (in->cfFormat == f.descriptor) {
			return descriptors(medium);
		}
		if (in->cfFormat == f.contents) {
			return contents(in->lindex, medium);
		}
		if (in->cfFormat == f.drop_effect) {
			DWORD effect = DROPEFFECT_COPY; // never a cut: nothing deletes an original across
			return hglobal_medium(&effect, sizeof effect, medium);
		}
		if (in->cfFormat == f.ours) {
			uint64_t id = list_.list_id();
			return hglobal_medium(&id, sizeof id, medium);
		}
		if (in->cfFormat == f.no_history) {
			DWORD zero = 0;
			return hglobal_medium(&zero, sizeof zero, medium);
		}
		for (const Stored &s : stored_) {
			if (s.format.cfFormat == in->cfFormat) {
				medium->tymed = TYMED_HGLOBAL;
				medium->hGlobal = OleDuplicateData(s.medium.hGlobal, in->cfFormat, 0);
				return medium->hGlobal ? S_OK : E_OUTOFMEMORY;
			}
		}
		return DV_E_FORMATETC;
	}
	HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override { return DATA_E_FORMATETC; }
	HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *in) override { return in ? check(in) : E_INVALIDARG; }
	HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC *, FORMATETC *out) override {
		if (out) {
			out->ptd = nullptr;
		}
		return DATA_S_SAMEFORMATETC;
	}
	// What Explorer tells the source (Performed DropEffect, Paste
	// Succeeded, its drag images' formats): kept, and given back.
	HRESULT STDMETHODCALLTYPE SetData(FORMATETC *format, STGMEDIUM *medium, BOOL release) override {
		if (!format || !medium) {
			return E_INVALIDARG;
		}
		if (medium->tymed != TYMED_HGLOBAL || !(format->tymed & TYMED_HGLOBAL)) {
			return E_NOTIMPL;
		}
		Stored s;
		s.format = *format;
		s.format.ptd = nullptr;
		s.format.tymed = TYMED_HGLOBAL;
		if (release) {
			s.medium = *medium;
		} else {
			s.medium = {};
			s.medium.tymed = TYMED_HGLOBAL;
			s.medium.hGlobal = OleDuplicateData(medium->hGlobal, format->cfFormat, 0);
			if (!s.medium.hGlobal) {
				return E_OUTOFMEMORY;
			}
		}
		for (auto it = stored_.begin(); it != stored_.end(); ++it) {
			if (it->format.cfFormat == format->cfFormat) {
				ReleaseStgMedium(&it->medium);
				stored_.erase(it);
				break;
			}
		}
		stored_.push_back(s);
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC **out) override {
		if (!out) {
			return E_INVALIDARG;
		}
		if (direction != DATADIR_GET) {
			*out = nullptr;
			return E_NOTIMPL;
		}
		const Formats &f = formats();
		std::vector<FORMATETC> all = {
			format_of(f.descriptor, TYMED_HGLOBAL),
			format_of(f.contents, TYMED_ISTREAM),
			format_of(f.drop_effect, TYMED_HGLOBAL),
			format_of(f.ours, TYMED_HGLOBAL),
			format_of(f.no_history, TYMED_HGLOBAL),
		};
		for (const Stored &s : stored_) {
			all.push_back(s.format);
		}
		return SHCreateStdEnumFmtEtc(static_cast<UINT>(all.size()), all.data(), out);
	}
	HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override {
		return OLE_E_ADVISENOTSUPPORTED;
	}
	HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
	HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override { return OLE_E_ADVISENOTSUPPORTED; }

	// IDataObjectAsyncCapability: Explorer copies on a thread of its own.
	HRESULT STDMETHODCALLTYPE SetAsyncMode(BOOL async) override {
		SHADE_LOG_DEBUG("files: SetAsyncMode(%d)", async);
		async_ = async;
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE GetAsyncMode(BOOL *async) override {
		if (!async) {
			return E_INVALIDARG;
		}
		*async = async_;
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE StartOperation(IBindCtx *) override {
		SHADE_LOG_DEBUG("files: the paste starts");
		in_operation_ = TRUE;
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE InOperation(BOOL *in) override {
		if (!in) {
			return E_INVALIDARG;
		}
		*in = in_operation_;
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE EndOperation(HRESULT result, IBindCtx *, DWORD effects) override {
		SHADE_LOG_DEBUG("files: the paste ended: %s, effects %lu", hresult_text(result).c_str(), effects);
		in_operation_ = FALSE;
		return S_OK;
	}

private:
	struct Stored {
		FORMATETC format;
		STGMEDIUM medium;
	};

	~DataObject() {
		for (Stored &s : stored_) {
			ReleaseStgMedium(&s.medium);
		}
	}

	HRESULT check(const FORMATETC *in) const {
		if (in->dwAspect != DVASPECT_CONTENT) {
			return DV_E_DVASPECT;
		}
		const Formats &f = formats();
		if (in->cfFormat == f.contents) {
			return in->tymed & TYMED_ISTREAM ? S_OK : DV_E_TYMED;
		}
		if (in->cfFormat == f.descriptor || in->cfFormat == f.drop_effect || in->cfFormat == f.ours ||
			in->cfFormat == f.no_history) {
			return in->tymed & TYMED_HGLOBAL ? S_OK : DV_E_TYMED;
		}
		for (const Stored &s : stored_) {
			if (s.format.cfFormat == in->cfFormat) {
				return in->tymed & TYMED_HGLOBAL ? S_OK : DV_E_TYMED;
			}
		}
		return DV_E_FORMATETC;
	}

	// The whole tree, its unlisted folders asked for first: once, when the
	// paste first wants it. This thread waits on the viewer meanwhile.
	bool ensure_files() {
		if (files_) {
			return true;
		}
		// A viewer sends lists only with file-clipboard, where folders'
		// contents can be had.
		ClientFileTree tree(list_, true);
		std::string why;
		ClientFileTree::ListFolder list_folder = [&](uint32_t index, uint32_t,
													 std::vector<gdp::session::FileListing> *frames) {
			return remote_listing(session_, tree.list_id(), index, frames);
		};
		if (!tree.fill(list_folder, std::chrono::steady_clock::now() + kFillTimeout, &why)) {
			SHADE_LOG_ERROR("files: can't paste the viewer's copied files: %s", why.c_str());
			return false;
		}
		std::vector<std::string> dropped;
		std::vector<ClientFileTree::File> files = tree.files(&dropped);
		constexpr size_t kLogged = 20;
		for (size_t i = 0; i < dropped.size() && i < kLogged; i++) {
			SHADE_LOG_INFO("files: left out of the paste: %s", dropped[i].c_str());
		}
		if (dropped.size() > kLogged) {
			SHADE_LOG_INFO("files: and %zu more left out", dropped.size() - kLogged);
		}
		if (files.empty()) {
			SHADE_LOG_ERROR("files: nothing the viewer copied can be pasted here");
			return false;
		}
		SHADE_LOG_INFO("files: pasting %zu of the viewer's file(s) and folder(s)", files.size());
		files_ = std::move(files);
		return true;
	}

	HRESULT descriptors(STGMEDIUM *medium) {
		if (!ensure_files()) {
			return E_FAIL;
		}
		size_t n = files_->size();
		size_t bytes = offsetof(FILEGROUPDESCRIPTORW, fgd) + n * sizeof(FILEDESCRIPTORW);
		HGLOBAL h = GlobalAlloc(GHND, bytes);
		if (!h) {
			return E_OUTOFMEMORY;
		}
		auto *group = static_cast<FILEGROUPDESCRIPTORW *>(GlobalLock(h));
		group->cItems = static_cast<UINT>(n);
		FILEDESCRIPTORW *d = group->fgd;
		for (size_t i = 0; i < n; i++) {
			const ClientFileTree::File &file = (*files_)[i];
			d[i].dwFlags = static_cast<DWORD>(FD_ATTRIBUTES | FD_PROGRESSUI | FD_UNICODE);
			d[i].dwFileAttributes = file.directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
			if (!file.directory) {
				d[i].dwFlags |= FD_FILESIZE;
				d[i].nFileSizeHigh = static_cast<DWORD>(file.size >> 32);
				d[i].nFileSizeLow = static_cast<DWORD>(file.size);
			}
			if (file.modified_unix_ms > 0) {
				d[i].dwFlags |= FD_WRITESTIME;
				d[i].ftLastWriteTime = unix_ms_to_filetime(file.modified_unix_ms);
			}
			// ClientFileTree kept the path within MAX_PATH with its NUL.
			MultiByteToWideChar(CP_UTF8, 0, file.path.c_str(), -1, d[i].cFileName, MAX_PATH);
		}
		GlobalUnlock(h);
		medium->tymed = TYMED_HGLOBAL;
		medium->hGlobal = h;
		medium->pUnkForRelease = nullptr;
		return S_OK;
	}

	HRESULT contents(LONG index, STGMEDIUM *medium) {
		if (!ensure_files()) {
			return E_FAIL;
		}
		if (index < 0 || static_cast<size_t>(index) >= files_->size() || (*files_)[index].directory) {
			return DV_E_LINDEX;
		}
		medium->tymed = TYMED_ISTREAM;
		medium->pstm = new FileStream(session_, list_.list_id(), (*files_)[index]);
		medium->pUnkForRelease = nullptr;
		return S_OK;
	}

	LONG refs_ = 1;
	Session *session_;
	gdp::session::FileList list_;
	std::optional<std::vector<ClientFileTree::File>> files_;
	std::vector<Stored> stored_;
	BOOL async_ = TRUE;
	BOOL in_operation_ = FALSE;
};

// The main thread's: its window, what it last put on the clipboard, and
// what it last told shade the clipboard holds.
struct Helper {
	Session *session = nullptr;
	HelperPipe *pipe = nullptr;
	HWND hwnd = nullptr;
	std::mutex mutex;
	// The reader thread -> the main thread, under `mutex`.
	std::optional<gdp::session::FileList> next;
	std::optional<std::string> pending_text; // SetText's
	IDataObject *current = nullptr;
	// Reads of a clipboard that couldn't be opened, being tried again.
	int read_retries = 0;
	// The last ClipboardChanged sent; none before the first, and after the
	// helper's own offer (so the user copying the same again is told).
	std::optional<files::ClipboardChanged> last;

	// What the clipboard holds, to shade (ClipboardChanged) unless
	// it was the last thing sent.
	void read_clipboard() {
		files::FromHelper msg;
		files::ClipboardChanged *c = msg.mutable_clipboard_changed();
		if (IsClipboardFormatAvailable(formats().ours)) {
			SHADE_LOG_DEBUG("clipboard: holds the viewer's own files");
			read_retries = 0;
			last.reset();
			c->set_ours(true);
			pipe->send(msg);
			return;
		}
		if (!OpenClipboard(hwnd)) {
			DWORD error = GetLastError();
			if (read_retries < kReadRetries) {
				read_retries++;
				SetTimer(hwnd, kReadTimer, kReadDelayMs, nullptr);
			} else {
				read_retries = 0;
				SHADE_LOG_INFO("clipboard: cannot open it to read a copy: %s", win_error_text(error).c_str());
			}
			return;
		}
		read_retries = 0;
		if (HDROP drop = static_cast<HDROP>(GetClipboardData(CF_HDROP))) {
			UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
			for (UINT i = 0; i < count; i++) {
				UINT len = DragQueryFileW(drop, i, nullptr, 0);
				std::wstring path(len + 1, L'\0');
				path.resize(DragQueryFileW(drop, i, path.data(), len + 1));
				if (!path.empty()) {
					c->add_paths(to_utf8(path));
				}
			}
		}
		if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
			if (const auto *p = static_cast<const wchar_t *>(GlobalLock(data))) {
				size_t len = wcsnlen(p, GlobalSize(data) / sizeof(wchar_t));
				// Each UTF-16 unit is at least one byte of UTF-8: more is
				// never sent.
				if (len <= gdp::kMaxClipboardBytes) {
					std::string text = to_lf(to_utf8(std::wstring(p, len)));
					if (text.size() <= gdp::kMaxClipboardBytes) {
						c->set_text(std::move(text));
					}
				}
				if (c->text().empty() && len > 0) {
					SHADE_LOG_DEBUG("clipboard: too much text to send");
				}
				GlobalUnlock(data);
			}
		}
		if (c->paths_size() == 0 && c->text().empty()) {
			SHADE_LOG_DEBUG("clipboard: a copy with no text or files (%s)", format_names().c_str());
		}
		CloseClipboard();
		// One copy can tell the listener more than once.
		if (last && last->text() == c->text() &&
			std::equal(last->paths().begin(), last->paths().end(), c->paths().begin(), c->paths().end())) {
			return;
		}
		SHADE_LOG_DEBUG("clipboard: %d file(s), %zu byte(s) of text", c->paths_size(), c->text().size());
		last = *c;
		pipe->send(msg);
	}

	// The viewer's text (SetText) on the clipboard, as CF_UNICODETEXT.
	void put_text() {
		std::optional<std::string> wire;
		{
			std::lock_guard<std::mutex> lock(mutex);
			wire.swap(pending_text);
		}
		if (!wire) {
			return;
		}
		std::wstring wide = from_utf8(to_crlf(*wire));
		size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
		HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
		if (!mem) {
			return;
		}
		std::memcpy(GlobalLock(mem), wide.c_str(), bytes);
		GlobalUnlock(mem);
		bool open = false;
		for (int i = 0; i < kClipboardTries && !open; i++) {
			if (i > 0) {
				Sleep(20);
			}
			open = OpenClipboard(hwnd) != FALSE;
		}
		if (!open) {
			SHADE_LOG_INFO("clipboard: cannot open it to paste the viewer's text: %s",
				win_error_text(GetLastError()).c_str());
			GlobalFree(mem);
			return;
		}
		EmptyClipboard(); // our offer, if it was there, goes with it
		if (!SetClipboardData(CF_UNICODETEXT, mem)) {
			SHADE_LOG_INFO("clipboard: cannot set it: %s", win_error_text(GetLastError()).c_str());
			GlobalFree(mem);
		}
		CloseClipboard();
	}

	void put_offer() {
		std::optional<gdp::session::FileList> list;
		{
			std::lock_guard<std::mutex> lock(mutex);
			list.swap(next);
		}
		if (!list) {
			return; // a later message took it already
		}
		uint64_t list_id = list->list_id();
		auto *object = new DataObject(session, std::move(*list));
		HRESULT hr = E_FAIL;
		for (int i = 0; i < kClipboardTries; i++) {
			hr = OleSetClipboard(object);
			if (hr != CLIPBRD_E_CANT_OPEN) {
				break;
			}
			Sleep(20);
		}
		if (FAILED(hr)) {
			SHADE_LOG_ERROR("files: OleSetClipboard failed: %s", hresult_text(hr).c_str());
			object->Release();
			return;
		}
		if (current) {
			current->Release(); // OLE let go of it when the new one went on
		}
		current = object;
		SHADE_LOG_INFO("files: the viewer's list %llu is on the clipboard", (unsigned long long)list_id);
	}

	void take_offer_back() {
		if (!current) {
			return;
		}
		if (OleIsCurrentClipboard(current) == S_OK) {
			for (int i = 0; i < kClipboardTries; i++) {
				if (OleSetClipboard(nullptr) != CLIPBRD_E_CANT_OPEN) {
					break;
				}
				Sleep(20);
			}
		}
		current->Release();
		current = nullptr;
	}

	static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
		auto *self = reinterpret_cast<Helper *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
		switch (msg) {
		case kOfferMessage:
			if (self) {
				self->put_offer();
			}
			return 0;
		case kWithdrawMessage:
			if (self) {
				self->take_offer_back();
			}
			return 0;
		case kSetTextMessage:
			if (self) {
				self->put_text();
			}
			return 0;
		case WM_CLIPBOARDUPDATE:
			if (self) {
				SHADE_LOG_DEBUG("clipboard: changed (sequence %lu)", GetClipboardSequenceNumber());
				self->read_retries = 0;
				SetTimer(hwnd, kReadTimer, kReadDelayMs, nullptr); // a later change restarts it
			}
			return 0;
		case WM_TIMER:
			if (wparam == kReadTimer) {
				KillTimer(hwnd, kReadTimer);
				if (self) {
					self->read_clipboard();
				}
			}
			return 0;
		case kQuitMessage:
			if (self) {
				self->take_offer_back();
			}
			RemoveClipboardFormatListener(hwnd);
			DestroyWindow(hwnd);
			PostQuitMessage(0);
			return 0;
		default: return DefWindowProcW(hwnd, msg, wparam, lparam);
		}
	}
};

} // namespace

int run_files_helper(HANDLE in, HANDLE out) {
	HelperPipe pipe(in, out);
	Session session(&pipe);
	Helper helper;
	helper.session = &session;

	HRESULT hr = OleInitialize(nullptr);
	if (FAILED(hr)) {
		SHADE_LOG_ERROR("files helper: OleInitialize failed: %s", hresult_text(hr).c_str());
		return 1;
	}
	HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSW wc = {};
	wc.lpfnWndProc = Helper::window_proc;
	wc.hInstance = instance;
	wc.lpszClassName = L"shade-files-helper";
	RegisterClassW(&wc);
	HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
	if (!hwnd) {
		SHADE_LOG_ERROR("files helper: no window for the clipboard: %s", win_error_text(GetLastError()).c_str());
		OleUninitialize();
		return 1;
	}
	SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&helper));
	helper.pipe = &pipe;
	helper.hwnd = hwnd;
	if (!AddClipboardFormatListener(hwnd)) {
		SHADE_LOG_ERROR("files helper: cannot watch the clipboard: %s", win_error_text(GetLastError()).c_str());
	}
	// What it holds already: a copy made before the viewer came, or while
	// a helper before this one was gone.
	helper.read_clipboard();

	// The pipe's reader: offers to the window, answers to the waiting
	// request. shade closing the pipe ends the helper.
	std::thread reader([&] {
		files::ToHelper msg;
		while (pipe.receive(&msg)) {
			switch (msg.msg_case()) {
			case files::ToHelper::kOffer: {
				{
					std::lock_guard<std::mutex> lock(helper.mutex);
					helper.next = std::move(*msg.mutable_offer()->mutable_list());
				}
				PostMessageW(hwnd, kOfferMessage, 0, 0);
				break;
			}
			case files::ToHelper::kWithdraw: {
				{
					std::lock_guard<std::mutex> lock(helper.mutex);
					helper.next.reset();
				}
				PostMessageW(hwnd, kWithdrawMessage, 0, 0);
				break;
			}
			case files::ToHelper::kRead:
			case files::ToHelper::kListing: session.answered(std::move(msg)); break;
			case files::ToHelper::kSetText: {
				{
					std::lock_guard<std::mutex> lock(helper.mutex);
					helper.pending_text = msg.set_text().text();
				}
				PostMessageW(hwnd, kSetTextMessage, 0, 0);
				break;
			}
			default: break;
			}
			msg.Clear();
		}
		session.gone();
		PostMessageW(hwnd, kQuitMessage, 0, 0);
	});

	SHADE_LOG_DEBUG("files helper: running");
	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	helper.take_offer_back();
	OleUninitialize();
	// Only the reader ends the loop, once the pipe has closed.
	reader.join();
	SHADE_LOG_DEBUG("files helper: done");
	return 0;
}

} // namespace shade
