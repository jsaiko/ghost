// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/video_pipeline.hpp"

#include "common/log.hpp"
#include "gdp/clock.hpp"
#include "session/capture/dxgi_duplication.hpp"
#include "session/capture/gdi_capture.hpp"

#include <algorithm>

namespace shade {

namespace {

// More queued frames than this means the network side isn't draining:
// the oldest go, since a stale frame is worth nothing.
constexpr size_t kMaxQueuedVideo = 4;
// How long to wait before reopening a source that failed.
constexpr int kReopenDelayMs = 500;
// How often a pipeline fallen back to GDI tries Desktop Duplication again.
constexpr int64_t kDuplicationRetryUs = 2'000'000;

} // namespace

VideoPipeline::~VideoPipeline() {
	stop();
}

bool VideoPipeline::open_source(std::string *error) {
	std::string dxgi_error;
	if (!config_.force_gdi) {
		auto dxgi = std::make_unique<DxgiDuplicationSource>();
		if (dxgi->open(&dxgi_error)) {
			source_ = std::move(dxgi);
		} else {
			SHADE_LOG_INFO("Desktop Duplication unavailable (%s); falling back to GDI", dxgi_error.c_str());
		}
	}
	if (!source_ || source_->width() <= 0) {
		auto gdi = std::make_unique<GdiCaptureSource>();
		if (!gdi->open(error)) {
			source_.reset();
			return false;
		}
		source_ = std::move(gdi);
	}
	std::lock_guard<std::mutex> lock(mutex_);
	out_width_ = source_->width() & ~1;
	out_height_ = source_->height() & ~1;
	out_rect_ = source_->output_rect();
	source_name_ = source_->name();
	return true;
}

void VideoPipeline::retry_duplication() {
	if (config_.force_gdi || std::string(source_->name()) != "gdi") {
		return;
	}
	int64_t now = (int64_t)gdp::monotonic_us();
	if (now - last_duplication_try_us_ < kDuplicationRetryUs) {
		return;
	}
	last_duplication_try_us_ = now;
	auto dxgi = std::make_unique<DxgiDuplicationSource>();
	std::string error;
	if (!dxgi->open(&error)) {
		SHADE_LOG_DEBUG("Desktop Duplication still unavailable: %s", error.c_str());
		return;
	}
	source_ = std::move(dxgi);
	{
		std::lock_guard<std::mutex> lock(mutex_);
		out_width_ = source_->width() & ~1;
		out_height_ = source_->height() & ~1;
		out_rect_ = source_->output_rect();
		source_name_ = source_->name();
	}
	keyframe_requested_ = true;
}

bool VideoPipeline::start(const Config &config, std::string *error) {
	stop();
	config_ = config;
	bitrate_bps_ = config.bitrate_bps;
	if (!open_source(error)) {
		return false;
	}
	event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	running_ = true;
	thread_ = std::thread(&VideoPipeline::run, this);
	return true;
}

void VideoPipeline::stop() {
	if (running_) {
		running_ = false;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			wake_.notify_all();
		}
		thread_.join();
	}
	encoder_.close();
	source_.reset();
	if (event_) {
		CloseHandle(event_);
		event_ = nullptr;
	}
}

void VideoPipeline::set_active(bool active, YuvMatrix matrix) {
	std::lock_guard<std::mutex> lock(mutex_);
	active_ = active;
	matrix_ = matrix;
	activated_ = active;
	if (!active) {
		queue_.clear();
	}
	wake_.notify_all();
}

void VideoPipeline::output_size(int *width, int *height) const {
	std::lock_guard<std::mutex> lock(mutex_);
	*width = out_width_;
	*height = out_height_;
}

RECT VideoPipeline::output_rect() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return out_rect_;
}

std::string VideoPipeline::source_name() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return source_name_;
}

bool VideoPipeline::pop(PipelineEvent *out) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (queue_.empty()) {
		return false;
	}
	*out = std::move(queue_.front());
	queue_.pop_front();
	return true;
}

void VideoPipeline::push(PipelineEvent &&ev) {
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!active_) {
			return;
		}
		if (ev.kind == PipelineEvent::Kind::kVideo) {
			size_t video = (size_t)std::count_if(queue_.begin(), queue_.end(),
				[](const PipelineEvent &e) { return e.kind == PipelineEvent::Kind::kVideo; });
			if (video >= kMaxQueuedVideo) {
				auto oldest = std::find_if(queue_.begin(), queue_.end(),
					[](const PipelineEvent &e) { return e.kind == PipelineEvent::Kind::kVideo; });
				queue_.erase(oldest);
				// What follows a dropped frame can't be decoded until a keyframe.
				keyframe_requested_ = true;
			}
		}
		queue_.push_back(std::move(ev));
	}
	SetEvent(event_);
}

void VideoPipeline::encode_and_push(bool force_keyframe) {
	int w = source_->width() & ~1;
	int h = source_->height() & ~1;
	YuvMatrix matrix;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		matrix = matrix_;
		out_width_ = w;
		out_height_ = h;
		out_rect_ = source_->output_rect();
	}
	uint32_t bitrate = bitrate_bps_;
	if (!encoder_.is_open() || encoder_.width() != w || encoder_.height() != h) {
		if (!encoder_.open(w, h, config_.fps, bitrate, matrix)) {
			return;
		}
		applied_bitrate_ = bitrate;
		force_keyframe = true;
	} else if (bitrate != applied_bitrate_) {
		encoder_.set_bitrate(bitrate);
		applied_bitrate_ = bitrate;
	}
	int64_t capture_us = (int64_t)gdp::monotonic_us();
	bool keyframe = false;
	if (!encoder_.encode(source_->image(), source_->stride(), force_keyframe, &encoded_, &keyframe)) {
		encoder_.close();
		return;
	}
	if (encoded_.empty()) {
		return;
	}
	PipelineEvent ev;
	ev.kind = PipelineEvent::Kind::kVideo;
	ev.data = encoded_;
	ev.keyframe = keyframe;
	ev.capture_us = capture_us;
	ev.width = w;
	ev.height = h;
	push(std::move(ev));
}

void VideoPipeline::run() {
	const int64_t interval_us = 1'000'000 / std::max(1, config_.fps);
	int64_t next_due_us = 0;
	int64_t next_poll_us = 0; // GDI only
	bool dirty = false;

	while (running_) {
		bool activated = false;
		{
			std::unique_lock<std::mutex> lock(mutex_);
			wake_.wait(lock, [&] { return !running_ || active_; });
			if (!running_) {
				break;
			}
			activated = activated_;
			activated_ = false;
		}

		if (activated || !source_) {
			// A fresh source: Desktop Duplication's first frame is the whole
			// desktop, which the new viewer's keyframe needs.
			source_.reset();
			encoder_.close();
			std::string error;
			if (!open_source(&error)) {
				SHADE_LOG_ERROR("no capture source: %s", error.c_str());
				Sleep(kReopenDelayMs);
				continue;
			}
			keyframe_requested_ = true;
			dirty = false;
			const CursorImage &c = source_->cursor();
			if (c.width) {
				PipelineEvent ev;
				ev.kind = PipelineEvent::Kind::kCursorShape;
				ev.cursor = c;
				push(std::move(ev));
			}
		}

		retry_duplication();

		int64_t now = (int64_t)gdp::monotonic_us();
		// Without an image yet there is nothing to encode, however overdue:
		// wait for one, which ends the wait as soon as it's there.
		bool pending = (dirty || keyframe_requested_) && source_->has_image();
		int wait_ms = pending ? (int)std::max<int64_t>(0, (next_due_us - now) / 1000) : 50;
		const bool polled = std::string(source_->name()) == "gdi";
		if (polled) {
			// GDI is polled: once per frame interval, whether or not the last
			// poll found anything to encode.
			wait_ms = (int)std::max<int64_t>(1, (next_poll_us - now + 999) / 1000);
			next_poll_us = std::max(next_poll_us, now) + interval_us;
		}

		CaptureResult r;
		FrameSource::Status status = source_->capture(wait_ms, &r);
		if (status == FrameSource::Status::kLost || status == FrameSource::Status::kFailed) {
			SHADE_LOG_INFO("capture source %s lost; reopening", source_->name());
			source_.reset();
			Sleep(status == FrameSource::Status::kFailed ? kReopenDelayMs : 50);
			std::string error;
			if (!open_source(&error)) {
				SHADE_LOG_ERROR("no capture source: %s", error.c_str());
				Sleep(kReopenDelayMs);
				continue;
			}
			// The new source's first frame is a full picture; send it whole.
			keyframe_requested_ = true;
			continue;
		}

		if (r.cursor_shape_changed) {
			PipelineEvent ev;
			ev.kind = PipelineEvent::Kind::kCursorShape;
			ev.cursor = source_->cursor();
			push(std::move(ev));
		}
		if (r.cursor_moved) {
			PipelineEvent ev;
			if (!r.cursor_visible) {
				ev.kind = PipelineEvent::Kind::kCursorShape; // 0x0: hidden
			} else {
				ev.kind = PipelineEvent::Kind::kCursorPosition;
				int w = std::max(1, source_->width());
				int h = std::max(1, source_->height());
				ev.x = std::clamp((double)r.cursor_x / w, 0.0, 1.0);
				ev.y = std::clamp((double)r.cursor_y / h, 0.0, 1.0);
			}
			push(std::move(ev));
		}
		if (r.new_image) {
			dirty = true;
		}

		now = (int64_t)gdp::monotonic_us();
		bool want_keyframe = keyframe_requested_;
		// The polling already paces GDI; holding it to next_due_us as well
		// would skip a poll's frame whenever the two drift apart.
		if ((dirty || want_keyframe) && source_->has_image() && (polled || now >= next_due_us)) {
			keyframe_requested_ = false;
			encode_and_push(want_keyframe);
			dirty = false;
			next_due_us = now + interval_us;
		}
	}
	encoder_.close();
}

} // namespace shade
