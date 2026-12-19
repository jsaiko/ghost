// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// RdpdrClient: the RDP client's side of drive redirection ([MS-RDPEFS]),
// playing the server's part with hand-made PDUs, against a shared folder in
// memory: the handshake waiting for a name, drives announced once the user
// is signed in and taken back, and the I/O requests a read-only drive
// answers. Plain assert(), as in libgdp/tests.
#include "session/drives/rdpdr_client.hpp"

#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using shade::RdpdrClient;
using shade::ShareEntry;
using shade::ShareFs;

namespace {

// Folders by path, and files' bytes by path, of share 7.
class MemoryFs : public ShareFs {
public:
	std::map<std::string, std::vector<ShareEntry>> folders;
	std::map<std::string, std::string> files;
	int lists = 0;

	bool list(uint64_t share_id, const std::string &path, std::vector<ShareEntry> *entries) override {
		++lists;
		auto it = folders.find(path);
		if (share_id != 7 || it == folders.end()) {
			return false;
		}
		*entries = it->second;
		return true;
	}

	class Reader : public ShareFs::Reader {
	public:
		explicit Reader(std::string data) : data_(std::move(data)) {}
		int64_t read(uint64_t offset, uint8_t *buf, size_t n) override {
			if (offset >= data_.size()) {
				return 0;
			}
			size_t k = std::min(n, data_.size() - (size_t)offset);
			std::memcpy(buf, data_.data() + offset, k);
			return (int64_t)k;
		}

	private:
		std::string data_;
	};

	std::unique_ptr<ShareFs::Reader> open(uint64_t share_id, const std::string &path) override {
		auto it = files.find(path);
		if (share_id != 7 || it == files.end()) {
			return nullptr;
		}
		return std::make_unique<Reader>(it->second);
	}
};

struct Pdu {
	std::vector<uint8_t> b;
	Pdu &u8(uint8_t v) {
		b.push_back(v);
		return *this;
	}
	Pdu &u16(uint16_t v) { return raw(&v, 2); }
	Pdu &u32(uint32_t v) { return raw(&v, 4); }
	Pdu &u64(uint64_t v) { return raw(&v, 8); }
	Pdu &raw(const void *p, size_t n) {
		b.insert(b.end(), (const uint8_t *)p, (const uint8_t *)p + n);
		return *this;
	}
	Pdu &zero(size_t n) {
		b.insert(b.end(), n, 0);
		return *this;
	}
	Pdu &wide(const wchar_t *s) {
		size_t n = (wcslen(s) + 1) * 2;
		u32((uint32_t)n);
		return raw(s, n);
	}
};

uint16_t u16_at(const std::vector<uint8_t> &b, size_t at) {
	uint16_t v;
	std::memcpy(&v, &b[at], 2);
	return v;
}
uint32_t u32_at(const std::vector<uint8_t> &b, size_t at) {
	uint32_t v;
	std::memcpy(&v, &b[at], 4);
	return v;
}

struct Harness {
	MemoryFs fs;
	std::vector<std::vector<uint8_t>> sent;
	std::shared_ptr<RdpdrClient> client;
	uint32_t next_completion = 100;

	Harness() {
		client = std::make_shared<RdpdrClient>(
			&fs, [this](std::vector<uint8_t> pdu) { sent.push_back(std::move(pdu)); },
			[](std::function<void()> work) { work(); });
	}

	void receive(const Pdu &p) { client->received(p.b.data(), p.b.size()); }

	std::vector<uint8_t> take() {
		assert(!sent.empty());
		std::vector<uint8_t> b = sent.front();
		sent.erase(sent.begin());
		return b;
	}

	// An I/O request's header; the completion's status is at 12, its body
	// from 16.
	Pdu irp(uint32_t device, uint32_t file, uint32_t major, uint32_t minor = 0) {
		Pdu p;
		p.u16(0x4472).u16(0x4952).u32(device).u32(file).u32(next_completion++).u32(major).u32(minor);
		return p;
	}

	std::vector<uint8_t> complete(const Pdu &p) {
		receive(p);
		std::vector<uint8_t> r = take();
		assert(u16_at(r, 0) == 0x4472 && u16_at(r, 2) == 0x4943);
		assert(u32_at(r, 8) == next_completion - 1);
		return r;
	}

	// IRP_MJ_CREATE of `path`; the completion.
	std::vector<uint8_t> create(uint32_t device, const wchar_t *path, uint32_t access = 0x80000000 /* GENERIC_READ */,
		uint32_t disposition = 1 /* FILE_OPEN */, uint32_t options = 0) {
		Pdu p = irp(device, 0, 0x00);
		p.u32(access).u64(0).u32(0).u32(7).u32(disposition).u32(options).wide(path);
		return complete(p);
	}
};

void handshake(Harness &h) {
	Pdu announce;
	announce.u16(0x4472).u16(0x496E).u16(1).u16(0x000D).u32(0x1234);
	h.receive(announce);
	// No name yet: nothing is answered.
	assert(h.sent.empty());
	h.client->set_client_name("office-pc");
	std::vector<uint8_t> confirm = h.take();
	assert(u16_at(confirm, 2) == 0x4343 && u16_at(confirm, 6) == 0x000D && u32_at(confirm, 8) == 0x1234);
	std::vector<uint8_t> name = h.take();
	assert(u16_at(name, 2) == 0x434E && u32_at(name, 4) == 1 && u32_at(name, 12) == 20);
	assert(std::memcmp(&name[16], L"office-pc", 18) == 0);
	// A later viewer's name changes nothing.
	h.client->set_client_name("other");
	assert(h.sent.empty());

	Pdu caps;
	caps.u16(0x4472).u16(0x5350).u16(1).u16(0).u16(1).u16(44).u32(2).zero(36);
	h.receive(caps);
	std::vector<uint8_t> ours = h.take();
	assert(u16_at(ours, 2) == 0x4350 && u16_at(ours, 4) == 2);
	assert(u16_at(ours, 8) == 1 && u16_at(ours, 10) == 44 && u16_at(ours, 52) == 4);

	Pdu confirmed;
	confirmed.u16(0x4472).u16(0x4343).u16(1).u16(0x000D).u32(0x1234);
	h.receive(confirmed);
	assert(h.sent.empty());
}

void announces_drives_once_signed_in() {
	Harness h;
	handshake(h);
	h.client->add_share(7, "Documents");
	h.client->add_share(8, "Documents");
	h.client->add_share(9, "Fotos Ünd");
	assert(h.sent.empty()); // not before the user is signed in
	Pdu logged_on;
	logged_on.u16(0x4472).u16(0x554C);
	h.receive(logged_on);
	std::vector<uint8_t> list = h.take();
	assert(u16_at(list, 2) == 0x4441 && u32_at(list, 4) == 3);
	// Each: type, id, an 8-byte DOS name, its data's length, the data.
	size_t at = 8;
	const char *want[] = {"Documen", "Docume2", "Fotos__"};
	for (const char *name : want) {
		assert(u32_at(list, at) == 8);
		assert(std::strcmp((const char *)&list[at + 8], name) == 0);
		uint32_t len = u32_at(list, at + 16);
		assert(len == std::strlen(name) + 1);
		at += 20 + len;
	}
	assert(at == list.size());

	// Taken back: removed by id.
	h.client->remove_share(8);
	std::vector<uint8_t> removed = h.take();
	assert(u16_at(removed, 2) == 0x444D && u32_at(removed, 4) == 1 && u32_at(removed, 8) == 2);

	// The server starting over: answered at once, the drives announced again.
	Pdu announce;
	announce.u16(0x4472).u16(0x496E).u16(1).u16(0x000D).u32(0x99);
	h.receive(announce);
	assert(h.take().size() && h.take().size()); // confirm, name
	Pdu caps;
	caps.u16(0x4472).u16(0x5350).u16(0).u16(0);
	h.receive(caps);
	h.take();
	h.receive(logged_on);
	list = h.take();
	assert(u16_at(list, 2) == 0x4441 && u32_at(list, 4) == 2);
}

void serves_a_read_only_drive() {
	Harness h;
	h.fs.folders[""] = {{"Docs", 0, 1700000000000, true}, {"top.bin", 3, 0, false}};
	h.fs.folders["Docs"] = {{"a.txt", 10, 1700000000000, false}, {"b.md", 2, 0, false}};
	h.fs.files["Docs/a.txt"] = "0123456789";
	handshake(h);
	h.client->add_share(7, "Home");
	Pdu logged_on;
	logged_on.u16(0x4472).u16(0x554C);
	h.receive(logged_on);
	h.take();
	const uint32_t dev = 1;

	// Opened without regard to case, and read from an offset.
	std::vector<uint8_t> r = h.create(dev, L"\\docs\\A.TXT");
	assert(u32_at(r, 12) == 0);
	uint32_t file = u32_at(r, 16);
	assert(file != 0 && r[20] == 1 /* FILE_OPENED */);
	Pdu read = h.irp(dev, file, 0x03);
	read.u32(4).u64(3).zero(20);
	r = h.complete(read);
	assert(u32_at(r, 12) == 0 && u32_at(r, 16) == 4 && std::memcmp(&r[20], "3456", 4) == 0);
	// Past the end: nothing.
	Pdu late = h.irp(dev, file, 0x03);
	late.u32(4).u64(10).zero(20);
	r = h.complete(late);
	assert(u32_at(r, 12) == 0 && u32_at(r, 16) == 0);

	// FileStandardInformation: its size, not a folder.
	Pdu info = h.irp(dev, file, 0x05);
	info.u32(5).u32(0).zero(24);
	r = h.complete(info);
	assert(u32_at(r, 12) == 0 && u32_at(r, 16) == 22 && u32_at(r, 20) == 10 && r[20 + 21] == 0);
	// Writes refused, as on a write-protected volume.
	Pdu write = h.irp(dev, file, 0x04);
	write.u32(1).u64(0).zero(20).u8('x');
	r = h.complete(write);
	assert(u32_at(r, 12) == 0xC00000A2);
	Pdu close = h.irp(dev, file, 0x02);
	close.zero(32);
	r = h.complete(close);
	assert(u32_at(r, 12) == 0 && r.size() == 16 + 4);

	// Opens that would write, and names that aren't there.
	assert(u32_at(h.create(dev, L"\\Docs\\a.txt", 0x40000000 /* GENERIC_WRITE */), 12) == 0xC00000A2);
	assert(u32_at(h.create(dev, L"\\Docs\\new.txt", 0x80000000, 2 /* FILE_CREATE */), 12) == 0xC00000A2);
	assert(u32_at(h.create(dev, L"\\Docs\\missing.txt"), 12) == 0xC0000034);
	assert(u32_at(h.create(dev, L"\\Nope\\a.txt"), 12) == 0xC000003A);
	assert(u32_at(h.create(dev, L"\\Docs\\..\\top.bin"), 12) == 0xC0000033);
	assert(u32_at(h.create(dev, L"\\Docs", 0x80000000, 1, 0x40 /* FILE_NON_DIRECTORY_FILE */), 12) == 0xC00000BA);

	// A folder's listing: itself and its parent, then what is in it.
	r = h.create(dev, L"\\Docs", 0x80000000, 1, 0x1 /* FILE_DIRECTORY_FILE */);
	assert(u32_at(r, 12) == 0);
	uint32_t dir = u32_at(r, 16);
	std::vector<std::wstring> names;
	for (bool initial = true;; initial = false) {
		Pdu q = h.irp(dev, dir, 0x0C, 0x01);
		q.u32(3 /* FileBothDirectoryInformation */).u8(initial ? 1 : 0);
		const wchar_t *pattern = L"\\Docs\\*";
		q.u32((uint32_t)(wcslen(pattern) + 1) * 2).zero(23).raw(pattern, (wcslen(pattern) + 1) * 2);
		r = h.complete(q);
		if (u32_at(r, 12) != 0) {
			assert(u32_at(r, 12) == 0x80000006); // STATUS_NO_MORE_FILES
			break;
		}
		uint32_t len = u32_at(r, 16);
		uint32_t name_len = u32_at(r, 20 + 60);
		assert(len == 93 + name_len);
		names.emplace_back((const wchar_t *)&r[20 + 93], name_len / 2);
	}
	assert((names == std::vector<std::wstring>{L".", L"..", L"a.txt", L"b.md"}));
	// A pattern nothing matches.
	Pdu none = h.irp(dev, dir, 0x0C, 0x01);
	const wchar_t *pattern = L"\\Docs\\*.png";
	none.u32(1).u8(1).u32((uint32_t)(wcslen(pattern) + 1) * 2).zero(23).raw(pattern, (wcslen(pattern) + 1) * 2);
	r = h.complete(none);
	assert(u32_at(r, 12) == 0xC000000F);
	// And one that does, without regard to case.
	Pdu md = h.irp(dev, dir, 0x0C, 0x01);
	pattern = L"\\Docs\\*.MD";
	md.u32(12).u8(1).u32((uint32_t)(wcslen(pattern) + 1) * 2).zero(23).raw(pattern, (wcslen(pattern) + 1) * 2);
	r = h.complete(md);
	assert(u32_at(r, 12) == 0 && std::memcmp(&r[20 + 12], L"b.md", 8) == 0);

	// The volume: read-only.
	Pdu vol = h.irp(dev, dir, 0x0A);
	vol.u32(5).u32(0).zero(24);
	r = h.complete(vol);
	assert(u32_at(r, 12) == 0 && (u32_at(r, 20) & 0x00080000));

	// The share taken back: what Windows still has open on it fails.
	h.client->remove_share(7);
	h.take();
	Pdu gone = h.irp(dev, dir, 0x05);
	gone.u32(4).u32(0).zero(24);
	r = h.complete(gone);
	assert(u32_at(r, 12) == 0xC000009D);
}

} // namespace

int main() {
	announces_drives_once_signed_in();
	serves_a_read_only_drive();
	std::printf("rdpdr_client_test: ok\n");
	return 0;
}
