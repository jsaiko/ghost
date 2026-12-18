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
// How often the idle pump sends the refinement tiles that have settled while
// the desktop is still: one 60 Hz frame. The settle time is measured in
// time, so this only bounds how late a due tile goes out.
constexpr int64_t kPumpIntervalUs = 16'667;
// How often a frame held back by rate control's gate looks again: the
// backlog drains on the transport's schedule, and a few ms past that is
// noise next to the backlog limit (tens of ms) that closed the gate.
constexpr int64_t kGatePollUs = 4'000;
// Above this many pixels (2560x1600) x264 encodes at most kLargeOutputFps:
// it can't make 60 frames a second at 4K, and the frames it does make look
// better with the bits of 30 than of 60.
constexpr int64_t kFullRatePixels = 2560 * 1600;
constexpr int kLargeOutputFps = 30;

// The frame rate to encode a w x h output at, for a viewer asking `fps`.
int encode_fps(int fps, int w, int h) {
	return (int64_t)w * h > kFullRatePixels ? std::min(fps, kLargeOutputFps) : std::max(1, fps);
}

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
	forget_pump_frame();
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
	forget_pump_frame();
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

void VideoPipeline::set_active(bool active, const ViewerTerms &terms) {
	std::lock_guard<std::mutex> lock(mutex_);
	active_ = active;
	terms_ = terms;
	activated_ = active;
	// A new viewer starts unpaused, with nothing lost (§7.8).
	pause_request_ = -1;
	profile_request_ = -1;
	lost_seqs_.clear();
	lost_unknown_ = false;
	if (!active) {
		queue_.clear();
	}
	wake_.notify_all();
}

void VideoPipeline::set_refine_paused(bool paused) {
	std::lock_guard<std::mutex> lock(mutex_);
	pause_request_ = paused ? 1 : 0;
}

void VideoPipeline::set_network_profile(int network_profile) {
	std::lock_guard<std::mutex> lock(mutex_);
	profile_request_ = network_profile;
}

void VideoPipeline::frames_lost(const std::vector<uint64_t> &seqs, bool unknown) {
	std::lock_guard<std::mutex> lock(mutex_);
	lost_seqs_.insert(lost_seqs_.end(), seqs.begin(), seqs.end());
	lost_unknown_ = lost_unknown_ || unknown;
}

void VideoPipeline::apply_refine_requests() {
	int pause = -1;
	int profile = -1;
	std::vector<uint64_t> lost;
	bool unknown = false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		std::swap(pause, pause_request_);
		std::swap(profile, profile_request_);
		lost.swap(lost_seqs_);
		std::swap(unknown, lost_unknown_);
	}
	if (profile >= 0) {
		network_profile_ = profile; // for a refiner opened later
	}
	if (!refine_) {
		return;
	}
	if (profile >= 0 && refiner_.is_open()) {
		refiner_.set_policy(Refiner::policy_for(profile));
	}
	if (!lost.empty() || unknown) {
		refiner_.frames_lost(lost, unknown);
	}
	if (pause >= 0) {
		refiner_.set_paused(pause != 0);
		// The switch takes effect with the next frame, which a still
		// desktop wouldn't send: encode the picture again. No keyframe --
		// the plane is independent of the video.
		refresh_requested_ = true;
	}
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
	bool dropped = false;
	uint64_t dropped_seq = 0;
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
				if (!oldest->layer_only) {
					// What follows a dropped frame can't be decoded until a keyframe.
					keyframe_requested_ = true;
				}
				dropped = true;
				dropped_seq = oldest->seq;
				queue_.erase(oldest);
			}
		}
		queue_.push_back(std::move(ev));
	}
	SetEvent(event_);
	if (dropped && refine_) {
		refiner_.frames_lost({dropped_seq}, false); // its layer never reached the viewer
	}
}

void VideoPipeline::encode_and_push(bool force_keyframe) {
	int w = source_->width() & ~1;
	int h = source_->height() & ~1;
	YuvMatrix matrix;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		matrix = terms_.matrix;
		out_width_ = w;
		out_height_ = h;
		out_rect_ = source_->output_rect();
	}
	uint32_t bitrate = bitrate_bps_;
	if (!encoder_.is_open() || encoder_.width() != w || encoder_.height() != h) {
		if (!encoder_.open(w, h, encode_fps(config_.fps, w, h), bitrate, matrix)) {
			return;
		}
		applied_bitrate_ = bitrate;
		force_keyframe = true;
	} else if (bitrate != applied_bitrate_) {
		encoder_.set_bitrate(bitrate);
		applied_bitrate_ = bitrate;
	}
	// What was repainted since the last frame, whether or not it's used: it
	// mustn't run on into the next.
	bool damage_known = source_->take_damage(&damage_);
	if (refine_) {
		if (!refiner_.is_open() || refiner_.width() != (uint32_t)w || refiner_.height() != (uint32_t)h) {
			// A new viewer or a new size: a new grid, and a reset.
			refiner_.open((uint32_t)w, (uint32_t)h, Refiner::policy_for(network_profile_), bitrate);
		}
		refiner_.set_bitrate(bitrate);
		CpuTileSource tiles(source_->image(), (uint32_t)w, (uint32_t)h, (uint32_t)source_->stride());
		refiner_.build(tiles, damage_known ? &damage_ : nullptr);
		pump_valid_ = true;
	}
	int64_t capture_us = (int64_t)gdp::monotonic_us();
	bool keyframe = false;
	if (!encoder_.encode(source_->image(), source_->stride(), force_keyframe, &encoded_, &keyframe)) {
		refiner_.drop();
		encoder_.close();
		return;
	}
	if (encoded_.empty()) {
		refiner_.drop();
		return;
	}
	PipelineEvent ev;
	ev.kind = PipelineEvent::Kind::kVideo;
	ev.seq = next_seq_++;
	if (!refine_) {
		ev.data = encoded_;
	} else if (!refiner_.wrap(encoded_.data(), encoded_.size(), ev.seq, &ev.data)) {
		return;
	}
	ev.keyframe = keyframe;
	ev.capture_us = capture_us;
	ev.width = w;
	ev.height = h;
	push(std::move(ev));
}

void VideoPipeline::pump_refinement() {
	PipelineEvent ev;
	ev.kind = PipelineEvent::Kind::kVideo;
	ev.seq = next_seq_;
	CpuTileSource tiles(source_->image(), refiner_.width(), refiner_.height(), (uint32_t)source_->stride());
	if (!refiner_.pump(tiles, ev.seq, &ev.data)) {
		return;
	}
	next_seq_++;
	ev.layer_only = true;
	ev.capture_us = (int64_t)gdp::monotonic_us();
	ev.width = (int)refiner_.width();
	ev.height = (int)refiner_.height();
	push(std::move(ev));
}

void VideoPipeline::run() {
	int64_t next_due_us = 0;
	bool dirty = false;

	while (running_) {
		bool activated = false;
		ViewerTerms terms;
		{
			std::unique_lock<std::mutex> lock(mutex_);
			wake_.wait(lock, [&] { return !running_ || active_; });
			if (!running_) {
				break;
			}
			activated = activated_;
			activated_ = false;
			terms = terms_;
		}

		// The viewer's frame rate: the encoder reopens at it, with a keyframe.
		if (int fps = fps_requested_.load(); fps > 0 && fps != config_.fps) {
			config_.fps = fps;
			encoder_.close();
		}
		if (activated) {
			// A new viewer: its own refinement, started over at its first
			// frame.
			refine_ = terms.refine;
			network_profile_ = terms.network_profile;
			refiner_ = Refiner{};
			refresh_requested_ = false;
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
		apply_refine_requests();

		int64_t now = (int64_t)gdp::monotonic_us();
		bool encode_wanted = dirty || keyframe_requested_ || refresh_requested_;
		int wait_ms = encode_wanted ? (int)std::max<int64_t>(0, (next_due_us - now) / 1000) : 50;
		if (std::string(source_->name()) == "gdi") {
			// GDI is polled: once per frame interval.
			wait_ms = (int)std::max<int64_t>(1, (next_due_us - now) / 1000);
		}
		bool pump_wanted = refine_ && pump_valid_ && !encode_wanted && refiner_.has_pending_work();
		if (pump_wanted) {
			wait_ms = std::min(wait_ms, (int)std::max<int64_t>(0, (next_pump_us_ - now) / 1000));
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
			forget_pump_frame(); // until it's encoded
		}

		now = (int64_t)gdp::monotonic_us();
		const int64_t interval_us = 1'000'000 / encode_fps(config_.fps, source_->width(), source_->height());
		bool want_keyframe = keyframe_requested_;
		bool due = (dirty || want_keyframe || refresh_requested_) && source_->has_image() && now >= next_due_us;
		if (due && !send_allowed_) {
			// The send backlog is past the profile's limit: skip the frame,
			// keyframe or not, rather than queue it behind the backlog, and
			// look again shortly. What changed meanwhile goes in the frame
			// encoded once it drains (the damage accumulates).
			if (now >= next_skip_count_us_) {
				frames_skipped_++;
				next_skip_count_us_ = now + interval_us;
			}
			next_due_us = now + kGatePollUs;
		} else if (due) {
			keyframe_requested_ = false;
			refresh_requested_ = false;
			encode_and_push(want_keyframe);
			dirty = false;
			next_due_us = now + interval_us;
			next_pump_us_ = now + kPumpIntervalUs;
		} else if (refine_ && pump_valid_ && !dirty && now >= next_pump_us_ && refiner_.has_pending_work() &&
				   send_allowed_) {
			// Still: nothing to encode, but tiles are settling -- not into a
			// backed-up send queue, though.
			pump_refinement();
			next_pump_us_ = now + kPumpIntervalUs;
		}
	}
	encoder_.close();
}

} // namespace shade
