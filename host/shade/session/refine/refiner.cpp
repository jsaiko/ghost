// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/refine/refiner.hpp"

#include "common/log.hpp"
#include "gdp/clock.hpp"
#include "session.pb.h"

#include <algorithm>
#include <cstdio>

namespace shade {

namespace {

// Zstd level for the tile pixels: on desktop text, level 3 is 7-25%
// smaller than level 1 for about 10% more time, 0.3-0.6 ms per MiB. Past
// 3 the time climbs faster than the size falls.
constexpr int kZstdLevel = 3;

int64_t now_us() {
	return (int64_t)gdp::monotonic_us();
}

} // namespace

Refiner::Policy Refiner::policy_for(int network_profile) {
	Policy policy;
	switch (network_profile) {
	case gdp::session::NETWORK_PROFILE_INTERNET:
		policy.settle_us = 150'000;
		break;
	case gdp::session::NETWORK_PROFILE_MOBILE:
		policy.settle_us = 250'000;
		break;
	default:
		break;
	}
	return policy;
}

void Refiner::open(uint32_t width, uint32_t height, const Policy &policy, uint32_t bitrate_bps) {
	TileTrackerConfig config;
	config.settle_us = policy.settle_us;
	tracker_.reset(width, height, config);
	tracker_.take_stats();
	policy_ = policy;
	built_ = Built{};
	// The viewer's plane is wiped either way: by the first frame's reset,
	// or, paused (a viewer that paused straight after its hello), by the
	// pause's.
	reset_next_ = true;
	pause_reset_owed_ = paused_;
	sent_history_.clear();
	target_bps_ = bitrate_bps;
	tokens_us_ = 0; // the bucket starts full
	open_ = true;
	char budget[48] = "no bandwidth budget";
	if (policy.bandwidth_percent > 0) {
		snprintf(budget, sizeof budget, "budget %u%% of the bitrate, %u ms burst", policy.bandwidth_percent,
			policy.burst_ms);
	}
	SHADE_LOG_INFO("refine: %ux%u, %upx tiles, settle %lld ms, %s", width, height, config.tile_size,
		(long long)(policy.settle_us / 1000), budget);
}

void Refiner::set_policy(const Policy &policy) {
	if (policy.settle_us == policy_.settle_us && policy.bandwidth_percent == policy_.bandwidth_percent &&
		policy.burst_ms == policy_.burst_ms) {
		return;
	}
	policy_ = policy;
	tracker_.set_settle_us(policy.settle_us);
	SHADE_LOG_INFO("refine: settle now %lld ms", (long long)(policy.settle_us / 1000));
}

void Refiner::set_paused(bool paused) {
	if (paused == paused_) {
		return;
	}
	paused_ = paused;
	if (paused) {
		// The viewer may hold tiles nothing will look after now: wipe them.
		pause_reset_owed_ = true;
		if (built_.valid) {
			drop();
		}
		SHADE_LOG_INFO("refine: paused by the viewer");
	} else {
		// Everything the viewer sees is video now; start over.
		pause_reset_owed_ = false;
		reset_next_ = true;
		SHADE_LOG_INFO("refine: resumed");
	}
}

double Refiner::budget_bytes_per_s() const {
	return (double)target_bps_ / 8.0 * policy_.bandwidth_percent / 100.0;
}

void Refiner::apply_byte_budget(int64_t now) {
	if (policy_.bandwidth_percent == 0) {
		return;
	}
	double rate = budget_bytes_per_s();
	double capacity = rate * policy_.burst_ms / 1000.0;
	if (tokens_us_ == 0) {
		tokens_ = capacity;
	} else {
		tokens_ += rate * (double)(now - tokens_us_) / 1e6;
	}
	tokens_ = std::min(tokens_, capacity);
	tokens_us_ = now;
	tracker_.set_byte_budget(tokens_ > 0 ? (size_t)(tokens_ / wire_ratio_) : 0);
}

void Refiner::count_layer(size_t raw, size_t wire) {
	layer_raw_bytes_ += raw;
	layer_wire_bytes_ += wire;
	tokens_ -= (double)wire;
	if (raw > 0) {
		constexpr double kRatioAlpha = 0.2;
		double ratio = std::clamp((double)wire / (double)raw, 0.01, 1.5);
		wire_ratio_ += kRatioAlpha * (ratio - wire_ratio_);
	}
}

void Refiner::build(TileSource &frame, const std::vector<DamageRect> *damage) {
	if (built_.valid) {
		drop(); // never wrapped: the frame before didn't go out
	}
	if (!open_ || paused_) {
		return;
	}
	int64_t now = now_us();
	apply_byte_budget(now);
	bool failed = false;
	Built built;
	built.layer = tracker_.process(frame, now, reset_next_, damage, &built.emission, &failed);
	if (failed) {
		repair(built.emission);
		return;
	}
	reset_next_ = false;
	built.valid = true;
	built_ = std::move(built);
	log_stats(now);
}

void Refiner::drop() {
	if (built_.valid) {
		repair(built_.emission);
	}
	built_ = Built{};
}

bool Refiner::wrap(const uint8_t *base, size_t base_len, uint64_t seq, std::vector<uint8_t> *out) {
	Built built = std::move(built_);
	built_ = Built{};
	if (paused_ && pause_reset_owed_) {
		built.layer = gdp::RefineLayer{};
		built.layer.reset = true;
		built.emission = TileEmission{};
		built.emission.reset = true;
		pause_reset_owed_ = false;
	}
	if (!gdp::refine_pack_frame(base, base_len, built.layer, kZstdLevel, out)) {
		// Only a malformed layer or a Zstd error: the video still goes, and
		// the layer's work is redone.
		SHADE_LOG_ERROR("refine: cannot pack payload %llu; sending the video alone", (unsigned long long)seq);
		repair(built.emission);
		built.emission = TileEmission{};
		if (!gdp::refine_pack_frame(base, base_len, gdp::RefineLayer{}, kZstdLevel, out)) {
			return false;
		}
	} else if (!built.layer.empty()) {
		count_layer(built.layer.tile_pixels.size(), out->size() - base_len);
	}
	record_sent(seq, std::move(built.emission));
	return true;
}

bool Refiner::pump(TileSource &frame, uint64_t seq, std::vector<uint8_t> *out) {
	if (!has_pending_work()) {
		return false;
	}
	int64_t now = now_us();
	apply_byte_budget(now);
	bool failed = false;
	Built built;
	built.layer = tracker_.pump(frame, now, &built.emission, &failed);
	if (failed) {
		repair(built.emission);
		return false;
	}
	log_stats(now);
	if (built.layer.empty()) {
		return false;
	}
	if (!gdp::refine_pack_frame(nullptr, 0, built.layer, kZstdLevel, out)) {
		SHADE_LOG_ERROR("refine: cannot pack layer-only payload %llu", (unsigned long long)seq);
		repair(built.emission);
		return false;
	}
	count_layer(built.layer.tile_pixels.size(), out->size());
	record_sent(seq, std::move(built.emission));
	return true;
}

void Refiner::record_sent(uint64_t seq, TileEmission emission) {
	if (emission.reset) {
		reset_epoch_++;
	}
	SentLayer &entry = sent_history_[seq];
	entry.emission = std::move(emission);
	entry.epoch = reset_epoch_;
	while (sent_history_.size() > kSentHistory) {
		sent_history_.erase(sent_history_.begin());
	}
}

void Refiner::repair(const TileEmission &emission) {
	if (emission.reset) {
		if (paused_) {
			pause_reset_owed_ = true;
		} else {
			reset_next_ = true;
		}
		return;
	}
	if (paused_) {
		return; // the pause's reset wipes the plane, and resuming starts over
	}
	tracker_.repair(emission);
}

void Refiner::frames_lost(const std::vector<uint64_t> &seqs, bool unknown) {
	if (!open_) {
		return;
	}
	if (unknown) {
		SHADE_LOG_INFO("refine: a lost frame is too old to repair; resetting the viewer's plane");
		repair(TileEmission{{}, {}, true});
		return;
	}
	size_t tiles = 0;
	size_t clears = 0;
	for (uint64_t seq : seqs) {
		auto it = sent_history_.find(seq);
		if (it == sent_history_.end()) {
			SHADE_LOG_INFO("refine: lost payload %llu is older than the history; resetting the viewer's plane",
				(unsigned long long)seq);
			repair(TileEmission{{}, {}, true});
			return;
		}
		if (it->second.epoch < reset_epoch_) {
			continue; // a later reset wiped whatever it did
		}
		tiles += it->second.emission.tiles.size();
		clears += it->second.emission.clears.size();
		repair(it->second.emission);
	}
	SHADE_LOG_DEBUG("refine: repairing %zu lost payload(s): %zu tiles re-armed, %zu clears re-sent", seqs.size(),
		tiles, clears);
}

// Every 5 s while there is anything to say: `churned` (tiles cleared within
// a second of being sent) is the number to read when tuning.
void Refiner::log_stats(int64_t now) {
	constexpr int64_t kIntervalUs = 5'000'000;
	if (stats_logged_us_ == 0) {
		stats_logged_us_ = now;
		return;
	}
	int64_t elapsed = now - stats_logged_us_;
	if (elapsed < kIntervalUs) {
		return;
	}
	stats_logged_us_ = now;
	TileTracker::Stats stats = tracker_.take_stats();
	uint64_t raw = layer_raw_bytes_;
	uint64_t wire = layer_wire_bytes_;
	layer_raw_bytes_ = 0;
	layer_wire_bytes_ = 0;
	if (stats.tiles_sent == 0 && stats.held_by_damage == 0 && stats.held_by_change == 0 &&
		stats.held_by_budget == 0 && wire == 0) {
		return;
	}
	SHADE_LOG_DEBUG("refine: last %.1fs: %llu tiles sent, %.2f MiB raw -> %.2f MiB on the wire (%.1f Mbit/s, "
					"budget %.1f Mbit/s), %llu churned, held back by damage %llu, by change %llu, by budget %llu",
		elapsed / 1e6, (unsigned long long)stats.tiles_sent, raw / 1048576.0, wire / 1048576.0,
		wire * 8.0 / (double)elapsed, budget_bytes_per_s() * 8.0 / 1e6, (unsigned long long)stats.churned,
		(unsigned long long)stats.held_by_damage, (unsigned long long)stats.held_by_change,
		(unsigned long long)stats.held_by_budget);
}

} // namespace shade
