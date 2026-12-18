// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/client_files.hpp"

#include "common/log.hpp"
#include "shade_files.pb.h"

namespace shade {

ClientFiles::ClientFiles(ClipboardHelper *helper, std::function<void(const gdp::session::FileFetch &)> send_fetch)
	: helper_(helper) {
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
	helper_->set_reads(reads_);
}

ClientFiles::~ClientFiles() {
	// Reads from here on fail, and one the helper's server thread waits in
	// returns at once.
	helper_->set_reads(nullptr);
	reads_->close();
	if (offered_) {
		files::ToHelper msg;
		msg.mutable_withdraw();
		helper_->send(msg);
	}
}

void ClientFiles::add_list(const gdp::session::FileList &list) {
	if (list.files_size() == 0) {
		if (offered_) {
			files::ToHelper msg;
			msg.mutable_withdraw();
			helper_->send(msg);
		}
		offered_ = false;
		return;
	}
	if (!helper_->start()) {
		SHADE_LOG_INFO("files: no clipboard helper; the viewer's copy isn't on the clipboard");
		return;
	}
	files::ToHelper msg;
	msg.mutable_offer()->set_list(list.SerializeAsString());
	if (!helper_->send(msg)) {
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

void ClientFiles::poll() {
	reads_->dispatch();
}

} // namespace shade
