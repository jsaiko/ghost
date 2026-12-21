// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Desktop Duplication (IDXGIOutputDuplication) of the primary output. It
// wakes only when the desktop or the pointer changes, and reports the
// pointer's shape and position separately from the picture. Frames are
// read back to system memory for the software encoder; a hardware encoder
// will take the texture directly.
#pragma once

#include "session/capture/cursor_convert.hpp"
#include "session/capture/frame_source.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

namespace shade {

class DxgiDuplicationSource : public FrameSource {
public:
	~DxgiDuplicationSource() override;
	const char *name() const override { return "dxgi-duplication"; }
	bool open(std::string *error) override;
	Status capture(int timeout_ms, CaptureResult *result) override;
	RECT output_rect() const override { return rect_; }

private:
	bool reports_damage() const override { return true; }
	bool read_back(ID3D11Texture2D *texture);
	// Unmaps the staging texture the picture is read from, if any.
	void release_picture();
	// The frame's move and dirty rects, into the damage.
	void read_damage(UINT metadata_size);
	void read_pointer_shape(UINT size);

	Microsoft::WRL::ComPtr<ID3D11Device> device_;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
	Microsoft::WRL::ComPtr<IDXGIOutputDuplication> dup_;
	// Two readback textures, taking turns: the picture is read straight
	// from the one mapped (FrameSource::pixels_), until the next frame is
	// copied into the other.
	Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_[2];
	int mapped_ = -1; // which staging_ is mapped, -1 none
	RECT rect_{};
	std::vector<uint8_t> shape_buf_;
	std::vector<uint8_t> metadata_buf_;
	// When the desktop was last asked to repaint while there was no image
	// yet (capture()); 0 never.
	ULONGLONG last_nudge_ms_ = 0;
	// Whether Desktop Duplication has reported the pointer since open().
	// It never does for a remote session's display (ghost-idd's), where
	// the pointer is the remoting protocol's to draw; until it does, the
	// pointer is polled.
	bool reports_pointer_ = false;
	CursorPoller cursor_poller_;
};

} // namespace shade
