// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// GDI capture of the primary monitor: BitBlt from the screen into a DIB,
// at the frame rate it is polled at. Slower than Desktop Duplication and
// blind to change, so it compares each picture with the last and reports
// only real changes. Works in every interactive session, which is why it
// is the fallback.
#pragma once

#include "session/capture/frame_source.hpp"

namespace shade {

class GdiCaptureSource : public FrameSource {
public:
	~GdiCaptureSource() override;

	const char *name() const override { return "gdi"; }
	bool open(std::string *error) override;
	Status capture(int timeout_ms, CaptureResult *result) override;
	RECT output_rect() const override { return rect_; }

private:
	void release();
	void poll_cursor(CaptureResult *result);

	RECT rect_{};
	HDC screen_dc_ = nullptr;
	HDC mem_dc_ = nullptr;
	HBITMAP dib_ = nullptr;
	HGDIOBJ old_bitmap_ = nullptr;
	void *bits_ = nullptr;
	HCURSOR last_cursor_ = nullptr;
	bool last_visible_ = false;
	POINT last_pos_{-1, -1};
};

} // namespace shade
