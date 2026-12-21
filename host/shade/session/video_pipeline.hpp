// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Capture and encode, on threads of their own so the network loop never
// waits on either. While a viewer is attached it captures the output,
// encodes a frame whenever the desktop changed (at most the frame rate),
// and queues encoded frames and pointer updates for the network thread,
// which sends them. With no viewer it captures nothing.
//
// The pipeline thread captures a frame and converts it to I420 while the
// encoder thread runs x264 on the one before, so a frame costs the longer
// of the two rather than their sum. One frame is in the encoder at most:
// the next is handed over once it's done.
//
// With lossless refinement (refine/refiner.hpp) every frame's access unit
// goes out in the refinement container with that frame's tile layer, and
// while the desktop is still and tiles are still settling, an idle pump
// sends layer-only payloads every kPumpIntervalUs.
#pragma once

#include "session/capture/frame_source.hpp"
#include "session/encode/x264_encoder.hpp"
#include "session/refine/refiner.hpp"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace shade {

struct PipelineEvent {
	enum class Kind {
		kVideo,          // one encoded frame
		kCursorShape,    // the pointer's image changed (0x0 = hidden)
		kCursorPosition, // where the pointer is, 0..1 over the output
	};
	Kind kind = Kind::kVideo;

	// kVideo: one payload, numbered for loss repair (VideoPipeline::frames_lost).
	// With refinement, a container (gdp-spec.md §9.5), and `layer_only`
	// when it carries no video.
	std::vector<uint8_t> data;
	uint64_t seq = 0;
	bool layer_only = false;
	bool keyframe = false;
	int64_t capture_us = 0; // gdp::monotonic_us()
	int width = 0;          // the picture's size; a change means a new mode
	int height = 0;

	// kCursorShape
	CursorImage cursor;

	// kCursorPosition
	double x = 0;
	double y = 0;
};

class VideoPipeline {
public:
	struct Config {
		int fps = 60;
		uint32_t bitrate_bps = 20'000'000;
		bool force_gdi = false; // skip Desktop Duplication
	};

	VideoPipeline() = default;
	~VideoPipeline();

	// Opens a capture source (to learn the output's size) and starts the
	// thread. False if no source opens at all.
	bool start(const Config &config, std::string *error);
	void stop();

	// What a viewer was accepted with.
	struct ViewerTerms {
		YuvMatrix matrix = YuvMatrix::Bt601;
		bool refine = false;     // "refine" in effect: every payload a container
		int network_profile = 0; // gdp::session::NetworkProfile, for refinement's policy
	};

	// A viewer attached (the first frame is then a keyframe, and the current
	// pointer shape is queued) or left.
	void set_active(bool active, const ViewerTerms &terms = {});
	void request_keyframe() { keyframe_requested_ = true; }
	void set_bitrate(uint32_t bitrate_bps) { bitrate_bps_ = bitrate_bps; }
	// The frame rate to encode at (gdp-spec.md §6.2), from the next frame;
	// a change reopens the encoder, so the first frame at it is a keyframe.
	void set_fps(int fps) { fps_requested_ = fps; }
	// Rate control's frame gate (SessionServer::video_gate_open): closed,
	// a frame due is skipped rather than queued behind the backlog, and
	// encoded once it opens, with everything that changed meanwhile.
	void set_send_allowed(bool allowed) { send_allowed_ = allowed; }
	// The frames skipped for the gate since the last call.
	uint32_t take_frames_skipped() { return frames_skipped_.exchange(0); }
	// The profile rate control runs on now, for refinement's policy.
	void set_network_profile(int network_profile);
	// The viewer's RefinePause (gdp-spec.md §7.8).
	void set_refine_paused(bool paused);
	// Payloads (PipelineEvent::seq) the viewer reports lost; `unknown`, a
	// lost one whose seq isn't known any more. Their refinement layers are
	// redone.
	void frames_lost(const std::vector<uint64_t> &seqs, bool unknown);

	// The size frames will have: the output's, cropped to even (4:2:0).
	void output_size(int *width, int *height) const;
	RECT output_rect() const;
	std::string source_name() const;

	// Signalled whenever events are queued; the network loop waits on it.
	HANDLE event_handle() const { return event_; }
	bool pop(PipelineEvent *out);

private:
	void run();
	bool open_source(std::string *error);
	// Fallen back to GDI, tries Desktop Duplication again: it was only
	// unavailable for a moment (a desktop switch, a display not there yet).
	void retry_duplication();
	// Queues `ev` for the viewer, unless it was made for an earlier one
	// (`epoch`, epoch_ when it was made; 0 the current one).
	void push(PipelineEvent &&ev, uint64_t epoch = 0);
	// Converts the picture and hands it to the encoder thread.
	void encode_and_push(bool force_keyframe);
	// What the encoder thread is handed: one frame, converted.
	struct EncodeJob {
		std::vector<uint8_t> i420; // tightly packed
		int width = 0;
		int height = 0;
		int fps = 60;
		YuvMatrix matrix = YuvMatrix::Bt601;
		uint32_t bitrate_bps = 0;
		bool force_keyframe = false;
		bool refine = false;
		int64_t capture_us = 0;
		uint64_t epoch = 0;
	};
	void encode_thread();
	// Encodes `job`, wraps it with the refiner's layer and queues it.
	void encode_job(const EncodeJob &job);
	// Waits until the encoder thread has queued the frame it was handed.
	void wait_encoder_idle();
	// Waits until the pipeline has built the layer of the frame handed.
	void wait_layer_built();
	bool encoder_idle();
	// Applies the network thread's pause and loss requests to refiner_.
	void apply_refine_requests();
	// An idle-pump tick: the tiles now due, as a layer-only payload.
	void pump_refinement();
	// The source's picture no longer is (or may not be) the frame last
	// encoded, which the idle pump must be handed.
	void forget_pump_frame() { pump_valid_ = false; }

	Config config_;
	std::unique_ptr<FrameSource> source_;
	// Encoder thread only.
	X264Encoder encoder_;
	uint32_t applied_bitrate_ = 0;
	std::vector<uint8_t> encoded_;
	// The pipeline thread builds a frame's layer, the encoder thread wraps
	// it; refine_mutex_ guards both, and the pipeline builds the next only
	// once the encoder is idle, so each layer goes out with its own frame.
	std::mutex refine_mutex_;
	Refiner refiner_;
	uint64_t next_seq_ = 0;
	// Pipeline thread only, but for refine_, which it changes only while
	// the encoder is idle.
	bool refine_ = false;
	int network_profile_ = 0;
	uint64_t run_epoch_ = 0; // epoch_ as the pipeline last read it
	// source_'s picture is exactly the frame last encoded, at refiner_'s size.
	bool pump_valid_ = false;
	int64_t next_pump_us_ = 0;
	// Encode the picture again, unchanged: a pause switch rides on it.
	bool refresh_requested_ = false;
	std::vector<DamageRect> damage_;
	std::thread thread_;
	std::atomic<bool> running_{false};
	std::atomic<bool> keyframe_requested_{false};
	std::atomic<uint32_t> bitrate_bps_{0};
	std::atomic<int> fps_requested_{0}; // 0: Config::fps
	std::atomic<bool> send_allowed_{true};
	std::atomic<uint32_t> frames_skipped_{0};
	// Pipeline thread only: when a frame skipped for the gate next counts
	// (once per frame interval, as a frame the screen would have sent).
	int64_t next_skip_count_us_ = 0;
	int64_t last_duplication_try_us_ = 0;

	// Guarded by mutex_.
	mutable std::mutex mutex_;
	std::condition_variable wake_;
	bool active_ = false;
	bool activated_ = false; // set_active(true) not yet acted on
	uint64_t epoch_ = 1;      // which viewer: one more with every set_active()
	ViewerTerms terms_;
	// Refinement requests from the network thread, for the pipeline's.
	int pause_request_ = -1; // -1 none, else the paused state asked for
	int profile_request_ = -1; // -1 none, else a new network profile
	std::vector<uint64_t> lost_seqs_;
	bool lost_unknown_ = false;
	std::deque<PipelineEvent> queue_;
	int out_width_ = 0;
	int out_height_ = 0;
	RECT out_rect_{};
	std::string source_name_ = "none";

	HANDLE event_ = nullptr;

	// The encoder thread and its hand-over, guarded by encode_mutex_. The
	// pipeline converts into jobs_[next_job_] while the encoder may still
	// read the other.
	std::thread encode_thread_;
	std::mutex encode_mutex_;
	std::condition_variable encode_wake_;
	std::condition_variable encode_done_;
	EncodeJob jobs_[2];
	int next_job_ = 0;           // pipeline thread only
	EncodeJob *handed_ = nullptr; // a job not yet taken
	bool encoding_ = false;       // a job handed over and not yet queued
	bool layer_pending_ = false;  // its refinement layer not yet built
	std::condition_variable layer_built_;
	bool encode_stop_ = false;

	// Where a frame's time goes, logged every kStatsIntervalUs while a
	// viewer is attached: totals since the last line.
	struct Stats {
		uint32_t images = 0;   // new pictures captured
		uint32_t gated = 0;    // frames due but held back by the gate
		uint32_t handed = 0;   // frames handed to the encoder
		int64_t readback_us = 0;
		int64_t convert_us = 0;
		int64_t wait_us = 0;   // waiting for the encoder to finish the last
		int64_t layer_us = 0;  // building refinement layers, beside x264
	};
	void log_stats(int64_t now_us);
	Stats stats_;              // pipeline thread only
	int64_t stats_since_us_ = 0;
	std::atomic<uint32_t> stat_encoded_{0};
	std::atomic<int64_t> stat_x264_us_{0};
	std::atomic<uint64_t> stat_bytes_{0};
};

} // namespace shade
