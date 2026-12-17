// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Capture and encode, on a thread of their own so the network loop never
// waits on either. While a viewer is attached it captures the output,
// encodes a frame whenever the desktop changed (at most the frame rate),
// and queues encoded frames and pointer updates for the network thread,
// which sends them. With no viewer it captures nothing.
#pragma once

#include "session/capture/frame_source.hpp"
#include "session/encode/x264_encoder.hpp"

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

	// kVideo
	std::vector<uint8_t> data;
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

	// A viewer attached (the first frame is then a keyframe, and the current
	// pointer shape is queued) or left.
	void set_active(bool active, YuvMatrix matrix);
	void request_keyframe() { keyframe_requested_ = true; }
	void set_bitrate(uint32_t bitrate_bps) { bitrate_bps_ = bitrate_bps; }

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
	void push(PipelineEvent &&ev);
	void encode_and_push(bool force_keyframe);

	Config config_;
	std::unique_ptr<FrameSource> source_;
	X264Encoder encoder_;
	std::thread thread_;
	std::atomic<bool> running_{false};
	std::atomic<bool> keyframe_requested_{false};
	std::atomic<uint32_t> bitrate_bps_{0};
	uint32_t applied_bitrate_ = 0;
	int64_t last_duplication_try_us_ = 0;

	// Guarded by mutex_.
	mutable std::mutex mutex_;
	std::condition_variable wake_;
	bool active_ = false;
	bool activated_ = false; // set_active(true) not yet acted on
	YuvMatrix matrix_ = YuvMatrix::Bt601;
	std::deque<PipelineEvent> queue_;
	int out_width_ = 0;
	int out_height_ = 0;
	RECT out_rect_{};
	std::string source_name_ = "none";

	HANDLE event_ = nullptr;
	std::vector<uint8_t> encoded_;
};

} // namespace shade
