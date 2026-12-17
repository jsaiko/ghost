// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/refine/tile_tracker.hpp"

#include <algorithm>
#include <cstring>

namespace shade {

void TileTracker::reset(uint32_t width, uint32_t height, const TileTrackerConfig &config) {
	config_ = config;
	if (config_.tile_size == 0) {
		config_.tile_size = TileTrackerConfig{}.tile_size;
	}
	width_ = width;
	height_ = height;
	cols_ = (width + config_.tile_size - 1) / config_.tile_size;
	rows_ = (height + config_.tile_size - 1) / config_.tile_size;
	tiles_.assign((size_t)cols_ * rows_, Tile{});
	dirty_.assign(tiles_.size(), 0);
	due_.assign(tiles_.size(), 0);
	repair_clear_.assign(tiles_.size(), 0);
	pending_clears_ = 0;
	unsent_ = tiles_.size();
	sweep_start_ = 0;
	first_frame_ = true;
	byte_budget_ = SIZE_MAX;
}

void TileTracker::set_sent(Tile &tile, bool sent) {
	if (tile.sent == sent) {
		return;
	}
	tile.sent = sent;
	if (sent) {
		unsent_--;
	} else {
		unsent_++;
	}
}

void TileTracker::mark_dirty(const std::vector<DamageRect> *damage) {
	std::fill(dirty_.begin(), dirty_.end(), uint8_t{0});
	if (!damage) {
		return;
	}
	for (const DamageRect &rect : *damage) {
		if (rect.width <= 0 || rect.height <= 0) {
			continue;
		}
		int64_t x0 = std::max<int64_t>(rect.x, 0);
		int64_t y0 = std::max<int64_t>(rect.y, 0);
		int64_t x1 = std::min<int64_t>((int64_t)rect.x + rect.width, width_);
		int64_t y1 = std::min<int64_t>((int64_t)rect.y + rect.height, height_);
		if (x1 <= x0 || y1 <= y0) {
			continue;
		}
		uint32_t c0 = (uint32_t)(x0 / config_.tile_size);
		uint32_t c1 = (uint32_t)((x1 - 1) / config_.tile_size);
		uint32_t r0 = (uint32_t)(y0 / config_.tile_size);
		uint32_t r1 = (uint32_t)((y1 - 1) / config_.tile_size);
		for (uint32_t row = r0; row <= r1; row++) {
			memset(dirty_.data() + (size_t)row * cols_ + c0, 1, c1 - c0 + 1);
		}
	}
}

void TileTracker::repair(const TileEmission &emission) {
	for (const auto &[index, hash] : emission.tiles) {
		if (index >= tiles_.size()) {
			continue;
		}
		Tile &tile = tiles_[index];
		if (tile.sent && tile.hash == hash) {
			set_sent(tile, false);
		}
	}
	// Clears are tile-aligned (coalesce() builds them from the grid).
	const uint32_t ts = config_.tile_size;
	for (const gdp::RefineRect &rect : emission.clears) {
		if (rect.width == 0 || rect.height == 0 || rect.x >= width_ || rect.y >= height_) {
			continue;
		}
		uint32_t c0 = rect.x / ts;
		uint32_t r0 = rect.y / ts;
		uint32_t c1 = std::min<uint32_t>((rect.x + rect.width - 1u) / ts, cols_ - 1);
		uint32_t r1 = std::min<uint32_t>((rect.y + rect.height - 1u) / ts, rows_ - 1);
		for (uint32_t row = r0; row <= r1; row++) {
			for (uint32_t col = c0; col <= c1; col++) {
				uint32_t index = row * cols_ + col;
				set_sent(tiles_[index], false);
				if (!repair_clear_[index]) {
					repair_clear_[index] = 1;
					pending_clears_++;
				}
			}
		}
	}
}

void TileTracker::coalesce(const std::vector<uint32_t> &indices, std::vector<gdp::RefineRect> *out) const {
	struct Run {
		uint32_t row;
		uint32_t rows; // stacked height in tiles
		uint32_t c0;
		uint32_t c1; // inclusive
	};
	std::vector<Run> runs;
	for (uint32_t index : indices) {
		uint32_t row = index / cols_;
		uint32_t col = index % cols_;
		if (!runs.empty() && runs.back().row == row && runs.back().c1 + 1 == col) {
			runs.back().c1 = col;
		} else {
			runs.push_back(Run{row, 1, col, col});
		}
	}
	// `prev` holds the stacks whose bottom is the previous row, `cur` this
	// row's; a run with the same span as one in `prev` extends it.
	std::vector<Run> stacked;
	std::vector<size_t> prev, cur;
	uint32_t cur_row = UINT32_MAX;
	for (const Run &run : runs) {
		if (run.row != cur_row) {
			prev = (run.row == cur_row + 1) ? std::move(cur) : std::vector<size_t>{};
			cur.clear();
			cur_row = run.row;
		}
		bool merged = false;
		for (size_t i : prev) {
			Run &above = stacked[i];
			if (above.c0 == run.c0 && above.c1 == run.c1) {
				above.rows++;
				cur.push_back(i);
				merged = true;
				break;
			}
		}
		if (!merged) {
			stacked.push_back(run);
			cur.push_back(stacked.size() - 1);
		}
	}
	for (const Run &run : stacked) {
		uint32_t x = run.c0 * config_.tile_size;
		uint32_t y = run.row * config_.tile_size;
		gdp::RefineRect rect;
		rect.x = (uint16_t)x;
		rect.y = (uint16_t)y;
		rect.width = (uint16_t)(std::min((run.c1 + 1) * config_.tile_size, width_) - x);
		rect.height = (uint16_t)(std::min((run.row + run.rows) * config_.tile_size, height_) - y);
		out->push_back(rect);
	}
}

void TileTracker::build_clears(gdp::RefineLayer *layer) {
	std::vector<gdp::RefineRect> rects;
	coalesce(clear_tiles_, &rects);
	if (rects.size() <= 255) {
		layer->clears = std::move(rects);
		return;
	}
	// Too scattered to coalesce: one clear over the bounding box. The
	// unchanged exact tiles inside it are wiped with the rest, so they are
	// re-armed and sent again -- far cheaper than a reset.
	uint32_t r0 = UINT32_MAX, r1 = 0, c0 = UINT32_MAX, c1 = 0;
	for (uint32_t index : clear_tiles_) {
		r0 = std::min(r0, index / cols_);
		r1 = std::max(r1, index / cols_);
		c0 = std::min(c0, index % cols_);
		c1 = std::max(c1, index % cols_);
	}
	std::vector<uint32_t> box;
	box.reserve((size_t)(r1 - r0 + 1) * (c1 - c0 + 1));
	for (uint32_t row = r0; row <= r1; row++) {
		for (uint32_t col = c0; col <= c1; col++) {
			box.push_back(row * cols_ + col);
			set_sent(tiles_[row * cols_ + col], false);
		}
	}
	coalesce(box, &layer->clears); // one rect
}

gdp::RefineLayer TileTracker::process(TileSource &source, int64_t now_us, bool force_reset,
	const std::vector<DamageRect> *damage, TileEmission *emission, bool *failed) {
	return run(source, now_us, force_reset, damage, false, emission, failed);
}

gdp::RefineLayer TileTracker::pump(TileSource &source, int64_t now_us, TileEmission *emission, bool *failed) {
	return run(source, now_us, false, nullptr, true, emission, failed);
}

gdp::RefineLayer TileTracker::run(TileSource &source, int64_t now_us, bool force_reset,
	const std::vector<DamageRect> *damage, bool same_pixels, TileEmission *emission, bool *failed) {
	gdp::RefineLayer layer;
	*emission = TileEmission{};
	*failed = false;
	const size_t budget = byte_budget_;
	byte_budget_ = SIZE_MAX; // one call only
	if (source.width() != width_ || source.height() != height_ || tiles_.empty()) {
		return layer;
	}
	// Hashed up front, before anything here changes: a source that can't
	// read the frame leaves the tracker as it was. The pump's frame is the
	// last call's, so it hashes nothing.
	if (!same_pixels) {
		new_hash_.resize(tiles_.size());
		if (!source.hash_tiles(config_.tile_size, new_hash_.data())) {
			*failed = true;
			return layer;
		}
	}

	if (force_reset || first_frame_) {
		// The plane is wiped: every tile unsent, and no clears needed.
		layer.reset = true;
		for (Tile &tile : tiles_) {
			set_sent(tile, false);
			if (first_frame_) {
				tile.changed_us = now_us;
			}
		}
		first_frame_ = false;
		if (pending_clears_ > 0) {
			std::fill(repair_clear_.begin(), repair_clear_.end(), uint8_t{0});
			pending_clears_ = 0;
		}
	}
	clear_tiles_.clear();
	mark_dirty(same_pixels ? nullptr : damage);

	// Pass 1: classify every tile. A changed tile the client holds gets a
	// clear; a damaged one restarts its settle time; one inactive for the
	// settle time is due.
	std::fill(due_.begin(), due_.end(), uint8_t{0});
	size_t due_count = 0;
	for (uint32_t row = 0; row < rows_; row++) {
		for (uint32_t col = 0; col < cols_; col++) {
			uint32_t index = row * cols_ + col;
			Tile &tile = tiles_[index];
			// A clear repair() owes. The tile was re-armed then, so it goes
			// on like any unsent tile, and may be sent again in this same
			// layer, which the client applies after the clears.
			bool reclear = false;
			if (pending_clears_ > 0 && repair_clear_[index]) {
				repair_clear_[index] = 0;
				pending_clears_--;
				reclear = true;
			}
			if (!same_pixels) {
				uint64_t hash = new_hash_[index];
				if (hash != tile.hash) {
					tile.hash = hash;
					tile.changed_us = now_us;
					stats_.held_by_change++;
					if ((tile.sent && !layer.reset) || reclear) {
						clear_tiles_.push_back(index);
						if (tile.sent && now_us - tile.sent_us < kChurnWindowUs) {
							stats_.churned++;
						}
					}
					set_sent(tile, false);
					continue;
				}
			}
			if (reclear) {
				clear_tiles_.push_back(index);
			}
			if (tile.sent) {
				continue;
			}
			if (dirty_[index]) {
				// Repainted with the same bytes: a video's still patch.
				tile.changed_us = now_us;
				stats_.held_by_damage++;
				continue;
			}
			if (now_us - tile.changed_us >= config_.settle_us) {
				due_[index] = 1;
				due_count++;
			}
		}
	}

	if (!clear_tiles_.empty()) {
		build_clears(&layer);
	}
	emission->reset = layer.reset;
	emission->clears = layer.clears;
	if (due_count == 0) {
		return layer;
	}

	// The due tiles in block order (kSweepBlock squares, left to right, top
	// to bottom, row-major inside), as (key, grid index), keys ascending:
	// a budget that admits a few hundred tiles a call fills a settling
	// window in squares rather than one strip across at a time.
	std::vector<std::pair<uint32_t, uint32_t>> candidates;
	candidates.reserve(due_count);
	const uint32_t block_cols = (cols_ + kSweepBlock - 1) / kSweepBlock;
	for (uint32_t br = 0; br * kSweepBlock < rows_; br++) {
		for (uint32_t bc = 0; bc < block_cols; bc++) {
			uint32_t block = br * block_cols + bc;
			uint32_t r1 = std::min((br + 1) * kSweepBlock, rows_);
			uint32_t c1 = std::min((bc + 1) * kSweepBlock, cols_);
			for (uint32_t row = br * kSweepBlock; row < r1; row++) {
				for (uint32_t col = bc * kSweepBlock; col < c1; col++) {
					uint32_t index = row * cols_ + col;
					if (due_[index]) {
						uint32_t key = block * kSweepBlock * kSweepBlock + (row % kSweepBlock) * kSweepBlock +
							col % kSweepBlock;
						candidates.emplace_back(key, index);
					}
				}
			}
		}
	}

	// Pass 2: admit as many as the budget and the per-frame cap allow,
	// resuming where the last call stopped and wrapping to the top.
	size_t tile_bytes = 0;
	emit_tiles_.clear();
	size_t start = (size_t)(std::lower_bound(candidates.begin(), candidates.end(),
								std::make_pair(sweep_start_, uint32_t{0})) -
		candidates.begin());
	if (start >= candidates.size()) {
		start = 0;
	}
	for (size_t n = 0; n < candidates.size(); n++) {
		auto [key, index] = candidates[(start + n) % candidates.size()];
		uint32_t col = index % cols_;
		uint32_t row = index / cols_;
		uint32_t w = std::min(config_.tile_size, width_ - col * config_.tile_size);
		uint32_t h = std::min(config_.tile_size, height_ - row * config_.tile_size);
		size_t bytes = (size_t)w * h * gdp::kRefineBytesPerPixel;
		if (tile_bytes + bytes > budget) {
			stats_.held_by_budget += candidates.size() - n;
			break;
		}
		if (tile_bytes + bytes > config_.max_tile_bytes_per_frame && !emit_tiles_.empty()) {
			break;
		}
		emit_tiles_.push_back(index);
		set_sent(tiles_[index], true);
		tiles_[index].sent_us = now_us;
		stats_.tiles_sent++;
		emission->tiles.emplace_back(index, tiles_[index].hash);
		tile_bytes += bytes;
		sweep_start_ = key + 1;
	}

	// Grid order for coalesce(); then each rect's pixels, row-major and
	// tightly packed, in rect order. A source that fails here has already
	// had its tiles marked sent: the caller repairs the emission.
	std::sort(emit_tiles_.begin(), emit_tiles_.end());
	coalesce(emit_tiles_, &layer.tiles);
	if (!source.append_rects(layer.tiles, &layer.tile_pixels)) {
		*failed = true;
	}
	return layer;
}

} // namespace shade
