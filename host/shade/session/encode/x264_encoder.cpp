// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/encode/x264_encoder.hpp"

#include "common/log.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <thread>

extern "C" {
#include <x264.h>
}

namespace shade {

namespace {

// The VBV buffer, in frames' worth of the target rate: small enough that a
// keyframe can't queue up much more than a frame interval of data behind
// it, large enough that it isn't starved of bits.
constexpr int kVbvFrames = 2;

void apply_rate(x264_param_t *p, uint32_t bitrate_bps, int fps) {
	int kbps = (int)(bitrate_bps / 1000);
	if (kbps < 100) {
		kbps = 100;
	}
	p->rc.i_rc_method = X264_RC_ABR;
	p->rc.i_bitrate = kbps;
	p->rc.i_vbv_max_bitrate = kbps;
	p->rc.i_vbv_buffer_size = kbps * kVbvFrames / (fps > 0 ? fps : 60) + 1;
}

} // namespace

X264Encoder::~X264Encoder() {
	close();
}

bool X264Encoder::open(int width, int height, int fps, uint32_t bitrate_bps, YuvMatrix matrix) {
	close();
	if (width <= 0 || height <= 0 || (width & 1) || (height & 1)) {
		SHADE_LOG_ERROR("x264: unusable size %dx%d", width, height);
		return false;
	}
	x264_param_t p;
	if (x264_param_default_preset(&p, "superfast", "zerolatency") < 0) {
		SHADE_LOG_ERROR("x264: cannot load the preset");
		return false;
	}
	p.i_width = width;
	p.i_height = height;
	p.i_csp = X264_CSP_I420;
	p.i_fps_num = (uint32_t)fps;
	p.i_fps_den = 1;
	p.i_timebase_num = 1;
	p.i_timebase_den = (uint32_t)fps;
	p.b_vfr_input = 0;
	// Keyframes only on demand: the host repairs loss with one, so a
	// periodic one would only cost bandwidth.
	p.i_keyint_max = X264_KEYINT_MAX_INFINITE;
	p.b_repeat_headers = 1;
	p.b_annexb = 1;
	p.i_log_level = X264_LOG_WARNING;
	// Sliced threads, a slice each: a frame takes as long as its slowest
	// slice, and on a desktop the change is often in a few of them (a
	// window dragged, text scrolled) while the rest are skipped at once.
	// Twice as many slices as cores spreads that over more of them; each
	// keeps at least 8 macroblock rows, as a slice edge costs prediction.
	unsigned hw = std::max(1u, std::thread::hardware_concurrency());
	p.i_threads = std::clamp((int)hw * 2, 1, std::max(1, height / 16 / 8));
	// Studio range, BT.709 primaries and sRGB transfer, with the matrix the
	// session runs (gdp-spec.md §7.3), stated in the VUI for decoders that
	// read it.
	p.vui.b_fullrange = 0;
	p.vui.i_colorprim = 1;   // BT.709
	p.vui.i_transfer = 13;   // IEC 61966-2-1 (sRGB)
	p.vui.i_colmatrix = matrix == YuvMatrix::Bt709 ? 1 : 6; // BT.709 or SMPTE 170M (BT.601)
	apply_rate(&p, bitrate_bps, fps);
	if (x264_param_apply_profile(&p, "high") < 0) {
		SHADE_LOG_ERROR("x264: cannot apply the high profile");
		return false;
	}
	enc_ = x264_encoder_open(&p);
	if (!enc_) {
		SHADE_LOG_ERROR("x264: cannot open the encoder at %dx%d", width, height);
		return false;
	}
	width_ = width;
	height_ = height;
	fps_ = fps;
	matrix_ = matrix;
	pts_ = 0;
	x264_param_t used;
	x264_encoder_parameters(enc_, &used);
	SHADE_LOG_INFO("x264: %dx%d at %d fps, %u kbit/s, %s, %d %s threads", width, height, fps, bitrate_bps / 1000,
		matrix == YuvMatrix::Bt709 ? "BT.709" : "BT.601", used.i_threads, used.b_sliced_threads ? "slice" : "frame");
	return true;
}

void X264Encoder::close() {
	if (enc_) {
		x264_encoder_close(enc_);
		enc_ = nullptr;
	}
}

void X264Encoder::set_bitrate(uint32_t bitrate_bps) {
	if (!enc_) {
		return;
	}
	x264_param_t p;
	x264_encoder_parameters(enc_, &p);
	apply_rate(&p, bitrate_bps, fps_);
	if (x264_encoder_reconfig(enc_, &p) < 0) {
		SHADE_LOG_ERROR("x264: cannot change the bitrate to %u kbit/s", bitrate_bps / 1000);
	}
}

bool X264Encoder::encode(const uint8_t *i420, bool force_keyframe, std::vector<uint8_t> *out, bool *keyframe) {
	out->clear();
	*keyframe = false;
	if (!enc_) {
		return false;
	}
	// x264 only reads the input picture.
	uint8_t *y = const_cast<uint8_t *>(i420);
	uint8_t *u = y + (size_t)width_ * height_;
	uint8_t *v = u + (size_t)(width_ / 2) * (height_ / 2);

	x264_picture_t in;
	x264_picture_init(&in);
	in.img.i_csp = X264_CSP_I420;
	in.img.i_plane = 3;
	in.img.plane[0] = y;
	in.img.plane[1] = u;
	in.img.plane[2] = v;
	in.img.i_stride[0] = width_;
	in.img.i_stride[1] = width_ / 2;
	in.img.i_stride[2] = width_ / 2;
	in.i_type = force_keyframe ? X264_TYPE_IDR : X264_TYPE_AUTO;
	in.i_pts = pts_++;

	x264_picture_t pic_out;
	x264_nal_t *nals = nullptr;
	int nal_count = 0;
	int size = x264_encoder_encode(enc_, &nals, &nal_count, &in, &pic_out);
	if (size < 0) {
		SHADE_LOG_ERROR("x264: encode failed");
		return false;
	}
	if (size == 0) {
		return true;
	}
	// With b_annexb the NALs carry their start codes and lie back to back
	// in one buffer.
	out->assign(nals[0].p_payload, nals[0].p_payload + size);
	*keyframe = pic_out.b_keyframe != 0;
	return true;
}

} // namespace shade
