// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The session's output device as the audio engine sees it: what audiodg
// writes the session's mix into, a processing pass at a time
// (IAudioOutputEndpointRT), on the engine's own timer. Its format is the
// engine's own, 32-bit float, 48 kHz stereo.
//
// The real-time methods (GetOutputDataPointer, ReleaseOutputDataPointer,
// GetCurrentPadding, ...) must not block or touch paged memory: they only
// work on a locked buffer, the ring and atomics. A thread of its own maps
// the session's ring (audio_ring.h), and logs what they count.
#pragma once

#include <windows.h>

#include <AudioEngineEndpoint.h>

#include "audio_ring.h"

#include <atomic>
#include <cstdint>

namespace ghost_audio {

constexpr uint32_t kRate = kRingRate;
constexpr uint32_t kChannels = kRingChannels;

class RenderEndpoint final : public IAudioEndpoint,
                             public IAudioEndpointRT,
                             public IAudioOutputEndpointRT,
                             public IAudioDeviceEndpoint,
                             public IAudioEndpointControl {
public:
    // For Windows session `session`, whose ring it writes to.
    static RenderEndpoint* create(unsigned long session);

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IAudioEndpoint
    HRESULT STDMETHODCALLTYPE GetFrameFormat(WAVEFORMATEX** format) override;
    HRESULT STDMETHODCALLTYPE GetFramesPerPacket(UINT32* frames) override;
    HRESULT STDMETHODCALLTYPE GetLatency(HNSTIME* latency) override;
    HRESULT STDMETHODCALLTYPE SetStreamFlags(DWORD flags) override;
    HRESULT STDMETHODCALLTYPE SetEventHandle(HANDLE event) override;

    // IAudioEndpointRT
    void STDMETHODCALLTYPE GetCurrentPadding(HNSTIME* padding, AE_CURRENT_POSITION* position) override;
    void STDMETHODCALLTYPE ProcessingComplete() override;
    HRESULT STDMETHODCALLTYPE SetPinInactive() override;
    HRESULT STDMETHODCALLTYPE SetPinActive() override;

    // IAudioOutputEndpointRT
    UINT_PTR STDMETHODCALLTYPE GetOutputDataPointer(UINT32 frames, AE_CURRENT_POSITION* timestamp) override;
    void STDMETHODCALLTYPE ReleaseOutputDataPointer(const APO_CONNECTION_PROPERTY* property) override;
    void STDMETHODCALLTYPE PulseEndpoint() override;

    // IAudioDeviceEndpoint
    HRESULT STDMETHODCALLTYPE SetBuffer(HNSTIME max_period, UINT32 latency_coefficient) override;
    HRESULT STDMETHODCALLTYPE GetRTCaps(BOOL* rt_capable) override;
    HRESULT STDMETHODCALLTYPE GetEventDrivenCapable(BOOL* event_capable) override;
    HRESULT STDMETHODCALLTYPE WriteExclusiveModeParametersToSharedMemory(UINT_PTR target_process, HNSTIME period,
                                                                         HNSTIME buffer_duration,
                                                                         UINT32 latency_coefficient,
                                                                         UINT32* shared_size,
                                                                         UINT_PTR* shared_memory) override;

    // IAudioEndpointControl
    HRESULT STDMETHODCALLTYPE Start() override;
    HRESULT STDMETHODCALLTYPE Reset() override;
    HRESULT STDMETHODCALLTYPE Stop() override;

private:
    explicit RenderEndpoint(unsigned long session);
    ~RenderEndpoint();
    // Maps the session's ring once there is one, and logs what the
    // real-time thread counts; off the real-time thread.
    void service_loop();
    void map_ring();

    std::atomic<ULONG> refs_{1};
    // Room for a second of audio: more than any pass asks for.
    float* buffer_ = nullptr;
    size_t buffer_frames_ = 0;
    uint32_t frames_per_packet_ = kRate / 100;
    HANDLE event_ = nullptr;

    // Counted on the real-time thread, logged by service_loop.
    std::atomic<uint64_t> frames_{0};
    std::atomic<uint64_t> passes_{0};
    std::atomic<uint64_t> silent_passes_{0};
    std::atomic<uint32_t> peak_milli_{0};
    std::atomic<bool> started_{false};

    unsigned long session_;
    // The session's ring (audio_ring.h), once shade-session has made it.
    HANDLE mapping_ = nullptr;
    std::atomic<RingHeader*> ring_{nullptr};

    HANDLE stop_service_ = nullptr;
    HANDLE service_thread_ = nullptr;
};

}  // namespace ghost_audio
