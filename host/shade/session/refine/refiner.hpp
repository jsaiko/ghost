// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Lossless refinement (gdp-spec.md §7.8, §9.5) for one viewer: the tile
// tracker (tile_tracker.hpp) plus everything around it -- the container,
// the pause, the bandwidth budget, and repairing lost layers.
//
// It sits beside the encoder rather than around it: the video pipeline
// builds a frame's layer before encoding it, then wraps the access unit
// x264 hands back with it. x264 is tuned for one access unit out per frame
// in, so a layer always goes out with the frame it was built from, and
// nothing here has to match packets to frames.
//
// While the screen is still, the pipeline's idle pump calls pump() with
// the frame it last encoded, and the tiles that are due go out as
// layer-only payloads (base_len 0), which the client applies to the
// picture it has: settling costs no encode.
//
// Every payload is numbered by the pipeline (`seq`), and the layer each
// carried is kept by that number, so a frame the viewer reports lost has
// exactly its layer's work redone (frames_lost()). A reset -- wiping the
// viewer's whole plane -- is kept for when what it holds is unknown: a new
// viewer or size, a lost reset, a loss older than the history, a resume.
// Nothing ties it to the video's keyframes: the plane is independent of
// the codec's references.
//
// Paused (RefinePause, the viewer's Lossless switch), the next payload
// carries a reset and every later one an empty layer; resuming starts over
// from a reset. Neither needs a keyframe.
#pragma once

#include "gdp/refine.hpp"
#include "session/refine/tile_tracker.hpp"

#include <cstdint>
#include <map>
#include <vector>

namespace shade {

class Refiner {
public:
	struct Policy {
		// TileTrackerConfig::settle_us.
		int64_t settle_us = 80'000;
		// The layer's bandwidth: a token bucket in wire bytes, refilled at
		// this share of the video's target bitrate and `burst_ms` of that
		// deep. The video's rate doesn't count the layer, so without it a
		// screenful of settling tiles would land on the link at once.
		// 0: no budget but the tracker's per-frame cap.
		uint32_t bandwidth_percent = 50;
		uint32_t burst_ms = 500;
	};
	// The policy for a viewer's network profile (gdp::session::NetworkProfile):
	// slower links settle later, so text being typed is re-sent less often
	// where bytes cost more.
	static Policy policy_for(int network_profile);

	// A new grid for frames of this size, for a new viewer or a new size;
	// the next payload resets the viewer's plane. A pause stays as it was:
	// a new viewer gets a new Refiner, unpaused.
	void open(uint32_t width, uint32_t height, const Policy &policy, uint32_t bitrate_bps);
	bool is_open() const { return open_; }
	uint32_t width() const { return tracker_.width(); }
	uint32_t height() const { return tracker_.height(); }

	void set_bitrate(uint32_t bitrate_bps) { target_bps_ = bitrate_bps; }
	// Another profile's policy, for a link reclassified mid-session; tiles
	// already settling keep their place.
	void set_policy(const Policy &policy);
	void set_paused(bool paused);

	// A real frame, about to be encoded: builds its layer, which the next
	// wrap() sends, or drop() gives back. Nothing while paused.
	void build(TileSource &frame, const std::vector<DamageRect> *damage);
	// The frame's payload: `base` (its access unit) and the layer build()
	// made, or an empty one, as payload number `seq`. False only if even an
	// empty container couldn't be packed.
	bool wrap(const uint8_t *base, size_t base_len, uint64_t seq, std::vector<uint8_t> *out);
	// The frame build() was given won't be sent after all.
	void drop();

	// Whether the idle pump has anything to do: tiles still settling or
	// waiting on the budget, or clears owed.
	bool has_pending_work() const { return open_ && !paused_ && tracker_.has_pending_work(); }
	// An idle-pump tick: `frame` is exactly the last build()'s. The tiles
	// now due, as a layer-only payload numbered `seq`; false if there is
	// nothing to send.
	bool pump(TileSource &frame, uint64_t seq, std::vector<uint8_t> *out);

	// The viewer lost these payloads (or they were dropped before the
	// wire): redo what their layers did. `unknown` is a lost payload whose
	// number isn't known, which only a reset can answer.
	void frames_lost(const std::vector<uint64_t> &seqs, bool unknown);

private:
	struct Built {
		gdp::RefineLayer layer;
		TileEmission emission;
		bool valid = false;
	};
	struct SentLayer {
		TileEmission emission;
		uint64_t epoch = 0; // resets sent before it
	};
	// About 8 s at 60 fps; loss reports arrive within a second or so.
	static constexpr size_t kSentHistory = 512;

	void apply_byte_budget(int64_t now_us);
	double budget_bytes_per_s() const;
	// Counts a layer that went out: `raw` tile bytes, `wire` what it added
	// to the payload.
	void count_layer(size_t raw, size_t wire);
	void record_sent(uint64_t seq, TileEmission emission);
	// A layer that never reached the viewer: its work is redone, or for a
	// reset, the reset is owed again.
	void repair(const TileEmission &emission);
	void log_stats(int64_t now_us);

	bool open_ = false;
	TileTracker tracker_;
	Policy policy_;
	Built built_;
	bool reset_next_ = true;
	bool paused_ = false;
	bool pause_reset_owed_ = false;
	std::map<uint64_t, SentLayer> sent_history_;
	uint64_t reset_epoch_ = 0;

	uint32_t target_bps_ = 0;
	double tokens_ = 0; // wire bytes; negative after an overdraw
	int64_t tokens_us_ = 0;
	// Wire bytes per raw tile byte, smoothed. Starts pessimistic (text is
	// about 0.08, photographic tiles 0.3-0.5) so the first layers
	// undershoot the budget rather than overdraw it.
	double wire_ratio_ = 0.25;

	int64_t stats_logged_us_ = 0;
	uint64_t layer_raw_bytes_ = 0;
	uint64_t layer_wire_bytes_ = 0;
};

} // namespace shade
