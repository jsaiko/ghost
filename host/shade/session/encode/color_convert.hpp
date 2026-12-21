// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// BGRA (what Windows captures) to I420 at studio range, the 4:2:0 layout
// the software encoder takes (gdp-spec.md §7.3). Chroma is taken from the
// average of each 2x2 block.
#pragma once

#include <cstdint>

namespace shade {

enum class YuvMatrix {
	Bt601, // the block codecs' default, for a client without "color"
	Bt709, // with "color" in effect
};

// `width` and `height` must be even. Eight pixels at a time with SSSE3,
// and rows in parallel over a few threads kept for it: at 4K a single
// scalar thread spends tens of milliseconds here.
void bgra_to_i420(const uint8_t *bgra, int bgra_stride, int width, int height, YuvMatrix matrix, uint8_t *y,
	int y_stride, uint8_t *u, int u_stride, uint8_t *v, int v_stride);

} // namespace shade
