// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The software H.264 encoder: x264 tuned for latency (no B-frames, no
// lookahead, sliced threads), one access unit out per frame in, as an
// Annex B byte stream with SPS and PPS before every IDR (gdp-spec.md §9.4).
// What every host can do without a GPU, and what this one does until the
// hardware encoders land.
#pragma once

#include "session/encode/color_convert.hpp"

#include <cstdint>
#include <vector>

struct x264_t;

namespace shade {

class X264Encoder {
public:
	X264Encoder() = default;
	~X264Encoder();
	X264Encoder(const X264Encoder &) = delete;
	X264Encoder &operator=(const X264Encoder &) = delete;

	// `width` and `height` must be even.
	bool open(int width, int height, int fps, uint32_t bitrate_bps, YuvMatrix matrix);
	void close();
	bool is_open() const { return enc_ != nullptr; }
	int width() const { return width_; }
	int height() const { return height_; }
	int fps() const { return fps_; }
	YuvMatrix matrix() const { return matrix_; }

	// Changes the target bitrate of the open encoder, from the next frame.
	void set_bitrate(uint32_t bitrate_bps);

	// Encodes one I420 frame of the open size, tightly packed (bgra_to_i420
	// with strides of width and width / 2), converted with the open matrix.
	// `*out` is replaced with the access unit; `*keyframe` says whether it
	// is an IDR. False on an encoder error. x264 may produce nothing for a
	// frame, which never happens with this tuning but is reported as
	// success with `out` empty.
	bool encode(const uint8_t *i420, bool force_keyframe, std::vector<uint8_t> *out, bool *keyframe);

private:
	x264_t *enc_ = nullptr;
	int width_ = 0;
	int height_ = 0;
	int fps_ = 60;
	YuvMatrix matrix_ = YuvMatrix::Bt601;
	int64_t pts_ = 0;
};

} // namespace shade
