// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Where the session's pictures come from. One output (gdp-spec.md §6.2:
// one per session in this version), captured as BGRA with the pointer
// left out (§7.4: the client draws it) and reported separately.
//
// Implementations: DXGI Desktop Duplication (dxgi_duplication.hpp), the
// fast path, and GDI (gdi_capture.hpp), which works in sessions that
// Desktop Duplication refuses. On a shared host the source will be
// ghost-idd's swap chain instead; nothing above this interface changes.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace shade {

// A pointer image as CursorShape carries it (gdp-spec.md §7.4): rows top
// to bottom, B, G, R, A bytes, alpha premultiplied. 0x0 means none.
struct CursorImage {
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t hotspot_x = 0;
	uint32_t hotspot_y = 0;
	std::vector<uint8_t> bgra;
};

struct CaptureResult {
	bool new_image = false;            // image() changed since the last capture()
	bool cursor_shape_changed = false; // cursor() changed
	bool cursor_moved = false;         // cursor_visible/x/y below are new
	bool cursor_visible = false;
	int cursor_x = 0; // output pixels, the hotspot's position
	int cursor_y = 0;
};

class FrameSource {
public:
	enum class Status {
		kOk,      // `result` says what changed (maybe nothing)
		kTimeout, // nothing changed within the timeout
		kLost,    // the source must be reopened (a desktop switch, a mode change)
		kFailed,  // the source is unusable
	};

	virtual ~FrameSource() = default;

	virtual const char *name() const = 0;
	virtual bool open(std::string *error) = 0;
	// Waits up to `timeout_ms` for the desktop or the pointer to change.
	virtual Status capture(int timeout_ms, CaptureResult *result) = 0;
	// The output in virtual-desktop coordinates, for input mapping.
	virtual RECT output_rect() const = 0;

	// The latest picture, valid until the next capture().
	int width() const { return width_; }
	int height() const { return height_; }
	int stride() const { return width_ * 4; }
	const uint8_t *image() const { return image_.data(); }
	bool has_image() const { return has_image_; }
	const CursorImage &cursor() const { return cursor_; }

protected:
	int width_ = 0;
	int height_ = 0;
	bool has_image_ = false;
	std::vector<uint8_t> image_;
	CursorImage cursor_;
};

} // namespace shade
