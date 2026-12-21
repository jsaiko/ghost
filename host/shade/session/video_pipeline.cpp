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
// How often the pipeline logs where a frame's time goes.
constexpr int64_t kStatsIntervalUs = 5'000'000;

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
	encode_stop_ = false;
	encode_thread_ = std::thread(&VideoPipeline::encode_thread, this);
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
		{
			std::lock_guard<std::mutex> lock(encode_mutex_);
			encode_stop_ = true;
		}
		encode_wake_.notify_all();
		encode_thread_.join();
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
	epoch_++;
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
	if (pause >= 0) {
		// Not between a frame's layer and its wrapping: the pause decides
		// what the next payload carries.
		wait_encoder_idle();
	}
	std::lock_guard<std::mutex> lock(refine_mutex_);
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

void VideoPipeline::push(PipelineEvent &&ev, uint64_t epoch) {
	bool dropped = false;
	uint64_t dropped_seq = 0;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!active_ || (epoch != 0 && epoch != epoch_)) {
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
	// refine_ changes only while the encoder thread is idle.
	if (dropped && refine_) {
		std::lock_guard<std::mutex> lock(refine_mutex_);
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
	int64_t capture_us = (int64_t)gdp::monotonic_us();

	// Converted while the encoder may still be busy with the frame before,
	// into the job it isn't reading.
	EncodeJob &job = jobs_[next_job_];
	next_job_ ^= 1;
	job.i420.resize((size_t)w * h * 3 / 2);
	uint8_t *y = job.i420.data();
	uint8_t *u = y + (size_t)w * h;
	uint8_t *v = u + (size_t)(w / 2) * (h / 2);
	bgra_to_i420(source_->image(), source_->stride(), w, h, matrix, y, w, u, w / 2, v, w / 2);
	stats_.convert_us += (int64_t)gdp::monotonic_us() - capture_us;
	job.width = w;
	job.height = h;
	job.fps = config_.fps;
	job.matrix = matrix;
	job.bitrate_bps = bitrate;
	job.force_keyframe = force_keyframe;
	job.refine = refine_;
	job.capture_us = capture_us;
	job.epoch = run_epoch_;

	// What was repainted since the last frame, whether or not it's used: it
	// mustn't run on into the next.
	bool damage_known = source_->take_damage(&damage_);
	// The frame before must be wrapped before this one's layer is built.
	int64_t wait_start = (int64_t)gdp::monotonic_us();
	wait_encoder_idle();
	stats_.wait_us += (int64_t)gdp::monotonic_us() - wait_start;
	stats_.handed++;
	// x264 starts on the frame now; its layer is built meanwhile, and the
	// encoder thread waits for it only to wrap the access unit.
	{
		std::lock_guard<std::mutex> lock(encode_mutex_);
		handed_ = &job;
		encoding_ = true;
		layer_pending_ = refine_;
	}
	encode_wake_.notify_one();
	if (refine_) {
		int64_t layer_start = (int64_t)gdp::monotonic_us();
		{
			std::lock_guard<std::mutex> lock(refine_mutex_);
			if (!refiner_.is_open() || refiner_.width() != (uint32_t)w || refiner_.height() != (uint32_t)h) {
				// A new viewer or a new size: a new grid, and a reset.
				refiner_.open((uint32_t)w, (uint32_t)h, Refiner::policy_for(network_profile_), bitrate);
			}
			refiner_.set_bitrate(bitrate);
			CpuTileSource tiles(source_->image(), (uint32_t)w, (uint32_t)h, (uint32_t)source_->stride());
			refiner_.build(tiles, damage_known ? &damage_ : nullptr);
		}
		pump_valid_ = true;
		stats_.layer_us += (int64_t)gdp::monotonic_us() - layer_start;
		{
			std::lock_guard<std::mutex> lock(encode_mutex_);
			layer_pending_ = false;
		}
		layer_built_.notify_all();
	}
}

void VideoPipeline::wait_layer_built() {
	std::unique_lock<std::mutex> lock(encode_mutex_);
	layer_built_.wait(lock, [&] { return !layer_pending_; });
}

void VideoPipeline::wait_encoder_idle() {
	std::unique_lock<std::mutex> lock(encode_mutex_);
	encode_done_.wait(lock, [&] { return !encoding_; });
}

bool VideoPipeline::encoder_idle() {
	std::lock_guard<std::mutex> lock(encode_mutex_);
	return !encoding_;
}

void VideoPipeline::encode_thread() {
	for (;;) {
		EncodeJob *job = nullptr;
		{
			std::unique_lock<std::mutex> lock(encode_mutex_);
			encode_wake_.wait(lock, [&] { return encode_stop_ || handed_; });
			if (encode_stop_) {
				break;
			}
			std::swap(job, handed_);
		}
		encode_job(*job);
		{
			std::lock_guard<std::mutex> lock(encode_mutex_);
			encoding_ = false;
		}
		encode_done_.notify_all();
	}
}

void VideoPipeline::encode_job(const EncodeJob &job) {
	auto drop = [&] {
		if (job.refine) {
			wait_layer_built();
			std::lock_guard<std::mutex> lock(refine_mutex_);
			refiner_.drop();
		}
	};
	bool force_keyframe = job.force_keyframe;
	if (!encoder_.is_open() || encoder_.width() != job.width || encoder_.height() != job.height ||
		encoder_.fps() != job.fps || encoder_.matrix() != job.matrix) {
		if (!encoder_.open(job.width, job.height, job.fps, job.bitrate_bps, job.matrix)) {
			drop();
			return;
		}
		applied_bitrate_ = job.bitrate_bps;
		force_keyframe = true;
	} else if (job.bitrate_bps != applied_bitrate_) {
		encoder_.set_bitrate(job.bitrate_bps);
		applied_bitrate_ = job.bitrate_bps;
	}
	bool keyframe = false;
	int64_t start = (int64_t)gdp::monotonic_us();
	bool encoded = encoder_.encode(job.i420.data(), force_keyframe, &encoded_, &keyframe);
	stat_x264_us_ += (int64_t)gdp::monotonic_us() - start;
	stat_encoded_++;
	stat_bytes_ += encoded_.size();
	if (!encoded) {
		drop();
		encoder_.close();
		return;
	}
	if (encoded_.empty()) {
		drop();
		return;
	}
	PipelineEvent ev;
	ev.kind = PipelineEvent::Kind::kVideo;
	if (job.refine) {
		wait_layer_built();
	}
	{
		std::lock_guard<std::mutex> lock(refine_mutex_);
		ev.seq = next_seq_++;
		if (!job.refine) {
			ev.data = encoded_;
		} else if (!refiner_.wrap(encoded_.data(), encoded_.size(), ev.seq, &ev.data)) {
			return;
		}
	}
	ev.keyframe = keyframe;
	ev.capture_us = job.capture_us;
	ev.width = job.width;
	ev.height = job.height;
	push(std::move(ev), job.epoch);
}

void VideoPipeline::pump_refinement() {
	PipelineEvent ev;
	ev.kind = PipelineEvent::Kind::kVideo;
	{
		std::lock_guard<std::mutex> lock(refine_mutex_);
		ev.seq = next_seq_;
		CpuTileSource tiles(source_->image(), refiner_.width(), refiner_.height(), (uint32_t)source_->stride());
		if (!refiner_.pump(tiles, ev.seq, &ev.data)) {
			return;
		}
		next_seq_++;
	}
	ev.layer_only = true;
	ev.capture_us = (int64_t)gdp::monotonic_us();
	ev.width = (int)refiner_.width();
	ev.height = (int)refiner_.height();
	push(std::move(ev));
}

void VideoPipeline::run() {
	int64_t next_due_us = 0;
	int64_t next_poll_us = 0; // GDI only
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
			run_epoch_ = epoch_;
		}

		// The viewer's frame rate: the encoder reopens at it (encode_job),
		// with a keyframe.
		if (int fps = fps_requested_.load(); fps > 0 && fps != config_.fps) {
			config_.fps = fps;
		}
		if (activated) {
			// A new viewer: its own refinement, started over at its first
			// frame. The last viewer's frame, if one is still encoding,
			// isn't queued for it (push's epoch).
			wait_encoder_idle();
			refine_ = terms.refine;
			network_profile_ = terms.network_profile;
			{
				std::lock_guard<std::mutex> lock(refine_mutex_);
				refiner_ = Refiner{};
			}
			refresh_requested_ = false;
		}
		if (activated || !source_) {
			// A fresh source: Desktop Duplication's first frame is the whole
			// desktop, which the new viewer's keyframe needs.
			source_.reset();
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
		const int64_t interval_us = 1'000'000 / std::max(1, config_.fps);
		// Without an image yet there is nothing to encode, however overdue:
		// wait for one, which ends the wait as soon as it's there.
		bool encode_wanted = (dirty || keyframe_requested_ || refresh_requested_) && source_->has_image();
		int wait_ms = encode_wanted ? (int)std::max<int64_t>(0, (next_due_us - now) / 1000) : 50;
		const bool polled = std::string(source_->name()) == "gdi";
		if (polled) {
			// GDI is polled: once per frame interval, whether or not the last
			// poll found anything to encode.
			wait_ms = (int)std::max<int64_t>(1, (next_poll_us - now + 999) / 1000);
			next_poll_us = std::max(next_poll_us, now) + interval_us;
		}
		// The idle pump hands the refiner the frame last built, so not while
		// that one is still being encoded and wrapped.
		auto pump_has_work = [&] {
			if (!refine_ || !pump_valid_ || !encoder_idle()) {
				return false;
			}
			std::lock_guard<std::mutex> lock(refine_mutex_);
			return refiner_.has_pending_work();
		};
		bool pump_wanted = !encode_wanted && pump_has_work();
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
			stats_.images++;
			stats_.readback_us += source_->readback_us();
			dirty = true;
			forget_pump_frame(); // until it's encoded
		}

		now = (int64_t)gdp::monotonic_us();
		bool want_keyframe = keyframe_requested_;
		// The polling already paces GDI; holding it to next_due_us as well
		// would skip a poll's frame whenever the two drift apart.
		bool due = (dirty || want_keyframe || refresh_requested_) && source_->has_image() &&
				   (polled || now >= next_due_us);
		if (due && !send_allowed_) {
			// The send backlog is past the profile's limit: skip the frame,
			// keyframe or not, rather than queue it behind the backlog, and
			// look again shortly. What changed meanwhile goes in the frame
			// encoded once it drains (the damage accumulates).
			stats_.gated++;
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
		} else if (!dirty && now >= next_pump_us_ && send_allowed_ && pump_has_work()) {
			// Still: nothing to encode, but tiles are settling -- not into a
			// backed-up send queue, though.
			pump_refinement();
			next_pump_us_ = now + kPumpIntervalUs;
		}
		log_stats(now);
	}
	wait_encoder_idle();
}

void VideoPipeline::log_stats(int64_t now_us) {
	if (stats_since_us_ == 0) {
		stats_since_us_ = now_us;
		return;
	}
	int64_t span_us = now_us - stats_since_us_;
	if (span_us < kStatsIntervalUs) {
		return;
	}
	uint32_t encoded = stat_encoded_.exchange(0);
	int64_t x264_us = stat_x264_us_.exchange(0);
	uint64_t bytes = stat_bytes_.exchange(0);
	if (stats_.images || encoded) {
		double secs = (double)span_us / 1e6;
		auto avg_ms = [](int64_t total_us, uint32_t n) { return n ? (double)total_us / n / 1000.0 : 0.0; };
		SHADE_LOG_INFO("video: %.1f captured/s, %.1f encoded/s (%.1f Mbit/s), %u gated; per frame: readback "
					   "%.1f ms, convert %.1f ms, layer %.1f ms, waiting on x264 %.1f ms, x264 %.1f ms",
			stats_.images / secs, encoded / secs, (double)bytes * 8 / secs / 1e6, stats_.gated,
			avg_ms(stats_.readback_us, stats_.images), avg_ms(stats_.convert_us, stats_.handed),
			avg_ms(stats_.layer_us, stats_.handed), avg_ms(stats_.wait_us, stats_.handed), avg_ms(x264_us, encoded));
	}
	stats_ = Stats{};
	stats_since_us_ = now_us;
}

} // namespace shade
