// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/files/session_files.hpp"

#include "common/log.hpp"

namespace shade {

SessionFiles::SessionFiles(SessionServer *server, SessionUser *user, const SessionServer::ViewerTerms &terms,
	const std::vector<std::string> &copied)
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
	// The helper: the viewer's copies pasted here (file-clipboard), and the
	// session's copies read as the user (clipboard).
	if (tree_ || terms.clipboard) {
		client_files_ = std::make_unique<ClientFiles>(user_token,
			[server](const gdp::session::FileFetch &fetch) { server->send_file_fetch(fetch); });
	}
	if (tree_) {
		receiver_->on_answer = [this](std::unique_ptr<gdp::Stream> stream, const gdp::session::FileAnswer &answer,
								   std::vector<uint8_t> first) {
			client_files_->answer(std::move(stream), answer, std::move(first));
		};
	}
	if (!copied.empty()) {
		copied_files_changed(copied);
	}
}

SessionFiles::~SessionFiles() {
	// The client's copy off the clipboard, and the helper ended, before the
	// transfers whose answers it may still be waiting for go.
	client_files_.reset();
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

void SessionFiles::read_clipboard_as_user() {
	if (client_files_) {
		client_files_->read_clipboard();
	}
}

bool SessionFiles::take_user_clipboard(UserClipboard *out) {
	return client_files_ && client_files_->take_clipboard(out);
}

void SessionFiles::poll() {
	receiver_->poll();
	if (sender_) {
		sender_->poll();
	}
	if (client_files_) {
		client_files_->poll();
	}
	if (close_code_) {
		uint64_t code = close_code_;
		close_code_ = 0;
		server_->close_viewer(code);
	}
}

} // namespace shade
