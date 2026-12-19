// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/encode/color_convert.hpp"

#include <algorithm>
#include <thread>
#include <vector>

namespace shade {

namespace {

// 8.8 fixed-point coefficients for limited-range YCbCr from 8-bit RGB:
// Y = 16 + (yr*R + yg*G + yb*B) / 256, Cb/Cr = 128 + (...) / 256.
struct Coefficients {
	int yr, yg, yb;
	int ur, ug, ub;
	int vr, vg, vb;
};

constexpr Coefficients kBt601{66, 129, 25, -38, -74, 112, 112, -94, -18};
constexpr Coefficients kBt709{47, 157, 16, -26, -87, 112, 112, -102, -10};

inline uint8_t clamp8(int x) {
	return (uint8_t)(x < 0 ? 0 : (x > 255 ? 255 : x));
}

// Converts row pairs [pair_begin, pair_end).
void convert_rows(const uint8_t *bgra, int bgra_stride, int width, const Coefficients &c, uint8_t *y,
	int y_stride, uint8_t *u, int u_stride, uint8_t *v, int v_stride, int pair_begin, int pair_end) {
	for (int pair = pair_begin; pair < pair_end; ++pair) {
		const uint8_t *row0 = bgra + (size_t)(2 * pair) * bgra_stride;
		const uint8_t *row1 = row0 + bgra_stride;
		uint8_t *y0 = y + (size_t)(2 * pair) * y_stride;
		uint8_t *y1 = y0 + y_stride;
		uint8_t *urow = u + (size_t)pair * u_stride;
		uint8_t *vrow = v + (size_t)pair * v_stride;
		for (int x = 0; x < width; x += 2) {
			const uint8_t *p00 = row0 + 4 * x;
			const uint8_t *p01 = p00 + 4;
			const uint8_t *p10 = row1 + 4 * x;
			const uint8_t *p11 = p10 + 4;
			y0[x] = (uint8_t)(((c.yr * p00[2] + c.yg * p00[1] + c.yb * p00[0] + 128) >> 8) + 16);
			y0[x + 1] = (uint8_t)(((c.yr * p01[2] + c.yg * p01[1] + c.yb * p01[0] + 128) >> 8) + 16);
			y1[x] = (uint8_t)(((c.yr * p10[2] + c.yg * p10[1] + c.yb * p10[0] + 128) >> 8) + 16);
			y1[x + 1] = (uint8_t)(((c.yr * p11[2] + c.yg * p11[1] + c.yb * p11[0] + 128) >> 8) + 16);
			int r = (p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2;
			int g = (p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2;
			int b = (p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2;
			urow[x / 2] = clamp8(((c.ur * r + c.ug * g + c.ub * b + 128) >> 8) + 128);
			vrow[x / 2] = clamp8(((c.vr * r + c.vg * g + c.vb * b + 128) >> 8) + 128);
		}
	}
}

} // namespace

void bgra_to_i420(const uint8_t *bgra, int bgra_stride, int width, int height, YuvMatrix matrix, uint8_t *y,
	int y_stride, uint8_t *u, int u_stride, uint8_t *v, int v_stride) {
	const Coefficients &c = matrix == YuvMatrix::Bt709 ? kBt709 : kBt601;
	int pairs = height / 2;
	// A thread per ~270 row pairs (a 1080p frame in four), at most eight.
	unsigned hw = std::max(1u, std::thread::hardware_concurrency());
	int threads = std::clamp(pairs / 135, 1, (int)std::min(hw, 8u));
	if (threads == 1) {
		convert_rows(bgra, bgra_stride, width, c, y, y_stride, u, u_stride, v, v_stride, 0, pairs);
		return;
	}
	std::vector<std::thread> workers;
	workers.reserve((size_t)threads - 1);
	int per = (pairs + threads - 1) / threads;
	for (int t = 1; t < threads; ++t) {
		int begin = t * per;
		int end = std::min(pairs, begin + per);
		if (begin >= end) {
			break;
		}
		workers.emplace_back(convert_rows, bgra, bgra_stride, width, std::cref(c), y, y_stride, u, u_stride, v,
			v_stride, begin, end);
	}
	convert_rows(bgra, bgra_stride, width, c, y, y_stride, u, u_stride, v, v_stride, 0, std::min(pairs, per));
	for (std::thread &w : workers) {
		w.join();
	}
}

} // namespace shade
