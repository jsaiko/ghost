// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/drives/drives.hpp"

#include "common/log.hpp"

namespace shade {

namespace {

// I/O requests served at once: Explorer reading one file while it lists
// another folder, a thumbnail or two.
constexpr int kWorkers = 4;

} // namespace

Drives::Drives() {
	for (int i = 0; i < kWorkers; ++i) {
		workers_.emplace_back([this] { worker(); });
	}
}

Drives::~Drives() {
	fs_.set_reads(nullptr);
	{
		std::lock_guard<std::mutex> lock(work_mutex_);
		stopping_ = true;
	}
	work_ready_.notify_all();
	for (std::thread &t : workers_) {
		t.join();
	}
	// The channel's thread, which may still pass a PDU to the client.
	channel_.reset();
	client_.reset();
}

void Drives::run(std::function<void()> work) {
	{
		std::lock_guard<std::mutex> lock(work_mutex_);
		if (stopping_) {
			return;
		}
		work_.push_back(std::move(work));
	}
	work_ready_.notify_one();
}

void Drives::worker() {
	for (;;) {
		std::function<void()> work;
		{
			std::unique_lock<std::mutex> lock(work_mutex_);
			work_ready_.wait(lock, [this] { return stopping_ || !work_.empty(); });
			if (stopping_) {
				return;
			}
			work = std::move(work_.front());
			work_.pop_front();
		}
		work();
	}
}

void Drives::set_channel(HANDLE pipe) {
	// The old channel first: its thread stops passing PDUs to the old client.
	channel_.reset();
	// What Windows had of the old one is gone with it.
	explorer_.hide_all();
	auto channel_slot = std::make_shared<std::weak_ptr<RdpdrChannel>>();
	auto client = std::make_shared<RdpdrClient>(
		&fs_,
		[channel_slot](std::vector<uint8_t> pdu) {
			if (std::shared_ptr<RdpdrChannel> c = channel_slot->lock()) {
				c->send(pdu);
			}
		},
		[this](std::function<void()> work) { run(std::move(work)); },
		[this](bool shown, const std::string &dos_name, const std::string &label) {
			if (shown) {
				explorer_.show(dos_name, label);
			} else {
				explorer_.hide(dos_name);
			}
		});
	std::weak_ptr<RdpdrClient> weak = client;
	channel_ = std::make_shared<RdpdrChannel>(
		pipe,
		[weak](const uint8_t *data, size_t len) {
			if (std::shared_ptr<RdpdrClient> c = weak.lock()) {
				c->received(data, len);
			}
		},
		nullptr);
	*channel_slot = channel_;
	client_ = client;
	SHADE_LOG_INFO("drives: ghostd.exe passed the RDPDR channel");
	// A reconnected session's new channel: what the viewer shares still is.
	if (!client_name_.empty()) {
		client_->set_client_name(client_name_);
	}
	for (const auto &[id, name] : shares_) {
		client_->add_share(id, name);
	}
}

void Drives::expect_channel() {
	channel_expected_ = true;
}

bool Drives::available() const {
	if (!channel_) {
		return channel_expected_;
	}
	return channel_->open();
}

void Drives::viewer_attached(const std::string &client_name) {
	if (client_name_.empty()) {
		client_name_ = client_name.empty() ? "ghost" : client_name;
	}
	if (client_) {
		client_->set_client_name(client_name_);
	}
}

void Drives::share(const gdp::session::FileShare &msg) {
	if (msg.share_id() == 0) {
		return;
	}
	if (msg.removed()) {
		if (shares_.erase(msg.share_id()) && client_) {
			client_->remove_share(msg.share_id());
		}
		fs_.forget(msg.share_id());
		return;
	}
	// §7.12's name rules are the viewer's to keep; a name that breaks them
	// is shown as it can be (the drive's name is ASCII anyway).
	if (shares_.count(msg.share_id()) || msg.name().empty() || msg.name().size() > 255) {
		return;
	}
	shares_[msg.share_id()] = msg.name();
	if (client_) {
		client_->add_share(msg.share_id(), msg.name());
	}
}

void Drives::viewer_left() {
	for (const auto &[id, name] : shares_) {
		if (client_) {
			client_->remove_share(id);
		}
		fs_.forget(id);
	}
	shares_.clear();
}

void Drives::set_reads(std::shared_ptr<ClientFileReads> reads) {
	fs_.set_reads(std::move(reads));
}

std::string Drives::describe() {
	if (!client_) {
		return "drives: no RDPDR channel\n";
	}
	return client_->describe();
}

} // namespace shade
