// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/clipboard/user_clipboard.hpp"

#include "common/log.hpp"
#include "gdp/clipboard.hpp"

namespace shade {

void UserClipboard::changed(const files::ClipboardChanged &now) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (now.ours()) {
		// Forgotten, not reported: the viewer holds its own copy.
		files_.clear();
		return;
	}
	// The helper keeps to the limit; this process doesn't take its word.
	std::string text = now.text().size() <= gdp::kMaxClipboardBytes ? now.text() : std::string();
	if (text != text_) {
		text_ = std::move(text);
		changed_ = true;
	}
	std::vector<std::string> files(now.paths().begin(), now.paths().end());
	if (files != files_) {
		SHADE_LOG_INFO("clipboard: %zu file(s) and folder(s) copied in the session", files.size());
		files_ = std::move(files);
		files_changed_ = true;
	}
}

bool UserClipboard::take_change(std::string *text) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (!changed_) {
		return false;
	}
	changed_ = false;
	*text = text_;
	return true;
}

std::string UserClipboard::current() {
	std::lock_guard<std::mutex> lock(mutex_);
	return text_;
}

bool UserClipboard::take_files_change(std::vector<std::string> *paths) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (!files_changed_) {
		return false;
	}
	files_changed_ = false;
	*paths = files_;
	return true;
}

std::vector<std::string> UserClipboard::current_files() {
	std::lock_guard<std::mutex> lock(mutex_);
	return files_;
}

} // namespace shade
