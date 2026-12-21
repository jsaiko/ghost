// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Decides, frame by frame, which parts of the screen lossless refinement
// (gdp-spec.md §7.8, gdp/refine.hpp) sends exactly and which parts the
// client must stop showing exactly.
//
// The frame is cut into 16 px tiles, H.264's macroblock. Every real frame
// hashes every tile. A tile whose hash moved is *moving*: if the client
// holds it losslessly it gets a clear, and the video alone carries it. A
// tile inactive for the settle time (wall-clock, not a count of frames:
// frames come only when something changes, and the idle pump adds ticks
// between them) has *settled*: it is sent once, exactly, and then costs
// nothing until it changes. So a still desktop converges to bit-exact
// while dragging, scrolling and video stay on the lossy path.
//
// Damage (Desktop Duplication's dirty and move rects) marks a tile active
// even when its bytes came out the same, and never decides a clear: a
// playing video's skip blocks are byte-identical for hundreds of
// milliseconds and would otherwise settle and then drop back to lossy,
// but its window is repainted every frame. The hash alone decides what
// changed, so damage that misses a change can't leave stale exact pixels;
// at worst a tile settles a little early. With no damage (GDI) the hash
// alone decides both. (docs/adr/0007-refinement-damage-is-activity.md.)
//
// The frame is read only through a TileSource (tile_source.hpp), so it
// may be in host memory or, one day, still on the GPU.
//
// What the tracker believes the client holds is only as good as the
// delivery of its layers: a layer that never reached the client goes back
// through repair(), which redoes exactly what it did.
#pragma once

#include "gdp/refine.hpp"
#include "session/capture/damage.hpp"
#include "session/refine/tile_source.hpp"

#include <cstdint>
#include <utility>
#include <vector>

namespace shade {

struct TileTrackerConfig {
	uint32_t tile_size = 16;
	// How long a tile must stay inactive before it is sent losslessly:
	// about twice a 24 fps video's frame hold, so the jitter of a busy
	// desktop doesn't let a video's tiles settle between frames.
	int64_t settle_us = 80'000;
	// Most raw (pre-Zstd) tile bytes one frame may carry, so a whole
	// screen settling at once spreads over several frames: 1024 tiles.
	size_t max_tile_bytes_per_frame = 1024 * 16 * 16 * gdp::kRefineBytesPerPixel;
};

// What one process() or pump() committed to, for repair() if its layer
// never reaches the client: the tiles it marked sent (grid index, hash),
// its clears, and whether it reset the plane.
struct TileEmission {
	std::vector<std::pair<uint32_t, uint64_t>> tiles;
	std::vector<gdp::RefineRect> clears;
	bool reset = false;

	bool empty() const { return tiles.empty() && clears.empty() && !reset; }
};

class TileTracker {
public:
	// A new grid for frames of this size; every tile unsent, and the next
	// call resets the client's plane.
	void reset(uint32_t width, uint32_t height, const TileTrackerConfig &config);

	// One real frame, and the layer to send with it. `now_us` is a
	// monotonic clock. `force_reset` wipes the client's plane and starts
	// every tile over. `damage` null means unknown. A frame of another size
	// than reset()'s gets an empty layer. `*emission` is what the call
	// committed to.
	//
	// If the source can't hash, nothing changes, the layer is empty and
	// *failed is set. If it can't read the tiles chosen, *failed is set
	// too: the layer is unusable and its emission must go to repair().
	gdp::RefineLayer process(TileSource &source, int64_t now_us, bool force_reset,
		const std::vector<DamageRect> *damage, TileEmission *emission, bool *failed);

	// The idle pump: `source` is exactly the last process() call's frame,
	// re-fed to advance the settle clock and copy out what is now due. It
	// hashes nothing.
	gdp::RefineLayer pump(TileSource &source, int64_t now_us, TileEmission *emission, bool *failed);

	// A layer process() or pump() produced never reached the client. Its
	// tiles are re-armed if their content is still what was sent, and its
	// clears go out again with the next layer, re-arming every tile under
	// them (unconditionally: at worst a correct tile is wiped and re-sent,
	// bytes, never wrong pixels). A lost reset is the caller's to resend.
	void repair(const TileEmission &emission);

	// A tile not yet sent, or a clear repair() still owes: the idle pump
	// keeps calling pump() while this holds.
	bool has_pending_work() const { return unsent_ > 0 || pending_clears_ > 0; }

	// The settle time from the next call; everything else stays.
	void set_settle_us(int64_t settle_us) { config_.settle_us = settle_us; }

	// Caps the raw tile bytes of the next call only (the bandwidth
	// budget). Unlike the per-frame cap, a budget under one tile admits
	// none.
	void set_byte_budget(size_t raw_bytes) { byte_budget_ = raw_bytes; }

	uint32_t width() const { return width_; }
	uint32_t height() const { return height_; }

	// Counters for the periodic log line, reset by take_stats(): tile-frames
	// held back from settling by damage alone, by a hash change, and by the
	// bandwidth budget; tiles sent; tiles cleared within a second of being
	// sent (bytes that bought nothing).
	struct Stats {
		uint64_t held_by_damage = 0;
		uint64_t held_by_change = 0;
		uint64_t held_by_budget = 0;
		uint64_t tiles_sent = 0;
		uint64_t churned = 0;
	};
	Stats take_stats() {
		Stats out = stats_;
		stats_ = Stats{};
		return out;
	}

private:
	// The budget's sweep walks due tiles in squares this many tiles a side.
	static constexpr uint32_t kSweepBlock = 8;
	static constexpr int64_t kChurnWindowUs = 1'000'000;
	static constexpr int64_t kLongAgoUs = -(int64_t{1} << 60);

	struct Tile {
		uint64_t hash = 0;
		int64_t changed_us = 0; // last active: hash moved, or damaged
		int64_t sent_us = kLongAgoUs;
		// The client holds this tile's current content losslessly.
		bool sent = false;
	};

	gdp::RefineLayer run(TileSource &source, int64_t now_us, bool force_reset,
		const std::vector<DamageRect> *damage, bool same_pixels, TileEmission *emission, bool *failed);
	// Ascending grid indices into as few rects as possible: runs along a
	// row, then runs of equal span stacked down consecutive rows.
	void coalesce(const std::vector<uint32_t> &indices, std::vector<gdp::RefineRect> *out) const;
	// clear_tiles_ into layer->clears; over the container's 255, one clear
	// over their bounding box instead, re-arming every tile in it.
	void build_clears(gdp::RefineLayer *layer);
	void mark_dirty(const std::vector<DamageRect> *damage);
	// The one place Tile::sent changes, so unsent_ stays exact.
	void set_sent(Tile &tile, bool sent);

	TileTrackerConfig config_;
	uint32_t width_ = 0;
	uint32_t height_ = 0;
	uint32_t cols_ = 0;
	uint32_t rows_ = 0;
	std::vector<Tile> tiles_;
	// Per-call scratch.
	std::vector<uint64_t> new_hash_;
	std::vector<uint8_t> dirty_;
	std::vector<uint8_t> due_;
	std::vector<uint32_t> clear_tiles_;
	std::vector<uint32_t> emit_tiles_;
	// Clears repair() owes, per tile; pending_clears_ counts them.
	std::vector<uint8_t> repair_clear_;
	size_t pending_clears_ = 0;
	size_t unsent_ = 0;
	// Where the next call's sweep resumes, as a block-order key, so a
	// screen settling over several frames fills in order rather than
	// restarting at the top-left every time.
	uint32_t sweep_start_ = 0;
	bool first_frame_ = true;
	size_t byte_budget_ = SIZE_MAX;
	Stats stats_;
};

} // namespace shade
