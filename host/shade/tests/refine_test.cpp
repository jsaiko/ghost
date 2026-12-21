// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Lossless refinement's host side (session/refine/): the tile tracker's
// settling, clears, damage, caps and repair, against a model of the
// client's overlay plane (gdp-spec.md §9.6), and the Refiner's container,
// pause and loss handling.

#include "gdp/refine.hpp"
#include "session/refine/refiner.hpp"
#include "session/refine/tile_tracker.hpp"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const char *what) {
	if (!ok) {
		fprintf(stderr, "FAIL: %s\n", what);
		failures++;
	}
}

// A BGRA frame, tightly packed.
struct Frame {
	uint32_t width;
	uint32_t height;
	std::vector<uint8_t> px;

	Frame(uint32_t w, uint32_t h) : width(w), height(h), px((size_t)w * h * 4) {
		for (size_t i = 0; i < px.size(); ++i) {
			px[i] = (uint8_t)(i * 7 + i / 13);
		}
	}
	uint32_t stride() const { return width * 4; }
	void poke(uint32_t x, uint32_t y) { px[((size_t)y * width + x) * 4] ^= 0x5a; }
	shade::CpuTileSource source() const { return shade::CpuTileSource(px.data(), width, height, stride()); }
};

// The client's overlay plane: BGR per pixel, and whether it is set.
struct Plane {
	uint32_t width;
	uint32_t height;
	std::vector<uint8_t> bgr;
	std::vector<uint8_t> set;

	Plane(uint32_t w, uint32_t h) : width(w), height(h), bgr((size_t)w * h * 3), set((size_t)w * h) {}

	void apply(const gdp::RefineLayer &layer) {
		if (layer.reset) {
			std::fill(set.begin(), set.end(), uint8_t{0});
		}
		for (const gdp::RefineRect &r : layer.clears) {
			for (uint32_t y = r.y; y < (uint32_t)r.y + r.height; ++y) {
				for (uint32_t x = r.x; x < (uint32_t)r.x + r.width; ++x) {
					set[(size_t)y * width + x] = 0;
				}
			}
		}
		const uint8_t *p = layer.tile_pixels.data();
		for (const gdp::RefineRect &r : layer.tiles) {
			for (uint32_t y = r.y; y < (uint32_t)r.y + r.height; ++y) {
				for (uint32_t x = r.x; x < (uint32_t)r.x + r.width; ++x) {
					memcpy(&bgr[((size_t)y * width + x) * 3], p, 3);
					set[(size_t)y * width + x] = 1;
					p += 3;
				}
			}
		}
	}

	size_t count_set() const {
		size_t n = 0;
		for (uint8_t s : set) {
			n += s;
		}
		return n;
	}

	// Every set pixel shows the frame exactly.
	bool exact_where_set(const Frame &f) const {
		for (uint32_t y = 0; y < height; ++y) {
			for (uint32_t x = 0; x < width; ++x) {
				size_t i = (size_t)y * width + x;
				if (set[i] && memcmp(&bgr[i * 3], &f.px[i * 4], 3) != 0) {
					return false;
				}
			}
		}
		return true;
	}
};

gdp::RefineLayer process(shade::TileTracker &t, const Frame &f, int64_t now, bool reset = false,
	const std::vector<shade::DamageRect> *damage = nullptr, shade::TileEmission *emission = nullptr) {
	shade::TileEmission e;
	bool failed = false;
	shade::CpuTileSource s = f.source();
	gdp::RefineLayer layer = t.process(s, now, reset, damage, emission ? emission : &e, &failed);
	check(!failed, "a frame in memory never fails");
	return layer;
}

gdp::RefineLayer pump(shade::TileTracker &t, const Frame &f, int64_t now, shade::TileEmission *emission = nullptr) {
	shade::TileEmission e;
	bool failed = false;
	shade::CpuTileSource s = f.source();
	gdp::RefineLayer layer = t.pump(s, now, emission ? emission : &e, &failed);
	check(!failed, "a frame in memory never fails");
	return layer;
}

// 72x40: 5x3 tiles, the right column and bottom row clipped.
constexpr uint32_t kW = 72;
constexpr uint32_t kH = 40;
constexpr int64_t kSettle = 80'000;

void settles_to_exact() {
	shade::TileTracker t;
	t.reset(kW, kH, shade::TileTrackerConfig{});
	Frame f(kW, kH);
	Plane plane(kW, kH);

	gdp::RefineLayer first = process(t, f, 0);
	plane.apply(first);
	check(first.reset, "the first layer resets the plane");
	check(first.tiles.empty(), "nothing is sent before it settles");
	check(t.has_pending_work(), "unsent tiles are pending work");

	plane.apply(pump(t, f, kSettle - 1));
	check(plane.count_set() == 0, "nothing settles early");

	gdp::RefineLayer settled = pump(t, f, kSettle);
	plane.apply(settled);
	check(plane.count_set() == (size_t)kW * kH, "a still frame settles whole");
	check(plane.exact_where_set(f), "and exactly");
	check(settled.tiles.size() == 1, "a whole settled frame coalesces to one rect");
	check(!t.has_pending_work(), "nothing pending once settled");

	// One pixel changes: its tile is cleared, and comes back once still.
	f.poke(20, 20); // tile (1, 1)
	gdp::RefineLayer changed = process(t, f, kSettle + 1000);
	plane.apply(changed);
	check(changed.clears.size() == 1 && changed.clears[0].x == 16 && changed.clears[0].y == 16 &&
			changed.clears[0].width == 16 && changed.clears[0].height == 16,
		"a changed tile gets one tile-sized clear");
	check(plane.count_set() == (size_t)kW * kH - 256, "only that tile drops back to the video");
	check(plane.exact_where_set(f), "the rest stays exact");
	plane.apply(pump(t, f, 2 * kSettle + 1000));
	check(plane.count_set() == (size_t)kW * kH && plane.exact_where_set(f), "the changed tile settles again");
}

void damage_holds() {
	shade::TileTracker t;
	t.reset(kW, kH, shade::TileTrackerConfig{});
	Frame f(kW, kH);
	Plane plane(kW, kH);
	std::vector<shade::DamageRect> damage = {{0, 0, 16, 16}}; // tile (0, 0), repainted the same
	plane.apply(process(t, f, 0, false, &damage));
	for (int64_t now = 40'000; now <= 200'000; now += 40'000) {
		plane.apply(process(t, f, now, false, &damage));
	}
	check(plane.count_set() == (size_t)kW * kH - 256, "a tile damaged every frame doesn't settle");
	plane.apply(pump(t, f, 200'000 + kSettle));
	check(plane.count_set() == (size_t)kW * kH, "once the damage stops, it settles");
}

void per_frame_cap() {
	shade::TileTrackerConfig config;
	config.max_tile_bytes_per_frame = 4 * 16 * 16 * gdp::kRefineBytesPerPixel; // 4 tiles
	shade::TileTracker t;
	t.reset(64, 48, config); // 12 whole tiles
	Frame f(64, 48);
	Plane plane(64, 48);
	plane.apply(process(t, f, 0));
	int calls = 0;
	for (int64_t now = kSettle; t.has_pending_work() && calls < 20; now += 16'000, calls++) {
		plane.apply(pump(t, f, now));
	}
	check(calls == 3, "12 tiles at 4 a frame take 3 frames");
	check(plane.count_set() == (size_t)64 * 48 && plane.exact_where_set(f), "and fill the plane exactly");
}

void byte_budget() {
	shade::TileTracker t;
	t.reset(kW, kH, shade::TileTrackerConfig{});
	Frame f(kW, kH);
	process(t, f, 0);
	t.set_byte_budget(0);
	check(pump(t, f, kSettle).tiles.empty(), "a budget under a tile admits none");
	check(!pump(t, f, kSettle).tiles.empty(), "the budget is for one call");
}

void repair_redoes_a_lost_layer() {
	shade::TileTracker t;
	t.reset(kW, kH, shade::TileTrackerConfig{});
	Frame f(kW, kH);
	Plane plane(kW, kH);
	plane.apply(process(t, f, 0));
	shade::TileEmission lost_tiles;
	pump(t, f, kSettle, &lost_tiles); // never reaches the client
	check(!lost_tiles.tiles.empty(), "the lost layer carried tiles");
	t.repair(lost_tiles);
	check(t.has_pending_work(), "its tiles are pending again");
	plane.apply(pump(t, f, kSettle + 16'000));
	check(plane.count_set() == (size_t)kW * kH && plane.exact_where_set(f), "and are sent again");

	// A lost clear: the client still shows the old tile until it's re-sent.
	f.poke(40, 5); // tile (2, 0)
	shade::TileEmission lost_clear;
	process(t, f, kSettle + 20'000, false, nullptr, &lost_clear); // never reaches the client
	check(lost_clear.clears.size() == 1, "the lost layer carried a clear");
	t.repair(lost_clear);
	gdp::RefineLayer again = pump(t, f, kSettle + 21'000);
	plane.apply(again);
	check(again.clears.size() == 1, "the clear goes out again");
	check(plane.exact_where_set(f), "and nothing stale is left");
}

void scattered_clears_collapse() {
	// 64 x 64 tiles, every other one changed in a checkerboard: no two
	// adjacent, 2048 rects uncoalesced.
	const uint32_t w = 1024, h = 1024;
	shade::TileTrackerConfig config;
	config.max_tile_bytes_per_frame = SIZE_MAX;
	shade::TileTracker t;
	t.reset(w, h, config);
	Frame f(w, h);
	Plane plane(w, h);
	plane.apply(process(t, f, 0));
	plane.apply(pump(t, f, kSettle));
	check(plane.count_set() == (size_t)w * h, "the big frame settles");
	for (uint32_t ty = 0; ty < 64; ++ty) {
		for (uint32_t tx = (ty & 1); tx < 64; tx += 2) {
			f.poke(tx * 16, ty * 16);
		}
	}
	gdp::RefineLayer layer = process(t, f, kSettle + 1000);
	plane.apply(layer);
	check(layer.clears.size() <= 255, "clears fit the container");
	check(plane.exact_where_set(f), "nothing stale is left");
	plane.apply(pump(t, f, 2 * kSettle + 1000));
	check(plane.count_set() == (size_t)w * h && plane.exact_where_set(f), "and it all settles again");
}

// A payload parsed as the client would.
gdp::RefineLayer parse(const std::vector<uint8_t> &payload, size_t *base_len) {
	gdp::RefineLayer layer;
	const uint8_t *base = nullptr;
	check(gdp::refine_parse_frame(payload.data(), payload.size(), &base, base_len, &layer), "the payload parses");
	return layer;
}

void refiner() {
	shade::Refiner::Policy policy;
	policy.settle_us = 0; // everything due at once: the Refiner reads the real clock
	policy.bandwidth_percent = 0;
	shade::Refiner r;
	r.open(kW, kH, policy, 20'000'000);
	Frame f(kW, kH);
	Plane plane(kW, kH);
	const uint8_t au[] = {0, 0, 0, 1, 0x65, 0x88};
	std::vector<uint8_t> payload;
	size_t base_len = 0;
	uint64_t seq = 0;

	shade::CpuTileSource s = f.source();
	r.build(s, nullptr);
	check(r.wrap(au, sizeof au, seq++, &payload), "a frame wraps");
	gdp::RefineLayer layer = parse(payload, &base_len);
	plane.apply(layer);
	check(base_len == sizeof au, "the access unit rides whole");
	check(layer.reset, "the first payload resets the plane");
	check(layer.tiles.empty(), "a tile first seen counts as changed, even at settle 0");
	check(r.has_pending_work(), "so it is pending");
	check(r.pump(s, seq++, &payload), "and the pump sends it");
	plane.apply(parse(payload, &base_len));
	check(base_len == 0, "as a layer-only payload");
	check(plane.count_set() == (size_t)kW * kH && plane.exact_where_set(f), "settle 0: exact on the next call");
	check(!r.has_pending_work(), "nothing pending");

	// The viewer lost that payload: the reset and the tiles come again.
	r.frames_lost({0}, false);
	r.build(s, nullptr);
	check(r.wrap(au, sizeof au, seq++, &payload), "a frame wraps");
	layer = parse(payload, &base_len);
	check(layer.reset && !layer.tiles.empty(), "a lost reset is sent again, with the tiles");

	// A loss too old to name resets.
	r.frames_lost({}, true);
	r.build(s, nullptr);
	r.wrap(au, sizeof au, seq++, &payload);
	check(parse(payload, &base_len).reset, "an unknown loss resets the plane");

	// Pause: a reset, then empty layers; no layer-only payloads.
	r.set_paused(true);
	r.build(s, nullptr);
	r.wrap(au, sizeof au, seq++, &payload);
	layer = parse(payload, &base_len);
	check(layer.reset && layer.tiles.empty(), "the payload after a pause resets the plane");
	f.poke(1, 1);
	s = f.source();
	r.build(s, nullptr);
	r.wrap(au, sizeof au, seq++, &payload);
	check(parse(payload, &base_len).empty(), "paused, the layer is empty");
	check(!r.has_pending_work() && !r.pump(s, seq, &payload), "paused, the pump has nothing to do");

	// Resume: a reset, and the tiles again.
	r.set_paused(false);
	r.build(s, nullptr);
	r.wrap(au, sizeof au, seq++, &payload);
	layer = parse(payload, &base_len);
	Plane resumed(kW, kH);
	resumed.apply(layer);
	check(layer.reset, "resuming resets the plane");
	check(layer.tiles.size() > 0, "with the tiles that didn't change while paused");
	// The one that did counts as changed, and goes out a call later.
	check(r.pump(s, seq++, &payload), "the pump sends what changed while paused");
	resumed.apply(parse(payload, &base_len));
	check(resumed.count_set() == (size_t)kW * kH && resumed.exact_where_set(f), "and refines it again");

	// A frame that never went out: its layer is given back.
	f.poke(50, 30);
	s = f.source();
	r.build(s, nullptr);
	r.drop();
	r.build(s, nullptr);
	r.wrap(au, sizeof au, seq++, &payload);
	layer = parse(payload, &base_len);
	resumed.apply(layer);
	check(resumed.count_set() == (size_t)kW * kH && resumed.exact_where_set(f),
		"a dropped frame's clear and tile are redone");
}

void layer_only_pump() {
	shade::Refiner::Policy policy;
	policy.settle_us = 20'000;
	policy.bandwidth_percent = 0;
	shade::Refiner r;
	r.open(kW, kH, policy, 20'000'000);
	Frame f(kW, kH);
	shade::CpuTileSource s = f.source();
	const uint8_t au[] = {0, 0, 0, 1, 0x65};
	std::vector<uint8_t> payload;
	r.build(s, nullptr);
	r.wrap(au, sizeof au, 0, &payload);
	check(r.has_pending_work(), "settling tiles are pending work");
	bool sent = false;
	for (int i = 0; i < 100 && !sent; ++i) {
		Sleep(1);
		sent = r.pump(s, 1, &payload);
	}
	check(sent, "the pump sends the tiles once they settle");
	size_t base_len = 99;
	gdp::RefineLayer layer = parse(payload, &base_len);
	check(base_len == 0, "as a layer-only payload");
	check(!layer.tiles.empty() && !layer.reset, "with the tiles and no reset");
	check(!r.has_pending_work(), "and then nothing is pending");
}

} // namespace

int main() {
	settles_to_exact();
	damage_holds();
	per_frame_cap();
	byte_budget();
	repair_redoes_a_lost_layer();
	scattered_clears_collapse();
	refiner();
	layer_only_pump();
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	printf("ok\n");
	return 0;
}
