// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The session's microphone as the audio engine sees it: what audiodg reads
// what the session records from, a processing pass at a time
// (IAudioInputEndpointRT), on the engine's own timer. Its format is the
// engine's own, 32-bit float, 48 kHz, mono.
//
// What it gives is the viewer's microphone, which shade-session decodes
// into the session's mic ring (audio_ring.h) as it arrives off the
// network. Two clocks, then: the network's, bursty, and the engine's,
// steady. Reading starts once kTargetFrames are there and keeps about that
// far behind the writer -- a jitter buffer -- going silent and starting
// over when it runs dry, and skipping ahead when it lags too far, as the
// viewer's clock drifts from the engine's. Silence too when nothing is
// sent: no viewer, or one that has muted its microphone.
//
// The real-time methods must not block or touch paged memory, as
// RenderEndpoint's; a thread of its own maps the ring and logs.
#pragma once

#include <windows.h>

#include <AudioEngineEndpoint.h>

#include "audio_ring.h"

#include <atomic>
#include <cstdint>

namespace ghost_audio {

class CaptureEndpoint final : public IAudioEndpoint,
                              public IAudioEndpointRT,
                              public IAudioInputEndpointRT,
                              public IAudioDeviceEndpoint,
                              public IAudioEndpointControl {
public:
    // For Windows session `session`, whose mic ring it reads.
    static CaptureEndpoint* create(unsigned long session);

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

    // IAudioInputEndpointRT
    void STDMETHODCALLTYPE GetInputDataPointer(APO_CONNECTION_PROPERTY* property,
                                               AE_CURRENT_POSITION* timestamp) override;
    void STDMETHODCALLTYPE ReleaseInputDataPointer(UINT32 frames, UINT_PTR pointer) override;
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
    explicit CaptureEndpoint(unsigned long session);
    ~CaptureEndpoint();
    void service_loop();
    void map_ring();
    // Fills `frames` of buffer_ from the ring, or with silence; the
    // real-time thread's. Returns whether any of it came from the ring.
    bool fill(uint32_t frames);

    std::atomic<ULONG> refs_{1};
    // Room for a second of audio: more than any pass asks for.
    float* buffer_ = nullptr;
    size_t buffer_frames_ = 0;
    uint32_t frames_per_packet_ = kRingRate / 100;
    HANDLE event_ = nullptr;

    // The real-time thread's: where it reads the ring, and whether it has
    // enough ahead of it to (still) be reading.
    uint64_t read_ = 0;
    bool primed_ = false;
    // Set by Start(): what is in the ring by then is old.
    std::atomic<bool> resync_{true};

    // The device's clock, which the engine paces itself by: since Start(),
    // it has captured a frame every 1/48000 s, and what the engine hasn't
    // read of that is the padding. 0 while stopped.
    std::atomic<int64_t> start_hns_{0};
    std::atomic<uint64_t> start_frames_{0};
    // Frames captured and not yet read; the real-time thread's.
    uint64_t available();
    // When frame `position` was captured, in QPC hns.
    int64_t captured_at(uint64_t position) const;

    // Counted on the real-time thread, logged by service_loop.
    std::atomic<uint64_t> frames_{0};
    std::atomic<uint64_t> heard_frames_{0};
    std::atomic<uint64_t> reads_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint64_t> skips_{0};

    unsigned long session_;
    HANDLE mapping_ = nullptr;
    std::atomic<const RingHeader*> ring_{nullptr};

    HANDLE stop_service_ = nullptr;
    HANDLE service_thread_ = nullptr;
};

}  // namespace ghost_audio
