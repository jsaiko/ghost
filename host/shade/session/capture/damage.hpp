// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Which part of a frame the desktop repainted: Desktop Duplication's dirty
// and move rects. Lossless refinement reads it as activity
// (refine/tile_tracker.hpp).
#pragma once

#include <cstdint>

namespace shade {

// In frame pixels.
struct DamageRect {
	int32_t x = 0;
	int32_t y = 0;
	int32_t width = 0;
	int32_t height = 0;
};

} // namespace shade
