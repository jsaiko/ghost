// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Windows pointer images to CursorImage (premultiplied BGRA). Windows has
// pointers that invert what is under them (the text I-beam, most
// monochrome cursors), which a client drawing an overlay can't do: those
// pixels become black with a white outline, visible on any background.
#pragma once

#include "session/capture/frame_source.hpp"

#include <dxgi1_2.h>

namespace shade {

// A Desktop Duplication pointer shape (any of its three types).
bool cursor_from_dxgi(const DXGI_OUTDUPL_POINTER_SHAPE_INFO &info, const uint8_t *data, CursorImage *out);

// An HCURSOR, rendered through GDI (the GDI capture path).
bool cursor_from_hcursor(HCURSOR cursor, CursorImage *out);

// The pointer as GetCursorInfo sees it, for sources that get no pointer
// from the system: GDI capture, and Desktop Duplication of a remote
// session's display, which leaves the pointer to the remoting protocol.
class CursorPoller {
public:
	void reset();
	// Fills in `result`'s cursor fields, and `*cursor` when the shape
	// changed, with what changed since the last poll. `origin` is the
	// output's top-left on the virtual desktop.
	void poll(POINT origin, CursorImage *cursor, CaptureResult *result);

private:
	HCURSOR last_cursor_ = nullptr;
	bool last_visible_ = false;
	POINT last_pos_{-1, -1};
};

} // namespace shade
