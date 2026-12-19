// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The client's side of Windows' drive redirection ([MS-RDPEFS]), with the
// viewer's shared folders (gdp-spec.md §7.12, file-share) as its drives.
//
// Windows has no FUSE to mount them with, but an RDP session already shows
// its client's drives as \\tsclient\<name>: UmRdpService and rdpdr.sys
// serve them, talking RDPDR to the client over a static virtual channel.
// ghost-wrds hands that channel to shade (rdpdr_channel.hpp), and this
// plays the RDP client: it announces each shared folder as a drive and
// answers the I/O requests rdpdr.sys forwards for it from the viewer
// (share_fs.hpp). Read-only, as a share is: anything that would write is
// refused as on a write-protected volume.
//
// The server's PDUs come in on the channel's thread (received()), and I/O
// requests, which may wait on the network, run where `run` puts them;
// their answers go out through `send` from there. Any thread.
#pragma once

#include "session/drives/share_fs.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace shade {

class RdpdrClient : public std::enable_shared_from_this<RdpdrClient> {
public:
	// One PDU to the server.
	using Send = std::function<void(std::vector<uint8_t> pdu)>;
	// Runs an I/O request: on another thread, or at once.
	using Run = std::function<void(std::function<void()> work)>;
	// A drive Windows took (shown), or one it no longer has: \tsclient<dos_name>,
	// and what to call it ("Home on <viewer>").
	using DriveShown = std::function<void(bool shown, const std::string &dos_name, const std::string &label)>;

	// Held by a shared_ptr: the I/O requests it runs keep it alive.
	RdpdrClient(ShareFs *fs, Send send, Run run, DriveShown shown = nullptr);
	~RdpdrClient();
	RdpdrClient(const RdpdrClient &) = delete;
	RdpdrClient &operator=(const RdpdrClient &) = delete;

	// One PDU from the server.
	void received(const uint8_t *data, size_t len);

	// The name the drives are shown with ("Home on <name>"), which the
	// handshake carries: it waits for one, so the first viewer that shares
	// names it for the channel's life. Later calls change nothing.
	void set_client_name(const std::string &name);
	// A shared folder, announced as a drive once the server takes devices
	// (the user is signed in), and taken back.
	void add_share(uint64_t share_id, const std::string &name);
	void remove_share(uint64_t share_id);

	// What a support report says of it.
	std::string describe();

private:
	struct Device {
		uint64_t share_id = 0;
		std::string name;     // the share's
		char dos_name[8] = {}; // \\tsclient\<dos_name>, NUL-terminated
		bool announced = false;
	};
	struct OpenFile;

	void handle_core(uint16_t packet, const uint8_t *body, size_t len);
	void reply_announce();
	void send_capabilities();
	void announce_pending();
	void handle_irp(std::vector<uint8_t> pdu);
	std::shared_ptr<OpenFile> file(uint32_t id);
	bool share_of(uint32_t device_id, uint64_t *share_id, std::string *label);

	ShareFs *fs_;
	Send send_;
	Run run_;
	DriveShown shown_;

	std::mutex mutex_;
	// The handshake: the server's announce, held until there is a client
	// name to answer it with.
	std::optional<std::vector<uint8_t>> pending_announce_;
	std::string client_name_;
	uint16_t version_minor_ = 0;
	uint32_t client_id_ = 0;
	bool have_caps_ = false;      // capabilities exchanged
	bool have_client_id_ = false; // the server confirmed the client id
	bool logged_on_ = false; // the server takes drives
	std::map<uint32_t, Device> devices_;
	uint32_t next_device_ = 1;
	std::map<uint32_t, std::shared_ptr<OpenFile>> files_;
	uint32_t next_file_ = 1;
};

} // namespace shade
