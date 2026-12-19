// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Where lossless refinement's tile tracker (tile_tracker.hpp) reads a
// frame: a hash per tile, every real frame, and the pixels of the few
// rects it sends. Those are all it ever reads, so the frame needn't be in
// host memory: a hardware encoder's session could hash the captured
// texture with a compute shader and copy back only the rects that go out,
// with no full readback. CpuTileSource, the frame in host memory, is the
// one there is today (x264 needs the whole frame read back anyway). Every
// source must hash with hash_tile()'s definition, bit for bit, so a session
// that moves between two sees no change that isn't one.
#pragma once

#include "gdp/refine.hpp"

#include <cstdint>
#include <vector>

namespace shade {

// FNV-1a over a tile's rows of BGRA pixels, four interleaved lanes so the
// multiplies overlap. Not cryptographic: a collision costs one stale tile
// until that region changes again.
uint64_t hash_tile(const uint8_t *data, uint32_t stride, uint32_t x, uint32_t y, uint32_t w, uint32_t h);

class TileSource {
public:
	virtual ~TileSource() = default;

	virtual uint32_t width() const = 0;
	virtual uint32_t height() const = 0;

	// hash_tile() of every `tile_size` tile into `out`, row-major (edge
	// tiles clipped to the frame). False if the frame couldn't be read.
	virtual bool hash_tiles(uint32_t tile_size, uint64_t *out) = 0;

	// Appends each rect's pixels, in order, row-major and tightly packed in
	// the wire's BGR8 (gdp::RefineLayer::tile_pixels). False if they
	// couldn't be read; `out` is unusable then.
	virtual bool append_rects(const std::vector<gdp::RefineRect> &rects, std::vector<uint8_t> *out) = 0;
};

// A BGRA frame in host memory, read in place: `data` must outlive the
// calls. Never fails.
class CpuTileSource final : public TileSource {
public:
	CpuTileSource(const uint8_t *data, uint32_t width, uint32_t height, uint32_t stride)
		: data_(data), width_(width), height_(height), stride_(stride) {}

	uint32_t width() const override { return width_; }
	uint32_t height() const override { return height_; }
	bool hash_tiles(uint32_t tile_size, uint64_t *out) override;
	bool append_rects(const std::vector<gdp::RefineRect> &rects, std::vector<uint8_t> *out) override;

private:
	const uint8_t *data_;
	uint32_t width_;
	uint32_t height_;
	uint32_t stride_;
};

} // namespace shade
