// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/capture/gdi_capture.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "session/capture/cursor_convert.hpp"

#include <cstring>

namespace shade {

GdiCaptureSource::~GdiCaptureSource() {
	release();
}

void GdiCaptureSource::release() {
	if (mem_dc_) {
		if (old_bitmap_) {
			SelectObject(mem_dc_, old_bitmap_);
		}
		DeleteDC(mem_dc_);
		mem_dc_ = nullptr;
	}
	if (dib_) {
		DeleteObject(dib_);
		dib_ = nullptr;
	}
	if (screen_dc_) {
		ReleaseDC(nullptr, screen_dc_);
		screen_dc_ = nullptr;
	}
	old_bitmap_ = nullptr;
	bits_ = nullptr;
}

bool GdiCaptureSource::open(std::string *error) {
	release();
	attach_to_input_desktop();
	HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFO mi{sizeof mi};
	if (!GetMonitorInfoW(primary, &mi)) {
		*error = "GetMonitorInfo: " + win_error_text(GetLastError());
		return false;
	}
	rect_ = mi.rcMonitor;
	width_ = rect_.right - rect_.left;
	height_ = rect_.bottom - rect_.top;

	screen_dc_ = GetDC(nullptr);
	mem_dc_ = CreateCompatibleDC(screen_dc_);
	BITMAPINFO bi{};
	bi.bmiHeader.biSize = sizeof bi.bmiHeader;
	bi.bmiHeader.biWidth = width_;
	bi.bmiHeader.biHeight = -height_; // top-down
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	dib_ = CreateDIBSection(screen_dc_, &bi, DIB_RGB_COLORS, &bits_, nullptr, 0);
	if (!screen_dc_ || !mem_dc_ || !dib_) {
		*error = "cannot set up GDI capture: " + win_error_text(GetLastError());
		release();
		return false;
	}
	old_bitmap_ = SelectObject(mem_dc_, dib_);
	image_.assign((size_t)width_ * height_ * 4, 0);
	has_image_ = false;
	cursor_poller_.reset();
	SHADE_LOG_INFO("capturing the primary monitor (%dx%d at %ld,%ld) with GDI", width_, height_, rect_.left,
		rect_.top);
	return true;
}

FrameSource::Status GdiCaptureSource::capture(int timeout_ms, CaptureResult *result) {
	*result = {};
	if (!mem_dc_) {
		return Status::kLost;
	}
	// GDI can't wait for change: the timeout is the polling interval.
	if (timeout_ms > 0) {
		Sleep((DWORD)timeout_ms);
	}
	HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFO mi{sizeof mi};
	if (GetMonitorInfoW(primary, &mi) && !EqualRect(&mi.rcMonitor, &rect_)) {
		return Status::kLost; // the monitor changed mode or position
	}
	if (!BitBlt(mem_dc_, 0, 0, width_, height_, screen_dc_, rect_.left, rect_.top, SRCCOPY | CAPTUREBLT)) {
		// Fails while another desktop has input: reopened on it, when this
		// process may (it runs as SYSTEM); nothing to show until it goes
		// otherwise.
		if (input_desktop_changed()) {
			return Status::kLost;
		}
		cursor_poller_.poll(POINT{rect_.left, rect_.top}, &cursor_, result);
		return result->cursor_moved || result->cursor_shape_changed ? Status::kOk : Status::kTimeout;
	}
	GdiFlush();
	size_t bytes = (size_t)width_ * height_ * 4;
	if (!has_image_ || memcmp(bits_, image_.data(), bytes) != 0) {
		memcpy(image_.data(), bits_, bytes);
		has_image_ = true;
		result->new_image = true;
	}
	cursor_poller_.poll(POINT{rect_.left, rect_.top}, &cursor_, result);
	return result->new_image || result->cursor_moved || result->cursor_shape_changed ? Status::kOk
																					  : Status::kTimeout;
}

} // namespace shade
