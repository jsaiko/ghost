// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/capture/cursor_convert.hpp"

#include "gdp/framing.hpp" // kMaxCursorDim

#include <cstring>

namespace shade {

namespace {

// Per-pixel kind while converting: an image pixel, a transparent one, or
// one that inverts the screen under it.
enum : uint8_t { kTransparent = 0, kOpaque = 1, kInvert = 2 };

void set_pixel(CursorImage *img, uint32_t x, uint32_t y, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
	uint8_t *p = img->bgra.data() + ((size_t)y * img->width + x) * 4;
	p[0] = b;
	p[1] = g;
	p[2] = r;
	p[3] = a;
}

// Inverting pixels -> opaque black, and every transparent pixel touching
// one -> opaque white: an outlined shape that reads on any background.
void resolve_inverts(CursorImage *img, const std::vector<uint8_t> &kind) {
	uint32_t w = img->width;
	uint32_t h = img->height;
	for (uint32_t y = 0; y < h; ++y) {
		for (uint32_t x = 0; x < w; ++x) {
			uint8_t k = kind[(size_t)y * w + x];
			if (k == kInvert) {
				set_pixel(img, x, y, 0, 0, 0, 255);
			} else if (k == kTransparent) {
				bool near_invert = false;
				for (int dy = -1; dy <= 1 && !near_invert; ++dy) {
					for (int dx = -1; dx <= 1; ++dx) {
						int nx = (int)x + dx;
						int ny = (int)y + dy;
						if (nx >= 0 && ny >= 0 && nx < (int)w && ny < (int)h &&
							kind[(size_t)ny * w + nx] == kInvert) {
							near_invert = true;
							break;
						}
					}
				}
				if (near_invert) {
					set_pixel(img, x, y, 255, 255, 255, 255);
				}
			}
		}
	}
}

} // namespace

bool cursor_from_dxgi(const DXGI_OUTDUPL_POINTER_SHAPE_INFO &info, const uint8_t *data, CursorImage *out) {
	uint32_t w = info.Width;
	uint32_t h = info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME ? info.Height / 2 : info.Height;
	if (w == 0 || h == 0 || w > gdp::kMaxCursorDim || h > gdp::kMaxCursorDim) {
		return false;
	}
	CursorImage img;
	img.width = w;
	img.height = h;
	img.hotspot_x = info.HotSpot.x < 0 ? 0 : (uint32_t)info.HotSpot.x;
	img.hotspot_y = info.HotSpot.y < 0 ? 0 : (uint32_t)info.HotSpot.y;
	img.bgra.assign((size_t)w * h * 4, 0);
	std::vector<uint8_t> kind((size_t)w * h, kTransparent);
	bool any_invert = false;

	switch (info.Type) {
	case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR:
		// 32-bit BGRA with straight alpha.
		for (uint32_t y = 0; y < h; ++y) {
			const uint8_t *row = data + (size_t)y * info.Pitch;
			for (uint32_t x = 0; x < w; ++x) {
				const uint8_t *s = row + x * 4;
				uint32_t a = s[3];
				set_pixel(&img, x, y, (uint8_t)(s[0] * a / 255), (uint8_t)(s[1] * a / 255),
					(uint8_t)(s[2] * a / 255), (uint8_t)a);
			}
		}
		break;
	case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR:
		// 32-bit BGRA whose alpha byte is a mask: 0 draws the colour, 0xFF
		// XORs it into the screen (black there is a no-op: transparent).
		for (uint32_t y = 0; y < h; ++y) {
			const uint8_t *row = data + (size_t)y * info.Pitch;
			for (uint32_t x = 0; x < w; ++x) {
				const uint8_t *s = row + x * 4;
				if (s[3] == 0) {
					set_pixel(&img, x, y, s[0], s[1], s[2], 255);
					kind[(size_t)y * w + x] = kOpaque;
				} else if (s[0] | s[1] | s[2]) {
					kind[(size_t)y * w + x] = kInvert;
					any_invert = true;
				}
			}
		}
		break;
	case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME:
		// 1 bpp AND mask rows, then XOR mask rows: AND 1 XOR 0 transparent,
		// 0 0 black, 0 1 white, 1 1 invert.
		for (uint32_t y = 0; y < h; ++y) {
			const uint8_t *and_row = data + (size_t)y * info.Pitch;
			const uint8_t *xor_row = data + (size_t)(y + h) * info.Pitch;
			for (uint32_t x = 0; x < w; ++x) {
				uint8_t bit = (uint8_t)(0x80 >> (x & 7));
				bool and_bit = (and_row[x / 8] & bit) != 0;
				bool xor_bit = (xor_row[x / 8] & bit) != 0;
				if (!and_bit) {
					uint8_t c = xor_bit ? 255 : 0;
					set_pixel(&img, x, y, c, c, c, 255);
					kind[(size_t)y * w + x] = kOpaque;
				} else if (xor_bit) {
					kind[(size_t)y * w + x] = kInvert;
					any_invert = true;
				}
			}
		}
		break;
	default:
		return false;
	}
	if (any_invert) {
		resolve_inverts(&img, kind);
	}
	*out = std::move(img);
	return true;
}

bool cursor_from_hcursor(HCURSOR cursor, CursorImage *out) {
	ICONINFO ii{};
	if (!cursor || !GetIconInfo(cursor, &ii)) {
		return false;
	}
	BITMAP mask{};
	GetObjectW(ii.hbmMask, sizeof mask, &mask);
	uint32_t w = (uint32_t)mask.bmWidth;
	uint32_t h = ii.hbmColor ? (uint32_t)mask.bmHeight : (uint32_t)mask.bmHeight / 2;
	uint32_t hot_x = ii.xHotspot;
	uint32_t hot_y = ii.yHotspot;
	if (ii.hbmMask) {
		DeleteObject(ii.hbmMask);
	}
	if (ii.hbmColor) {
		DeleteObject(ii.hbmColor);
	}
	if (w == 0 || h == 0 || w > gdp::kMaxCursorDim || h > gdp::kMaxCursorDim) {
		return false;
	}

	// Draw the cursor over black and over white: where the two agree the
	// pixel is opaque, where they differ by the full range it is
	// transparent, in between partially covered -- and where black came out
	// brighter than white, the cursor inverted the screen.
	BITMAPINFO bi{};
	bi.bmiHeader.biSize = sizeof bi.bmiHeader;
	bi.bmiHeader.biWidth = (LONG)w;
	bi.bmiHeader.biHeight = -(LONG)h; // top-down
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	HDC screen = GetDC(nullptr);
	HDC dc = CreateCompatibleDC(screen);
	void *bits = nullptr;
	HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
	ReleaseDC(nullptr, screen);
	if (!dc || !dib) {
		if (dib) {
			DeleteObject(dib);
		}
		if (dc) {
			DeleteDC(dc);
		}
		return false;
	}
	HGDIOBJ old = SelectObject(dc, dib);
	size_t bytes = (size_t)w * h * 4;
	std::vector<uint8_t> on_black(bytes), on_white(bytes);
	memset(bits, 0x00, bytes);
	DrawIconEx(dc, 0, 0, cursor, (int)w, (int)h, 0, nullptr, DI_NORMAL);
	GdiFlush();
	memcpy(on_black.data(), bits, bytes);
	memset(bits, 0xff, bytes);
	DrawIconEx(dc, 0, 0, cursor, (int)w, (int)h, 0, nullptr, DI_NORMAL);
	GdiFlush();
	memcpy(on_white.data(), bits, bytes);
	SelectObject(dc, old);
	DeleteObject(dib);
	DeleteDC(dc);

	CursorImage img;
	img.width = w;
	img.height = h;
	img.hotspot_x = hot_x;
	img.hotspot_y = hot_y;
	img.bgra.assign(bytes, 0);
	std::vector<uint8_t> kind((size_t)w * h, kTransparent);
	bool any_invert = false;
	for (size_t i = 0; i < (size_t)w * h; ++i) {
		const uint8_t *b = &on_black[i * 4];
		const uint8_t *wh = &on_white[i * 4];
		int diff = (int)wh[1] - (int)b[1]; // green: 255 transparent, 0 opaque
		if (diff < 0) {
			kind[i] = kInvert;
			any_invert = true;
			continue;
		}
		int alpha = 255 - diff;
		if (alpha <= 0) {
			continue;
		}
		// Over black, a premultiplied pixel comes out as itself.
		uint8_t *d = &img.bgra[i * 4];
		d[0] = b[0];
		d[1] = b[1];
		d[2] = b[2];
		d[3] = (uint8_t)alpha;
		kind[i] = kOpaque;
	}
	if (any_invert) {
		resolve_inverts(&img, kind);
	}
	*out = std::move(img);
	return true;
}

void CursorPoller::reset() {
	last_cursor_ = nullptr;
	last_visible_ = false;
	last_pos_ = {-1, -1};
}

void CursorPoller::poll(POINT origin, CursorImage *cursor, CaptureResult *result) {
	CURSORINFO ci{sizeof ci};
	if (!GetCursorInfo(&ci)) {
		return;
	}
	bool visible = (ci.flags & CURSOR_SHOWING) != 0;
	if (visible && ci.hCursor != last_cursor_) {
		CursorImage img;
		if (cursor_from_hcursor(ci.hCursor, &img)) {
			*cursor = std::move(img);
			result->cursor_shape_changed = true;
		}
		last_cursor_ = ci.hCursor;
	}
	POINT pos{ci.ptScreenPos.x - origin.x, ci.ptScreenPos.y - origin.y};
	if (visible != last_visible_ || pos.x != last_pos_.x || pos.y != last_pos_.y) {
		result->cursor_moved = true;
		result->cursor_visible = visible;
		// GetCursorInfo reports the hotspot's position; Desktop Duplication
		// reports the image's top-left. The pipeline works in hotspot terms.
		result->cursor_x = pos.x;
		result->cursor_y = pos.y;
		last_visible_ = visible;
		last_pos_ = pos;
	}
}

} // namespace shade
