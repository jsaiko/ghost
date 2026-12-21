// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/client_files.hpp"

#include "common/log.hpp"
#include "shade_files.pb.h"

namespace shade {

ClientFiles::ClientFiles(ClipboardHelper *helper, std::shared_ptr<ClientFileReads> reads)
	: helper_(helper), reads_(std::move(reads)) {
	helper_->set_reads(reads_);
}

ClientFiles::~ClientFiles() {
	// Reads from here on fail (SessionFiles closes `reads_`, which returns
	// one the helper's server thread waits in at once).
	helper_->set_reads(nullptr);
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
	*msg.mutable_offer()->mutable_list() = list;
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

} // namespace shade
