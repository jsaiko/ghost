// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// BGRA to I420 (session/encode/color_convert.*): the SIMD rows, the scalar
// tail and the threaded split all give the bytes of the plain formula.

#include "session/encode/color_convert.hpp"

#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const char *what, int width, int height, shade::YuvMatrix matrix) {
	if (!ok) {
		fprintf(stderr, "FAIL: %s at %dx%d, %s\n", what, width, height,
			matrix == shade::YuvMatrix::Bt709 ? "BT.709" : "BT.601");
		failures++;
	}
}

int clamp8(int x) {
	return x < 0 ? 0 : (x > 255 ? 255 : x);
}

// The conversion, one pixel at a time, as color_convert.hpp states it.
void reference(const std::vector<uint8_t> &bgra, int stride, int width, int height, shade::YuvMatrix matrix,
	std::vector<uint8_t> *y, std::vector<uint8_t> *u, std::vector<uint8_t> *v) {
	const bool bt709 = matrix == shade::YuvMatrix::Bt709;
	const int yr = bt709 ? 47 : 66, yg = bt709 ? 157 : 129, yb = bt709 ? 16 : 25;
	const int ur = bt709 ? -26 : -38, ug = bt709 ? -87 : -74, ub = 112;
	const int vr = 112, vg = bt709 ? -102 : -94, vb = bt709 ? -10 : -18;
	y->assign((size_t)width * height, 0);
	u->assign((size_t)(width / 2) * (height / 2), 0);
	v->assign(u->size(), 0);
	auto px = [&](int x, int row, int ch) { return (int)bgra[(size_t)row * stride + 4 * x + ch]; };
	for (int row = 0; row < height; ++row) {
		for (int x = 0; x < width; ++x) {
			(*y)[(size_t)row * width + x] =
				(uint8_t)(((yr * px(x, row, 2) + yg * px(x, row, 1) + yb * px(x, row, 0) + 128) >> 8) + 16);
		}
	}
	for (int row = 0; row < height; row += 2) {
		for (int x = 0; x < width; x += 2) {
			int avg[3];
			for (int ch = 0; ch < 3; ++ch) {
				avg[ch] = (px(x, row, ch) + px(x + 1, row, ch) + px(x, row + 1, ch) + px(x + 1, row + 1, ch) + 2) >> 2;
			}
			size_t i = (size_t)(row / 2) * (width / 2) + x / 2;
			(*u)[i] = (uint8_t)clamp8(((ur * avg[2] + ug * avg[1] + ub * avg[0] + 128) >> 8) + 128);
			(*v)[i] = (uint8_t)clamp8(((vr * avg[2] + vg * avg[1] + vb * avg[0] + 128) >> 8) + 128);
		}
	}
}

void run(int width, int height, int stride_pad, shade::YuvMatrix matrix, std::mt19937 &rng) {
	int stride = width * 4 + stride_pad;
	std::vector<uint8_t> bgra((size_t)stride * height);
	for (uint8_t &b : bgra) {
		b = (uint8_t)rng();
	}
	// Saturated corners as well as noise: the extremes clamp.
	for (int i = 0; i < 16 && i < width; ++i) {
		bgra[4 * i + 0] = bgra[4 * i + 1] = bgra[4 * i + 2] = (uint8_t)(i & 1 ? 255 : 0);
		bgra[stride + 4 * i + 2] = 255;
		bgra[stride + 4 * i + 0] = bgra[stride + 4 * i + 1] = 0;
	}
	std::vector<uint8_t> ry, ru, rv;
	reference(bgra, stride, width, height, matrix, &ry, &ru, &rv);
	std::vector<uint8_t> y((size_t)width * height), u((size_t)(width / 2) * (height / 2)), v(u.size());
	shade::bgra_to_i420(bgra.data(), stride, width, height, matrix, y.data(), width, u.data(), width / 2, v.data(),
		width / 2);
	check(y == ry, "luma differs", width, height, matrix);
	check(u == ru, "Cb differs", width, height, matrix);
	check(v == rv, "Cr differs", width, height, matrix);
}

} // namespace

int main() {
	std::mt19937 rng(42);
	const struct {
		int width, height, stride_pad;
	} sizes[] = {
		{2, 2, 0},       // the scalar tail alone
		{8, 2, 0},       // one SIMD step
		{14, 6, 12},     // SIMD and a tail, padded rows
		{30, 4, 0},
		{1920, 1080, 0}, // threaded
		{3840, 2160, 64},
		{1366, 768, 8},
	};
	for (const auto &s : sizes) {
		run(s.width, s.height, s.stride_pad, shade::YuvMatrix::Bt601, rng);
		run(s.width, s.height, s.stride_pad, shade::YuvMatrix::Bt709, rng);
	}
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	printf("ok\n");
	return 0;
}
