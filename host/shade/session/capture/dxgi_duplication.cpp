// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/capture/dxgi_duplication.hpp"

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "session/capture/cursor_convert.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace shade {

namespace {

// How often a polled pointer is looked at: a little faster than 60 fps.
constexpr int kPointerPollMs = 8;

} // namespace

DxgiDuplicationSource::~DxgiDuplicationSource() {
	release_picture();
}

void DxgiDuplicationSource::release_picture() {
	if (mapped_ >= 0) {
		context_->Unmap(staging_[mapped_].Get(), 0);
		mapped_ = -1;
	}
	pixels_ = nullptr;
	pixels_stride_ = 0;
}

bool DxgiDuplicationSource::open(std::string *error) {
	release_picture();
	dup_.Reset();
	staging_[0].Reset();
	staging_[1].Reset();
	context_.Reset();
	device_.Reset();

	// Duplication captures only the input desktop, and only from a thread
	// on it: Winlogon (sign-in, the lock screen, UAC) as well as Default
	// when this runs as SYSTEM, Default alone otherwise.
	attach_to_input_desktop();

	ComPtr<IDXGIFactory1> factory;
	HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
	if (FAILED(hr)) {
		*error = "CreateDXGIFactory1: " + hresult_text(hr);
		return false;
	}

	// Every output on the desktop, the primary monitor's first.
	HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
	struct Candidate {
		ComPtr<IDXGIAdapter1> adapter;
		ComPtr<IDXGIOutput> output;
		DXGI_OUTPUT_DESC desc;
	};
	std::vector<Candidate> candidates;
	ComPtr<IDXGIAdapter1> adapter;
	for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
		ComPtr<IDXGIOutput> output;
		for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
			DXGI_OUTPUT_DESC desc;
			if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
				Candidate c{adapter, output, desc};
				if (desc.Monitor == primary) {
					candidates.insert(candidates.begin(), c);
				} else {
					candidates.push_back(c);
				}
			}
			output.Reset();
		}
		adapter.Reset();
	}
	if (candidates.empty()) {
		*error = "no display output is attached to this desktop";
		return false;
	}

	std::string last_error;
	for (Candidate &c : candidates) {
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11DeviceContext> context;
		static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
			D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
		hr = D3D11CreateDevice(c.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
			levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, nullptr, &context);
		if (FAILED(hr)) {
			last_error = "D3D11CreateDevice: " + hresult_text(hr);
			continue;
		}
		ComPtr<IDXGIOutput1> output1;
		if (FAILED(c.output.As(&output1))) {
			last_error = "IDXGIOutput1 unavailable";
			continue;
		}
		ComPtr<IDXGIOutputDuplication> dup;
		hr = output1->DuplicateOutput(device.Get(), &dup);
		if (FAILED(hr)) {
			last_error = "DuplicateOutput: " + hresult_text(hr);
			continue;
		}
		DXGI_ADAPTER_DESC1 ad;
		c.adapter->GetDesc1(&ad);
		device_ = device;
		context_ = context;
		dup_ = dup;
		rect_ = c.desc.DesktopCoordinates;
		width_ = rect_.right - rect_.left;
		height_ = rect_.bottom - rect_.top;
		has_image_ = false;
		damage_.clear();
		damage_unknown_ = false;
		reports_pointer_ = false;
		cursor_poller_.reset();
		SHADE_LOG_INFO("capturing %ls (%dx%d at %ld,%ld) on %ls with Desktop Duplication", c.desc.DeviceName,
			width_, height_, rect_.left, rect_.top, ad.Description);
		return true;
	}
	*error = last_error;
	return false;
}

FrameSource::Status DxgiDuplicationSource::capture(int timeout_ms, CaptureResult *result) {
	*result = {};
	if (!dup_) {
		return Status::kLost;
	}
	if (timeout_ms < 0) {
		timeout_ms = 0;
	}
	if (!reports_pointer_) {
		// A polled pointer moves without waking AcquireNextFrame: poll it
		// often enough to follow it smoothly.
		timeout_ms = std::min(timeout_ms, kPointerPollMs);
	}
	DXGI_OUTDUPL_FRAME_INFO info{};
	ComPtr<IDXGIResource> resource;
	HRESULT hr = dup_->AcquireNextFrame((UINT)timeout_ms, &info, &resource);
	if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
		if (!reports_pointer_) {
			cursor_poller_.poll(POINT{rect_.left, rect_.top}, &cursor_, result);
		}
		// Duplication hands over an image only when the desktop next
		// presents one, which a still desktop doesn't -- after a mode change
		// (a viewer's resize) there would be no first frame at all. Have
		// every window repaint, at most once a second, until there is one.
		ULONGLONG now = GetTickCount64();
		if (!has_image_ && now - last_nudge_ms_ >= 1000) {
			last_nudge_ms_ = now;
			RedrawWindow(nullptr, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
		}
		return result->cursor_moved || result->cursor_shape_changed ? Status::kOk : Status::kTimeout;
	}
	if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
		// A desktop switch (UAC, the lock screen), a mode change, or a
		// full-screen exclusive application took the output.
		dup_.Reset();
		return Status::kLost;
	}
	if (FAILED(hr)) {
		SHADE_LOG_ERROR("AcquireNextFrame: %s", hresult_text(hr).c_str());
		dup_.Reset();
		return Status::kFailed;
	}

	if (info.LastPresentTime.QuadPart != 0 && resource) {
		ComPtr<ID3D11Texture2D> texture;
		auto start = std::chrono::steady_clock::now();
		if (SUCCEEDED(resource.As(&texture)) && read_back(texture.Get())) {
			readback_us_ = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now() - start).count();
			result->new_image = true;
			read_damage(info.TotalMetadataBufferSize);
		}
	}
	if (info.LastMouseUpdateTime.QuadPart != 0) {
		reports_pointer_ = true;
	} else if (!reports_pointer_) {
		cursor_poller_.poll(POINT{rect_.left, rect_.top}, &cursor_, result);
	}
	if (info.PointerShapeBufferSize > 0) {
		read_pointer_shape(info.PointerShapeBufferSize);
		result->cursor_shape_changed = true;
	}
	if (info.LastMouseUpdateTime.QuadPart != 0) {
		// Desktop Duplication places the image's top-left; the pipeline
		// works with the hotspot.
		result->cursor_moved = true;
		result->cursor_visible = info.PointerPosition.Visible != FALSE;
		result->cursor_x = info.PointerPosition.Position.x + (int)cursor_.hotspot_x;
		result->cursor_y = info.PointerPosition.Position.y + (int)cursor_.hotspot_y;
	}
	dup_->ReleaseFrame();
	return Status::kOk;
}

bool DxgiDuplicationSource::read_back(ID3D11Texture2D *texture) {
	D3D11_TEXTURE2D_DESC desc;
	texture->GetDesc(&desc);
	if ((int)desc.Width != width_ || (int)desc.Height != height_) {
		// The output changed mode under us; reopening picks up the new size.
		SHADE_LOG_INFO("output is now %ux%u", desc.Width, desc.Height);
		width_ = (int)desc.Width;
		height_ = (int)desc.Height;
		release_picture();
		has_image_ = false;
		staging_[0].Reset();
		staging_[1].Reset();
	}
	int next = mapped_ == 0 ? 1 : 0;
	if (!staging_[next]) {
		D3D11_TEXTURE2D_DESC sd = desc;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.BindFlags = 0;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		sd.MiscFlags = 0;
		sd.MipLevels = 1;
		sd.ArraySize = 1;
		sd.SampleDesc.Count = 1;
		HRESULT hr = device_->CreateTexture2D(&sd, nullptr, &staging_[next]);
		if (FAILED(hr)) {
			SHADE_LOG_ERROR("cannot create the readback texture: %s", hresult_text(hr).c_str());
			return false;
		}
	}
	context_->CopyResource(staging_[next].Get(), texture);
	D3D11_MAPPED_SUBRESOURCE mapped;
	HRESULT hr = context_->Map(staging_[next].Get(), 0, D3D11_MAP_READ, 0, &mapped);
	if (FAILED(hr)) {
		SHADE_LOG_ERROR("cannot map the readback texture: %s", hresult_text(hr).c_str());
		return false;
	}
	// The picture is read where it was mapped, with no copy of 33 MB a
	// frame at 4K; the previous one stays mapped until now.
	release_picture();
	mapped_ = next;
	pixels_ = (const uint8_t *)mapped.pData;
	pixels_stride_ = (int)mapped.RowPitch;
	has_image_ = true;
	return true;
}

// The rects cover every frame the desktop composed since the last one
// acquired (AccumulatedFrames), in the output's pixels. A move rect's
// destination is repainted, and its source may be exposed; both count.
// Activity only: the tile hashes decide what changed, so a rect missed
// here costs at most a tile settling early.
void DxgiDuplicationSource::read_damage(UINT metadata_size) {
	if (metadata_size == 0) {
		return; // a new frame with nothing repainted (a pointer-only update)
	}
	metadata_buf_.resize(metadata_size);
	UINT used = 0;
	HRESULT hr = dup_->GetFrameMoveRects(metadata_size, (DXGI_OUTDUPL_MOVE_RECT *)metadata_buf_.data(), &used);
	if (FAILED(hr)) {
		SHADE_LOG_DEBUG("GetFrameMoveRects: %s", hresult_text(hr).c_str());
		damage_unknown_ = true;
		return;
	}
	auto add = [this](const RECT &r) { add_damage(DamageRect{r.left, r.top, r.right - r.left, r.bottom - r.top}); };
	const auto *moves = (const DXGI_OUTDUPL_MOVE_RECT *)metadata_buf_.data();
	for (UINT i = 0; i < used / sizeof(DXGI_OUTDUPL_MOVE_RECT); ++i) {
		const RECT &dst = moves[i].DestinationRect;
		add(dst);
		add(RECT{moves[i].SourcePoint.x, moves[i].SourcePoint.y, moves[i].SourcePoint.x + (dst.right - dst.left),
			moves[i].SourcePoint.y + (dst.bottom - dst.top)});
	}
	hr = dup_->GetFrameDirtyRects(metadata_size, (RECT *)metadata_buf_.data(), &used);
	if (FAILED(hr)) {
		SHADE_LOG_DEBUG("GetFrameDirtyRects: %s", hresult_text(hr).c_str());
		damage_unknown_ = true;
		return;
	}
	const auto *dirty = (const RECT *)metadata_buf_.data();
	for (UINT i = 0; i < used / sizeof(RECT); ++i) {
		add(dirty[i]);
	}
}

void DxgiDuplicationSource::read_pointer_shape(UINT size) {
	shape_buf_.resize(size);
	UINT required = 0;
	DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
	HRESULT hr = dup_->GetFramePointerShape(size, shape_buf_.data(), &required, &info);
	if (FAILED(hr)) {
		SHADE_LOG_DEBUG("GetFramePointerShape: %s", hresult_text(hr).c_str());
		return;
	}
	CursorImage img;
	if (cursor_from_dxgi(info, shape_buf_.data(), &img)) {
		cursor_ = std::move(img);
	} else {
		SHADE_LOG_DEBUG("pointer shape %ux%u type %u not representable", info.Width, info.Height, info.Type);
	}
}

} // namespace shade
