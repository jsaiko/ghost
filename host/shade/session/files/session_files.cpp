// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/session_files.hpp"

#include "common/log.hpp"

namespace shade {

SessionFiles::SessionFiles(SessionServer *server, SessionUser *user, ClipboardHelper *helper, Drives *drives,
	const SessionServer::ViewerTerms &terms, const std::vector<std::string> &copied)
	: server_(server), tree_(terms.file_clipboard) {
	auto user_token = [user] { return user->token(); };
	receiver_ = std::make_unique<FileReceiver>(user_token, [this](uint64_t error_code) {
		if (!close_code_) {
			close_code_ = error_code;
		}
	});
	// The files the user copies are clipboard content (§7.12): only with
	// "clipboard" in effect too.
	if (terms.clipboard) {
		sender_ = std::make_unique<FileSender>(user_token, [server] { return server->rtt_us(); },
			[server] { return server->send_queue_clear(); });
		receiver_->on_request = [this](std::unique_ptr<gdp::Stream> stream, const gdp::session::FileRequest &request) {
			sender_->serve(std::move(stream), request);
		};
		if (tree_) {
			receiver_->on_listing = [this](std::unique_ptr<gdp::Stream> stream,
										const gdp::session::FileListingRequest &request) {
				sender_->serve_listing(std::move(stream), request);
			};
		}
	}
	// What the viewer's copies pasted here and its shared folders read: one
	// set of fetches, answered by fetch id.
	if (tree_ || terms.file_share) {
		reads_ = std::make_shared<ClientFileReads>(
			[server](uint64_t id, const ClientFileReads::Target &target, uint64_t offset, bool listing) {
				gdp::session::FileFetch fetch;
				fetch.set_fetch_id(id);
				if (target.share_id) {
					fetch.set_share_id(target.share_id);
					fetch.set_path(target.path);
				} else {
					fetch.set_list_id(target.list_id);
					fetch.set_index(target.index);
				}
				fetch.set_offset(offset);
				fetch.set_listing(listing);
				server->send_file_fetch(fetch);
			});
		receiver_->on_answer = [this](std::unique_ptr<gdp::Stream> stream, const gdp::session::FileAnswer &answer,
								   std::vector<uint8_t> first) {
			reads_->answer(answer.fetch_id(), std::move(stream), std::move(first));
		};
	}
	// The viewer's copies pasted here.
	if (tree_) {
		client_files_ = std::make_unique<ClientFiles>(helper, reads_);
	}
	// Its shared folders, as drives.
	if (terms.file_share && drives) {
		drives_ = drives;
		drives_->set_reads(reads_);
	}
	if (!copied.empty()) {
		copied_files_changed(copied);
	}
}

SessionFiles::~SessionFiles() {
	// The client's copy off the clipboard, and the helper's and the drives'
	// reads failed (one waiting returns at once), before the transfers whose
	// answers they may still be waiting for go.
	client_files_.reset();
	if (drives_) {
		drives_->set_reads(nullptr);
	}
	if (reads_) {
		reads_->close();
	}
	sender_.reset();
	receiver_.reset();
}

void SessionFiles::add_stream(std::unique_ptr<gdp::Stream> stream) {
	receiver_->add_stream(std::move(stream));
}

void SessionFiles::copied_files_changed(const std::vector<std::string> &paths) {
	if (!sender_) {
		return;
	}
	if (paths.empty() && last_list_empty_) {
		return; // nothing listed, nothing to take back
	}
	// What was asked for, not what comes of it: a copy taken back before its
	// list is built must still send the empty one.
	last_list_empty_ = paths.empty();
	SHADE_LOG_DEBUG("files: listing %zu copied file(s) and folder(s) for the viewer", paths.size());
	sender_->set_list(paths, tree_, [this](const gdp::session::FileList &list) { server_->send_file_list(list); });
}

void SessionFiles::client_list(const gdp::session::FileList &list) {
	if (client_files_) {
		client_files_->add_list(list);
	}
}

void SessionFiles::poll() {
	receiver_->poll();
	if (sender_) {
		sender_->poll();
	}
	if (reads_) {
		reads_->dispatch();
	}
	if (close_code_) {
		uint64_t code = close_code_;
		close_code_ = 0;
		server_->close_viewer(code);
	}
}

} // namespace shade
