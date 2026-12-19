// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/drives/rdpdr_client.hpp"

#include "common/log.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <random>

namespace shade {

namespace {

// [MS-RDPEFS] 2.2.1.1: every PDU starts with a component and a packet id.
constexpr uint16_t kCore = 0x4472;
constexpr uint16_t kServerAnnounce = 0x496E;
constexpr uint16_t kClientIdConfirm = 0x4343;
constexpr uint16_t kClientName = 0x434E;
constexpr uint16_t kDeviceListAnnounce = 0x4441;
constexpr uint16_t kDeviceReply = 0x6472;
constexpr uint16_t kIoRequest = 0x4952;
constexpr uint16_t kIoCompletion = 0x4943;
constexpr uint16_t kServerCapability = 0x5350;
constexpr uint16_t kClientCapability = 0x4350;
constexpr uint16_t kDeviceListRemove = 0x444D;
constexpr uint16_t kUserLoggedOn = 0x554C;

// The highest minor version this speaks (RDP 10).
constexpr uint16_t kVersionMinor = 0x000D;
constexpr uint32_t kDeviceTypeFilesystem = 0x00000008;

enum Major : uint32_t {
	kCreate = 0x00,
	kClose = 0x02,
	kRead = 0x03,
	kWrite = 0x04,
	kQueryInformation = 0x05,
	kSetInformation = 0x06,
	kQueryVolumeInformation = 0x0A,
	kSetVolumeInformation = 0x0B,
	kDirectoryControl = 0x0C,
	kDeviceControl = 0x0E,
	kLockControl = 0x11,
};
constexpr uint32_t kQueryDirectory = 0x01;

constexpr uint32_t kSuccess = 0x00000000;
constexpr uint32_t kNoMoreFiles = 0x80000006;
constexpr uint32_t kInvalidHandle = 0xC0000008;
constexpr uint32_t kInvalidParameter = 0xC000000D;
constexpr uint32_t kNoSuchFile = 0xC000000F;
constexpr uint32_t kInvalidDeviceRequest = 0xC0000010;
constexpr uint32_t kObjectNameInvalid = 0xC0000033;
constexpr uint32_t kObjectNameNotFound = 0xC0000034;
constexpr uint32_t kObjectNameCollision = 0xC0000035;
constexpr uint32_t kObjectPathNotFound = 0xC000003A;
constexpr uint32_t kDeviceNotConnected = 0xC000009D;
constexpr uint32_t kMediaWriteProtected = 0xC00000A2;
constexpr uint32_t kFileIsADirectory = 0xC00000BA;
constexpr uint32_t kNotSupported = 0xC00000BB;
constexpr uint32_t kUnexpectedNetworkError = 0xC00000C4;
constexpr uint32_t kNotADirectory = 0xC0000103;
constexpr uint32_t kTooManyOpenedFiles = 0xC000011F;

// What an open asks that a read-only drive can't give.
constexpr uint32_t kWriteAccess = 0x00000002 /* FILE_WRITE_DATA */ | 0x00000004 /* FILE_APPEND_DATA */ |
	0x00000010 /* FILE_WRITE_EA */ | 0x00000040 /* FILE_DELETE_CHILD */ | 0x00000100 /* FILE_WRITE_ATTRIBUTES */ |
	0x00010000 /* DELETE */ | 0x00040000 /* WRITE_DAC */ | 0x00080000 /* WRITE_OWNER */ |
	0x10000000 /* GENERIC_ALL */ | 0x40000000 /* GENERIC_WRITE */;
enum Disposition : uint32_t { kSupersede, kOpen, kCreateNew, kOpenIf, kOverwrite, kOverwriteIf };
constexpr uint32_t kDirectoryFile = 0x00000001;
constexpr uint32_t kNonDirectoryFile = 0x00000040;
constexpr uint32_t kDeleteOnClose = 0x00001000;
constexpr uint8_t kFileOpened = 1;

constexpr uint32_t kAttributeReadOnly = 0x01;
constexpr uint32_t kAttributeDirectory = 0x10;

// More open files than this is a runaway program, not a person.
constexpr size_t kMaxOpenFiles = 1024;
// The most one read answers with.
constexpr uint32_t kMaxRead = 8u << 20;

struct Out {
	std::vector<uint8_t> b;
	void u8(uint8_t v) { b.push_back(v); }
	void u16(uint16_t v) { bytes(&v, 2); }
	void u32(uint32_t v) { bytes(&v, 4); }
	void u64(uint64_t v) { bytes(&v, 8); }
	void bytes(const void *p, size_t n) {
		const auto *c = static_cast<const uint8_t *>(p);
		b.insert(b.end(), c, c + n);
	}
	void zero(size_t n) { b.insert(b.end(), n, 0); }
	void wide(const std::wstring &s) { bytes(s.data(), s.size() * 2); }
	void set_u32(size_t at, uint32_t v) { std::memcpy(&b[at], &v, 4); }
};

struct In {
	const uint8_t *p;
	size_t n;
	size_t pos = 0;
	bool ok = true;
	bool has(size_t k) {
		if (n - pos < k) {
			ok = false;
		}
		return ok;
	}
	template <class T>
	T get() {
		T v{};
		if (has(sizeof v)) {
			std::memcpy(&v, p + pos, sizeof v);
			pos += sizeof v;
		}
		return v;
	}
	uint8_t u8() { return get<uint8_t>(); }
	uint16_t u16() { return get<uint16_t>(); }
	uint32_t u32() { return get<uint32_t>(); }
	uint64_t u64() { return get<uint64_t>(); }
	void skip(size_t k) {
		if (has(k)) {
			pos += k;
		}
	}
	// `bytes` bytes of UTF-16, up to its NUL.
	std::wstring wide(size_t bytes) {
		std::wstring s;
		if (!has(bytes)) {
			return s;
		}
		s.resize(bytes / 2);
		std::memcpy(s.data(), p + pos, s.size() * 2);
		pos += bytes;
		s.resize(wcsnlen(s.c_str(), s.size()));
		return s;
	}
};

std::wstring to_wide(const std::string &s) {
	if (s.empty()) {
		return {};
	}
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
	std::wstring w(n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
	return w;
}

std::string to_utf8(const std::wstring &w) {
	if (w.empty()) {
		return {};
	}
	int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
	std::string s(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
	return s;
}

uint64_t filetime(int64_t unix_ms) {
	return unix_ms > 0 ? static_cast<uint64_t>(unix_ms) * 10000 + 116444736000000000ull : 0;
}

uint32_t attributes(const ShareEntry &e) {
	return e.directory ? kAttributeDirectory : kAttributeReadOnly;
}

bool same_name(const std::wstring &a, const std::wstring &b) {
	return CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
}

// A name against a directory query's pattern: * and ?, and the DOS forms
// rdpdr.sys passes on (< > " for * ? .), without regard to case.
bool matches(const std::wstring &pattern, const std::wstring &name) {
	if (pattern == L"*" || pattern == L"*.*" || pattern == L"<.<" || pattern.empty()) {
		return true;
	}
	size_t p = 0, s = 0, star = std::wstring::npos, mark = 0;
	auto fold = [](wchar_t c) { return (wchar_t)std::towupper(c); };
	while (s < name.size()) {
		wchar_t pc = p < pattern.size() ? pattern[p] : 0;
		if (pc == L'<') {
			pc = L'*';
		} else if (pc == L'>') {
			pc = L'?';
		} else if (pc == L'"') {
			pc = L'.';
		}
		if (pc == L'*') {
			star = p++;
			mark = s;
		} else if (pc && (pc == L'?' || fold(pc) == fold(name[s]))) {
			++p;
			++s;
		} else if (star != std::wstring::npos) {
			p = star + 1;
			s = ++mark;
		} else {
			return false;
		}
	}
	while (p < pattern.size() && (pattern[p] == L'*' || pattern[p] == L'<')) {
		++p;
	}
	return p == pattern.size();
}

// An RDPDR path ("\folder\file", "" the drive itself) as its parts; false
// if it has an empty part (other than a trailing one), "." or "..".
bool split_path(const std::wstring &path, std::vector<std::wstring> *parts) {
	parts->clear();
	size_t i = !path.empty() && path[0] == L'\\' ? 1 : 0; // the leading one rdpdr.sys sends
	while (i < path.size()) {
		size_t j = path.find(L'\\', i);
		if (j == std::wstring::npos) {
			j = path.size();
		}
		std::wstring part = path.substr(i, j - i);
		if (part.empty()) {
			if (j + 1 >= path.size()) {
				break; // a trailing backslash
			}
			return false;
		}
		if (part == L"." || part == L"..") {
			return false;
		}
		parts->push_back(std::move(part));
		i = j + 1;
	}
	return true;
}

std::string join(const std::string &parent, const std::string &name) {
	return parent.empty() ? name : parent + "/" + name;
}

} // namespace

struct RdpdrClient::OpenFile {
	uint32_t device_id = 0;
	uint64_t share_id = 0;
	std::string path; // '/'-separated, as the viewer named it
	ShareEntry entry;
	std::wstring label; // the share's name, the volume's label

	std::mutex mutex;
	std::unique_ptr<ShareFs::Reader> reader;
	// A directory query under way: what matched, and the next to answer.
	std::vector<ShareEntry> matches;
	size_t next = 0;
};

RdpdrClient::RdpdrClient(ShareFs *fs, Send send, Run run, DriveShown shown)
	: fs_(fs), send_(std::move(send)), run_(std::move(run)), shown_(std::move(shown)) {}

RdpdrClient::~RdpdrClient() = default;

void RdpdrClient::received(const uint8_t *data, size_t len) {
	In in{data, len};
	uint16_t component = in.u16();
	uint16_t packet = in.u16();
	if (!in.ok || component != kCore) {
		SHADE_LOG_INFO("drives: RDPDR packet %04x:%04x (%zu bytes) ignored", component, packet, len);
		return; // printers' (PRN) and anything else: no such devices here
	}
	if (packet == kIoRequest) {
		// Run elsewhere: it may wait on the viewer. Kept alive by the work.
		std::vector<uint8_t> pdu(data, data + len);
		auto self = shared_from_this();
		run_([self, pdu = std::move(pdu)]() mutable { self->handle_irp(std::move(pdu)); });
		return;
	}
	handle_core(packet, data + 4, len - 4);
}

void RdpdrClient::handle_core(uint16_t packet, const uint8_t *body, size_t len) {
	std::lock_guard<std::mutex> lock(mutex_);
	In in{body, len};
	switch (packet) {
	case kServerAnnounce:
		// The first, or the server starting over (Windows does after the
		// user signs in): devices and open files are forgotten.
		SHADE_LOG_INFO("drives: the RDPDR server announced itself");
		pending_announce_ = std::vector<uint8_t>(body, body + len);
		have_caps_ = have_client_id_ = logged_on_ = false;
		files_.clear();
		for (auto &[id, d] : devices_) {
			if (d.announced && shown_) {
				shown_(false, d.dos_name, d.name);
			}
			d.announced = false;
		}
		if (!client_name_.empty()) {
			reply_announce();
		}
		break;
	case kServerCapability:
		SHADE_LOG_INFO("drives: the RDPDR server asked for capabilities");
		send_capabilities();
		have_caps_ = true;
		announce_pending();
		break;
	case kClientIdConfirm: {
		in.u16();
		uint16_t minor = in.u16();
		uint32_t id = in.u32();
		if (in.ok) {
			version_minor_ = minor;
			client_id_ = id;
		}
		have_client_id_ = true;
		SHADE_LOG_INFO("drives: the RDPDR server confirmed client id %u", client_id_);
		break;
	}
	case kUserLoggedOn:
		SHADE_LOG_INFO("drives: the user is signed in; drives may be announced");
		logged_on_ = true;
		announce_pending();
		break;
	case kDeviceReply: {
		uint32_t device = in.u32();
		uint32_t result = in.u32();
		if (in.ok && result != kSuccess) {
			SHADE_LOG_ERROR("drives: Windows refused drive %u: status 0x%08x", device, result);
		} else if (in.ok) {
			SHADE_LOG_INFO("drives: Windows took drive %u", device);
			auto it = devices_.find(device);
			if (it != devices_.end() && shown_) {
				shown_(true, it->second.dos_name, it->second.name + " on " + client_name_);
			}
		}
		break;
	}
	default: SHADE_LOG_INFO("drives: RDPDR packet 0x%04x ignored", packet); break;
	}
}

void RdpdrClient::reply_announce() {
	In in{pending_announce_->data(), pending_announce_->size()};
	pending_announce_.reset();
	in.u16();
	uint16_t minor = in.u16();
	uint32_t id = in.u32();
	if (!in.ok) {
		SHADE_LOG_ERROR("drives: a short server announce");
		return;
	}
	version_minor_ = std::min(minor, kVersionMinor);
	// [MS-RDPEFS] 3.2.5.1.3: an older server wants an id of the client's.
	if (minor >= 0x000C) {
		client_id_ = id;
	} else {
		std::random_device rd;
		do {
			client_id_ = rd();
		} while (client_id_ == 0 || client_id_ == id);
	}
	Out reply;
	reply.u16(kCore);
	reply.u16(kClientIdConfirm);
	reply.u16(1);
	reply.u16(version_minor_);
	reply.u32(client_id_);
	send_(std::move(reply.b));

	std::wstring name = to_wide(client_name_);
	Out name_pdu;
	name_pdu.u16(kCore);
	name_pdu.u16(kClientName);
	name_pdu.u32(1); // Unicode
	name_pdu.u32(0); // code page
	name_pdu.u32(static_cast<uint32_t>((name.size() + 1) * 2));
	name_pdu.wide(name);
	name_pdu.u16(0);
	send_(std::move(name_pdu.b));
	SHADE_LOG_INFO("drives: answered the RDPDR server (version 1.%u) as %s", version_minor_, client_name_.c_str());
}

void RdpdrClient::send_capabilities() {
	Out caps;
	caps.u16(kCore);
	caps.u16(kClientCapability);
	caps.u16(2); // general and drive
	caps.u16(0);
	// CAP_GENERAL_TYPE, version 2.
	caps.u16(0x0001);
	caps.u16(44);
	caps.u32(2);
	caps.u32(0); // osType
	caps.u32(0); // osVersion
	caps.u16(1);
	caps.u16(version_minor_);
	caps.u32(0x0000FFFF); // ioCode1: every request
	caps.u32(0);          // ioCode2
	caps.u32(0x00000007); // extendedPDU: device removal, display name, user logged on
	caps.u32(0x00000001); // extraFlags1: ENABLE_ASYNCIO, answers in any order
	caps.u32(0);          // extraFlags2
	caps.u32(0);          // SpecialTypeDeviceCap
	// CAP_DRIVE_TYPE, version 2.
	caps.u16(0x0004);
	caps.u16(8);
	caps.u32(2);
	send_(std::move(caps.b));
}

void RdpdrClient::set_client_name(const std::string &name) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (!client_name_.empty()) {
		return;
	}
	// Shown by Explorer ("Home on <name>"): printable, and not long.
	std::wstring w = to_wide(name);
	w.erase(std::remove_if(w.begin(), w.end(), [](wchar_t c) { return c < 0x20 || c == 0x7F; }), w.end());
	if (w.size() > 31) {
		w.resize(31);
	}
	client_name_ = w.empty() ? "ghost" : to_utf8(w);
	if (pending_announce_) {
		reply_announce();
	}
}

void RdpdrClient::add_share(uint64_t share_id, const std::string &name) {
	std::lock_guard<std::mutex> lock(mutex_);
	Device d;
	d.share_id = share_id;
	d.name = name;
	// \\tsclient\<dos name>: seven characters of the name, as ASCII.
	std::string dos;
	for (unsigned char c : name) {
		if (dos.size() == 7) {
			break;
		}
		dos += (std::isalnum(c) || c == '-' || c == '_') && c < 0x80 ? static_cast<char>(c) : '_';
	}
	if (dos.empty()) {
		dos = "SHARE";
	}
	// Unique among the drives, whatever case.
	auto taken = [this](const std::string &n) {
		for (const auto &[id, other] : devices_) {
			if (_stricmp(other.dos_name, n.c_str()) == 0) {
				return true;
			}
		}
		return false;
	};
	for (int i = 2; taken(dos) && i < 100; ++i) {
		std::string suffix = std::to_string(i);
		dos = dos.substr(0, 7 - suffix.size()) + suffix;
	}
	std::memcpy(d.dos_name, dos.c_str(), dos.size() + 1);
	uint32_t id = next_device_++;
	devices_[id] = d;
	SHADE_LOG_INFO("drives: the viewer shares \"%s\", as \\\\tsclient\\%s", name.c_str(), d.dos_name);
	announce_pending();
}

void RdpdrClient::remove_share(uint64_t share_id) {
	std::lock_guard<std::mutex> lock(mutex_);
	for (auto it = devices_.begin(); it != devices_.end(); ++it) {
		if (it->second.share_id != share_id) {
			continue;
		}
		if (it->second.announced) {
			if (shown_) {
				shown_(false, it->second.dos_name, it->second.name);
			}
			Out remove;
			remove.u16(kCore);
			remove.u16(kDeviceListRemove);
			remove.u32(1);
			remove.u32(it->first);
			send_(std::move(remove.b));
		}
		SHADE_LOG_INFO("drives: \"%s\" is no longer shared", it->second.name.c_str());
		devices_.erase(it);
		return;
	}
}

void RdpdrClient::announce_pending() {
	if (!have_caps_ || !logged_on_) {
		SHADE_LOG_INFO("drives: holding the drives back (capabilities %d, signed in %d)", have_caps_, logged_on_);
		return;
	}
	Out pdu;
	pdu.u16(kCore);
	pdu.u16(kDeviceListAnnounce);
	pdu.u32(0);
	uint32_t count = 0;
	for (auto &[id, d] : devices_) {
		if (d.announced) {
			continue;
		}
		size_t len = std::strlen(d.dos_name) + 1;
		pdu.u32(kDeviceTypeFilesystem);
		pdu.u32(id);
		pdu.bytes(d.dos_name, 8);
		// DeviceData: the drive's name, as FreeRDP and mstsc send it.
		pdu.u32(static_cast<uint32_t>(len));
		pdu.bytes(d.dos_name, len);
		d.announced = true;
		++count;
	}
	if (count) {
		pdu.set_u32(4, count);
		SHADE_LOG_INFO("drives: announced %u drive(s) to Windows", count);
		send_(std::move(pdu.b));
	}
}

bool RdpdrClient::share_of(uint32_t device_id, uint64_t *share_id, std::string *label) {
	std::lock_guard<std::mutex> lock(mutex_);
	auto it = devices_.find(device_id);
	if (it == devices_.end()) {
		return false;
	}
	*share_id = it->second.share_id;
	*label = it->second.name;
	return true;
}

std::shared_ptr<RdpdrClient::OpenFile> RdpdrClient::file(uint32_t id) {
	std::lock_guard<std::mutex> lock(mutex_);
	auto it = files_.find(id);
	return it == files_.end() ? nullptr : it->second;
}

std::string RdpdrClient::describe() {
	std::lock_guard<std::mutex> lock(mutex_);
	std::string text = "drives: ";
	text += pending_announce_ ? "waiting for a viewer's name" : client_name_.empty() ? "no channel yet" : "as " + client_name_;
	text += logged_on_ ? ", taking drives" : ", not taking drives yet";
	text += ", " + std::to_string(files_.size()) + " open file(s)\n";
	for (const auto &[id, d] : devices_) {
		text += "  \\\\tsclient\\" + std::string(d.dos_name) + ": \"" + d.name + "\"" +
			(d.announced ? "" : " (not announced)") + "\n";
	}
	return text;
}

namespace {

// Resolves `parts` in share `share_id` through its listings, matching each
// part as Windows would, without regard to case.
enum class Found { kYes, kNoName, kNoPath };
Found resolve(ShareFs *fs, uint64_t share_id, const std::vector<std::wstring> &parts, std::string *path,
	ShareEntry *entry) {
	path->clear();
	*entry = ShareEntry{};
	entry->directory = true; // the shared folder itself
	std::vector<ShareEntry> listing;
	for (size_t i = 0; i < parts.size(); ++i) {
		const bool last = i + 1 == parts.size();
		if (!entry->directory || !fs->list(share_id, *path, &listing)) {
			return last ? Found::kNoName : Found::kNoPath;
		}
		const std::string want = to_utf8(parts[i]);
		const ShareEntry *hit = nullptr;
		for (const ShareEntry &e : listing) {
			if (e.name == want) {
				hit = &e;
				break;
			}
		}
		if (!hit) {
			for (const ShareEntry &e : listing) {
				if (same_name(to_wide(e.name), parts[i])) {
					hit = &e;
					break;
				}
			}
		}
		if (!hit) {
			return last ? Found::kNoName : Found::kNoPath;
		}
		*path = join(*path, hit->name);
		*entry = *hit;
	}
	return Found::kYes;
}

// One directory entry of FsInformationClass `cls` ([MS-FSCC] 2.4), with
// Length first; false for a class not served.
bool put_dir_entry(Out &out, uint32_t cls, const ShareEntry &e) {
	std::wstring name = to_wide(e.name);
	uint32_t len = static_cast<uint32_t>(name.size() * 2);
	uint64_t t = filetime(e.modified_unix_ms);
	uint64_t size = e.directory ? 0 : e.size;
	auto times_sizes = [&] {
		out.u64(t); // CreationTime
		out.u64(t); // LastAccessTime
		out.u64(t); // LastWriteTime
		out.u64(t); // ChangeTime
		out.u64(size); // EndOfFile
		out.u64(size); // AllocationSize
		out.u32(attributes(e));
		out.u32(len); // FileNameLength
	};
	switch (cls) {
	case 1: // FileDirectoryInformation
		out.u32(64 + len);
		out.u32(0); // NextEntryOffset
		out.u32(0); // FileIndex
		times_sizes();
		break;
	case 2: // FileFullDirectoryInformation
		out.u32(68 + len);
		out.u32(0);
		out.u32(0);
		times_sizes();
		out.u32(0); // EaSize
		break;
	case 3: // FileBothDirectoryInformation
		out.u32(93 + len);
		out.u32(0);
		out.u32(0);
		times_sizes();
		out.u32(0); // EaSize
		out.u8(0);  // ShortNameLength
		out.zero(24); // ShortName
		break;
	case 12: // FileNamesInformation
		out.u32(12 + len);
		out.u32(0);
		out.u32(0);
		out.u32(len);
		break;
	default: return false;
	}
	out.wide(name);
	return true;
}

// FsInformationClass `cls` of a file ([MS-FSCC] 2.4), with Length first.
bool put_file_info(Out &out, uint32_t cls, const ShareEntry &e) {
	uint64_t t = filetime(e.modified_unix_ms);
	uint64_t size = e.directory ? 0 : e.size;
	switch (cls) {
	case 4: // FileBasicInformation
		out.u32(36);
		out.u64(t);
		out.u64(t);
		out.u64(t);
		out.u64(t);
		out.u32(attributes(e));
		return true;
	case 5: // FileStandardInformation
		out.u32(22);
		out.u64(size); // AllocationSize
		out.u64(size); // EndOfFile
		out.u32(1);    // NumberOfLinks
		out.u8(0);     // DeletePending
		out.u8(e.directory ? 1 : 0);
		return true;
	case 35: // FileAttributeTagInformation
		out.u32(8);
		out.u32(attributes(e));
		out.u32(0); // ReparseTag
		return true;
	default: return false;
	}
}

// FsInformationClass `cls` of the volume ([MS-FSCC] 2.5), with Length first.
bool put_volume_info(Out &out, uint32_t cls, uint64_t share_id, const std::wstring &label) {
	// The viewer's disk's size isn't known: a size, and nothing free.
	constexpr uint64_t kUnits = 1ull << 28;
	constexpr uint32_t kSectorsPerUnit = 8;
	constexpr uint32_t kBytesPerSector = 512;
	switch (cls) {
	case 1: { // FileFsVolumeInformation
		std::wstring l = label.substr(0, 32);
		uint32_t len = static_cast<uint32_t>((l.size() + 1) * 2);
		out.u32(17 + len);
		out.u64(0); // VolumeCreationTime
		out.u32(static_cast<uint32_t>(share_id ^ (share_id >> 32) ^ 0x67686F73)); // VolumeSerialNumber
		out.u32(len);
		out.u8(0); // SupportsObjects
		out.wide(l);
		out.u16(0);
		return true;
	}
	case 3: // FileFsSizeInformation
		out.u32(24);
		out.u64(kUnits);
		out.u64(0);
		out.u32(kSectorsPerUnit);
		out.u32(kBytesPerSector);
		return true;
	case 4: // FileFsDeviceInformation
		out.u32(8);
		out.u32(0x00000007); // FILE_DEVICE_DISK
		out.u32(0x00000002 | 0x00000010); // FILE_READ_ONLY_DEVICE | FILE_REMOTE_DEVICE
		return true;
	case 5: { // FileFsAttributeInformation
		const std::wstring fs = L"FAT32";
		uint32_t len = static_cast<uint32_t>((fs.size() + 1) * 2);
		out.u32(12 + len);
		// FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK | FILE_READ_ONLY_VOLUME
		out.u32(0x00000002 | 0x00000004 | 0x00080000);
		out.u32(255); // MaximumComponentNameLength
		out.u32(len);
		out.wide(fs);
		out.u16(0);
		return true;
	}
	case 7: // FileFsFullSizeInformation
		out.u32(32);
		out.u64(kUnits);
		out.u64(0);
		out.u64(0);
		out.u32(kSectorsPerUnit);
		out.u32(kBytesPerSector);
		return true;
	default: return false;
	}
}

// What follows a failed request's status, for each major function.
void put_failure(Out &out, uint32_t major) {
	switch (major) {
	case kCreate:
		out.u32(0); // FileId
		out.u8(0);  // Information
		break;
	case kClose: out.zero(4); break;
	case kRead:
	case kQueryInformation:
	case kQueryVolumeInformation:
	case kDeviceControl: out.u32(0); break;
	case kWrite:
	case kSetInformation:
	case kSetVolumeInformation:
	case kDirectoryControl:
		out.u32(0);
		out.u8(0);
		break;
	case kLockControl: out.zero(5); break;
	default: break;
	}
}

} // namespace

void RdpdrClient::handle_irp(std::vector<uint8_t> pdu) {
	In in{pdu.data(), pdu.size()};
	in.skip(4);
	const uint32_t device_id = in.u32();
	const uint32_t file_id = in.u32();
	const uint32_t completion_id = in.u32();
	const uint32_t major = in.u32();
	const uint32_t minor = in.u32();
	if (!in.ok) {
		return;
	}
	static std::atomic<bool> first_irp{true};
	if (first_irp.exchange(false)) {
		SHADE_LOG_INFO("drives: Windows' first request: device %u, major %u, minor %u", device_id, major, minor);
	}
	Out out;
	out.u16(kCore);
	out.u16(kIoCompletion);
	out.u32(device_id);
	out.u32(completion_id);
	const size_t status_at = out.b.size();
	out.u32(kSuccess);
	auto fail = [&](uint32_t status) {
		out.b.resize(status_at + 4);
		out.set_u32(status_at, status);
		put_failure(out, major);
	};

	uint64_t share_id = 0;
	std::string label;
	if (!share_of(device_id, &share_id, &label)) {
		// A drive taken back while Windows still had files open on it.
		if (major == kClose) {
			std::lock_guard<std::mutex> lock(mutex_);
			files_.erase(file_id);
			out.zero(4);
		} else {
			fail(kDeviceNotConnected);
		}
		send_(std::move(out.b));
		return;
	}

	switch (major) {
	case kCreate: {
		const uint32_t access = in.u32();
		in.u64(); // AllocationSize
		in.u32(); // FileAttributes
		in.u32(); // SharedAccess
		const uint32_t disposition = in.u32();
		const uint32_t options = in.u32();
		const uint32_t path_len = in.u32();
		std::wstring wpath = in.wide(path_len);
		std::vector<std::wstring> parts;
		if (!in.ok) {
			fail(kInvalidParameter);
			break;
		}
		if (!split_path(wpath, &parts)) {
			fail(kObjectNameInvalid);
			break;
		}
		std::string path;
		ShareEntry entry;
		Found found = resolve(fs_, share_id, parts, &path, &entry);
		const bool creates = disposition == kSupersede || disposition == kCreateNew || disposition == kOpenIf ||
			disposition == kOverwriteIf;
		if (found == Found::kNoPath) {
			fail(kObjectPathNotFound);
		} else if (found == Found::kNoName) {
			fail(creates ? kMediaWriteProtected : kObjectNameNotFound);
		} else if (disposition == kCreateNew) {
			fail(kObjectNameCollision);
		} else if ((access & kWriteAccess) || disposition == kSupersede || disposition == kOverwrite ||
			disposition == kOverwriteIf || (options & kDeleteOnClose)) {
			fail(kMediaWriteProtected);
		} else if ((options & kDirectoryFile) && !entry.directory) {
			fail(kNotADirectory);
		} else if ((options & kNonDirectoryFile) && entry.directory) {
			fail(kFileIsADirectory);
		} else {
			auto f = std::make_shared<OpenFile>();
			f->device_id = device_id;
			f->share_id = share_id;
			f->path = path;
			f->entry = entry;
			f->label = to_wide(label);
			uint32_t id = 0;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				if (files_.size() < kMaxOpenFiles) {
					id = next_file_++;
					if (next_file_ == 0) {
						next_file_ = 1;
					}
					files_[id] = f;
				}
			}
			if (!id) {
				fail(kTooManyOpenedFiles);
				break;
			}
			out.u32(id);
			out.u8(kFileOpened);
		}
		break;
	}
	case kClose: {
		std::lock_guard<std::mutex> lock(mutex_);
		files_.erase(file_id);
		out.zero(4);
		break;
	}
	case kRead: {
		const uint32_t length = std::min(in.u32(), kMaxRead);
		const uint64_t offset = in.u64();
		std::shared_ptr<OpenFile> f = file(file_id);
		if (!in.ok) {
			fail(kInvalidParameter);
			break;
		}
		if (!f) {
			fail(kInvalidHandle);
			break;
		}
		if (f->entry.directory) {
			fail(kInvalidDeviceRequest);
			break;
		}
		std::lock_guard<std::mutex> lock(f->mutex);
		if (!f->reader) {
			f->reader = fs_->open(f->share_id, f->path);
		}
		std::vector<uint8_t> buf(length);
		int64_t n = f->reader && length ? f->reader->read(offset, buf.data(), buf.size()) : 0;
		if (n < 0) {
			fail(kUnexpectedNetworkError);
			break;
		}
		out.u32(static_cast<uint32_t>(n));
		out.bytes(buf.data(), static_cast<size_t>(n));
		break;
	}
	case kWrite:
	case kSetInformation:
	case kSetVolumeInformation: fail(kMediaWriteProtected); break;
	case kQueryInformation: {
		const uint32_t cls = in.u32();
		std::shared_ptr<OpenFile> f = file(file_id);
		if (!f) {
			fail(kInvalidHandle);
		} else if (!put_file_info(out, cls, f->entry)) {
			fail(kNotSupported);
		}
		break;
	}
	case kQueryVolumeInformation: {
		const uint32_t cls = in.u32();
		if (!put_volume_info(out, cls, share_id, to_wide(label))) {
			fail(kNotSupported);
		}
		break;
	}
	case kDirectoryControl: {
		if (minor != kQueryDirectory) {
			// Change notifications: Explorer refreshes by itself.
			out.b.resize(status_at + 4);
			out.set_u32(status_at, kNotSupported);
			out.u32(0);
			break;
		}
		const uint32_t cls = in.u32();
		const uint8_t initial = in.u8();
		const uint32_t path_len = in.u32();
		in.skip(23);
		std::wstring wpath = in.wide(path_len);
		std::shared_ptr<OpenFile> f = file(file_id);
		if (!in.ok) {
			fail(kInvalidParameter);
			break;
		}
		if (!f) {
			fail(kInvalidHandle);
			break;
		}
		std::lock_guard<std::mutex> lock(f->mutex);
		if (initial) {
			// The folder and a pattern, from the drive's root.
			std::vector<std::wstring> parts;
			if (!split_path(wpath, &parts) || !f->entry.directory) {
				fail(kNoSuchFile);
				break;
			}
			std::wstring pattern = L"*";
			if (!parts.empty()) {
				pattern = parts.back();
				parts.pop_back();
			}
			std::string dir;
			ShareEntry dir_entry;
			std::vector<ShareEntry> listing;
			if (resolve(fs_, f->share_id, parts, &dir, &dir_entry) != Found::kYes || !dir_entry.directory ||
				!fs_->list(f->share_id, dir, &listing)) {
				fail(kNoSuchFile);
				break;
			}
			f->matches.clear();
			f->next = 0;
			// A folder lists itself and its parent, as on NTFS; the root doesn't.
			if (!dir.empty()) {
				for (const char *dots : {".", ".."}) {
					ShareEntry e = dir_entry;
					e.name = dots;
					if (matches(pattern, to_wide(e.name))) {
						f->matches.push_back(e);
					}
				}
			}
			for (const ShareEntry &e : listing) {
				if (matches(pattern, to_wide(e.name))) {
					f->matches.push_back(e);
				}
			}
			if (f->matches.empty()) {
				fail(kNoSuchFile);
				break;
			}
		}
		if (f->next >= f->matches.size()) {
			fail(kNoMoreFiles);
			break;
		}
		if (!put_dir_entry(out, cls, f->matches[f->next])) {
			fail(kNotSupported);
			break;
		}
		++f->next;
		break;
	}
	case kDeviceControl: fail(kInvalidDeviceRequest); break;
	case kLockControl: out.zero(5); break; // nothing writes here to lock against
	default:
		out.b.resize(status_at + 4);
		out.set_u32(status_at, kNotSupported);
		break;
	}
	send_(std::move(out.b));
}

} // namespace shade
