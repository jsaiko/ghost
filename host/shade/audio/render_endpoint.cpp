// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "render_endpoint.hpp"

#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>

#include <cmath>
#include <cstring>
#include <new>

#include "audio_log.hpp"

namespace ghost_audio {

namespace {

constexpr HNSTIME kHnsPerSecond = 10'000'000;

int64_t qpc_hns()
{
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<int64_t>(static_cast<double>(now.QuadPart) * kHnsPerSecond / freq.QuadPart);
}

}  // namespace

RenderEndpoint* RenderEndpoint::create(unsigned long session)
{
    // MMDevAPI unloads this DLL once none of the enumerator's objects are
    // left, which the engine's hold on an endpoint doesn't count against:
    // it would call into an unloaded DLL. Kept loaded for good, then, in
    // the process that takes an endpoint (the audio engine).
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&RenderEndpoint::create), &self);
    auto* e = new (std::nothrow) RenderEndpoint(session);
    if (e && !e->buffer_) {
        e->Release();
        return nullptr;
    }
    return e;
}

RenderEndpoint::RenderEndpoint(unsigned long session) : session_(session)
{
    buffer_frames_ = kRate;
    size_t bytes = buffer_frames_ * kChannels * sizeof(float);
    // Locked: the real-time thread writes it.
    buffer_ = static_cast<float*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (buffer_) {
        VirtualLock(buffer_, bytes);
    }
    // The engine passes the session it plays for; a process in the
    // session itself, "this one".
    if (session_ == 0xFFFFFFFF) {
        ProcessIdToSessionId(GetCurrentProcessId(), &session_);
    }
    map_ring();
    stop_service_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    service_thread_ = CreateThread(
        nullptr, 0,
        [](void* self) -> DWORD {
            static_cast<RenderEndpoint*>(self)->service_loop();
            return 0;
        },
        this, 0, nullptr);
    AUDIO_LOG(L"render endpoint %p: created for session %lu%s", this, session_,
              ring_.load() ? L"" : L", no ring yet (no shade-session)");
}

RenderEndpoint::~RenderEndpoint()
{
    SetEvent(stop_service_);
    if (service_thread_) {
        WaitForSingleObject(service_thread_, INFINITE);
        CloseHandle(service_thread_);
    }
    CloseHandle(stop_service_);
    if (RingHeader* r = ring_.exchange(nullptr)) {
        UnmapViewOfFile(r);
    }
    if (mapping_) {
        CloseHandle(mapping_);
    }
    if (buffer_) {
        VirtualFree(buffer_, 0, MEM_RELEASE);
    }
    AUDIO_LOG(L"render endpoint %p: released after %llu frames", this, static_cast<unsigned long long>(frames_.load()));
}

void RenderEndpoint::map_ring()
{
    if (ring_.load()) {
        return;
    }
    wchar_t name[64];
    ring_name(name, session_);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
    if (!mapping) {
        return;
    }
    auto* r = static_cast<RingHeader*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kRingBytes));
    if (!r || r->magic != kRingMagic || r->rate != kRingRate || r->channels != kRingChannels ||
        r->frames != kRingFrames) {
        AUDIO_LOG(L"render endpoint %p: %s is not a ring of ours", this, name);
        if (r) {
            UnmapViewOfFile(r);
        }
        CloseHandle(mapping);
        return;
    }
    // The real-time thread writes it; locked if the working set allows.
    VirtualLock(r, kRingBytes);
    mapping_ = mapping;
    ring_.store(r, std::memory_order_release);
    AUDIO_LOG(L"render endpoint %p: writing to %s", this, name);
}

void RenderEndpoint::service_loop()
{
    uint64_t last_frames = 0;
    int ticks = 0;
    while (WaitForSingleObject(stop_service_, 500) == WAIT_TIMEOUT) {
        // shade-session may start after the session's audio does.
        map_ring();
        if (++ticks % 4 != 0) {
            continue;
        }
        uint64_t frames = frames_.load();
        if (frames == last_frames) {
            continue;
        }
        AUDIO_LOG(L"render endpoint %p: %llu frames (%llu new), %llu passes, %llu silent, peak %.3f", this,
                  static_cast<unsigned long long>(frames), static_cast<unsigned long long>(frames - last_frames),
                  static_cast<unsigned long long>(passes_.load()), static_cast<unsigned long long>(silent_passes_.load()),
                  peak_milli_.exchange(0) / 1000.0);
        last_frames = frames;
    }
}

HRESULT RenderEndpoint::QueryInterface(REFIID riid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioEndpoint)) {
        *out = static_cast<IAudioEndpoint*>(this);
    } else if (riid == __uuidof(IAudioEndpointRT)) {
        *out = static_cast<IAudioEndpointRT*>(this);
    } else if (riid == __uuidof(IAudioOutputEndpointRT)) {
        *out = static_cast<IAudioOutputEndpointRT*>(this);
    } else if (riid == __uuidof(IAudioDeviceEndpoint)) {
        *out = static_cast<IAudioDeviceEndpoint*>(this);
    } else if (riid == __uuidof(IAudioEndpointControl)) {
        *out = static_cast<IAudioEndpointControl*>(this);
    } else {
        wchar_t iid[64];
        StringFromGUID2(riid, iid, 64);
        AUDIO_LOG(L"render endpoint %p: QueryInterface(%s): no", this, iid);
        *out = nullptr;
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

ULONG RenderEndpoint::AddRef()
{
    return ++refs_;
}

ULONG RenderEndpoint::Release()
{
    ULONG n = --refs_;
    if (n == 0) {
        delete this;
    }
    return n;
}

HRESULT RenderEndpoint::GetFrameFormat(WAVEFORMATEX** format)
{
    if (!format) {
        return E_POINTER;
    }
    auto* f = static_cast<WAVEFORMATEXTENSIBLE*>(CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE)));
    if (!f) {
        return E_OUTOFMEMORY;
    }
    *f = {};
    f->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    f->Format.nChannels = kChannels;
    f->Format.nSamplesPerSec = kRate;
    f->Format.wBitsPerSample = 32;
    f->Format.nBlockAlign = static_cast<WORD>(kChannels * sizeof(float));
    f->Format.nAvgBytesPerSec = kRate * f->Format.nBlockAlign;
    f->Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    f->Samples.wValidBitsPerSample = 32;
    f->dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    f->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    *format = &f->Format;
    return S_OK;
}

HRESULT RenderEndpoint::GetFramesPerPacket(UINT32* frames)
{
    if (!frames) {
        return E_POINTER;
    }
    *frames = frames_per_packet_;
    return S_OK;
}

HRESULT RenderEndpoint::GetLatency(HNSTIME* latency)
{
    if (!latency) {
        return E_POINTER;
    }
    *latency = 0;
    return S_OK;
}

HRESULT RenderEndpoint::SetStreamFlags(DWORD)
{
    return S_OK;
}

HRESULT RenderEndpoint::SetEventHandle(HANDLE event)
{
    event_ = event;
    return S_OK;
}

void RenderEndpoint::GetCurrentPadding(HNSTIME* padding, AE_CURRENT_POSITION* position)
{
    // Nothing waits here: what the engine writes is taken at once.
    if (padding) {
        *padding = 0;
    }
    if (position) {
        position->u64DevicePosition = frames_.load(std::memory_order_relaxed);
        position->u64StreamPosition = position->u64DevicePosition;
        position->u64PaddingFrames = 0;
        position->hnsQPCPosition = qpc_hns();
        position->f32FramesPerSecond = static_cast<FLOAT32>(kRate);
        position->Flag = POSITION_CONTINUOUS;
    }
}

void RenderEndpoint::ProcessingComplete() {}

HRESULT RenderEndpoint::SetPinInactive()
{
    return S_OK;
}

HRESULT RenderEndpoint::SetPinActive()
{
    return S_OK;
}

UINT_PTR RenderEndpoint::GetOutputDataPointer(UINT32 frames, AE_CURRENT_POSITION* timestamp)
{
    // Never more than GetFramesPerPacket's, which the buffer holds.
    (void)frames;
    (void)timestamp;
    return reinterpret_cast<UINT_PTR>(buffer_);
}

void RenderEndpoint::ReleaseOutputDataPointer(const APO_CONNECTION_PROPERTY* property)
{
    if (!property) {
        return;
    }
    uint32_t frames = property->u32ValidFrameCount;
    if (frames > buffer_frames_) {
        frames = static_cast<uint32_t>(buffer_frames_);
    }
    passes_.fetch_add(1, std::memory_order_relaxed);
    frames_.fetch_add(frames, std::memory_order_relaxed);
    bool silent = property->u32BufferFlags == BUFFER_SILENT;
    const float* p = reinterpret_cast<const float*>(property->pBuffer);

    // Into the ring, silence too: the reader keeps time by it.
    if (RingHeader* r = ring_.load(std::memory_order_acquire)) {
        uint64_t w = r->write.load(std::memory_order_relaxed);
        float* samples = ring_samples(r);
        for (uint32_t done = 0; done < frames;) {
            uint32_t at = static_cast<uint32_t>((w + done) % kRingFrames);
            uint32_t n = frames - done;
            if (n > kRingFrames - at) {
                n = kRingFrames - at;
            }
            size_t bytes = size_t{n} * kChannels * sizeof(float);
            if (silent) {
                std::memset(samples + size_t{at} * kChannels, 0, bytes);
            } else {
                std::memcpy(samples + size_t{at} * kChannels, p + size_t{done} * kChannels, bytes);
            }
            done += n;
        }
        r->write.store(w + frames, std::memory_order_release);
    }

    if (silent) {
        silent_passes_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    float peak = 0;
    for (size_t i = 0; i < static_cast<size_t>(frames) * kChannels; ++i) {
        float a = std::fabs(p[i]);
        if (a > peak) {
            peak = a;
        }
    }
    uint32_t milli = static_cast<uint32_t>(peak * 1000);
    uint32_t old = peak_milli_.load(std::memory_order_relaxed);
    while (milli > old && !peak_milli_.compare_exchange_weak(old, milli, std::memory_order_relaxed)) {
    }
}

void RenderEndpoint::PulseEndpoint()
{
    if (event_) {
        SetEvent(event_);
    }
}

HRESULT RenderEndpoint::SetBuffer(HNSTIME max_period, UINT32 latency_coefficient)
{
    uint64_t frames = static_cast<uint64_t>(max_period) * kRate / kHnsPerSecond;
    if (frames > 0 && frames <= buffer_frames_) {
        frames_per_packet_ = static_cast<uint32_t>(frames);
    }
    AUDIO_LOG(L"render endpoint %p: SetBuffer(period %lld hns, latency coefficient %u): %u frames a packet", this,
              max_period, latency_coefficient, frames_per_packet_);
    return S_OK;
}

HRESULT RenderEndpoint::GetRTCaps(BOOL* rt_capable)
{
    if (!rt_capable) {
        return E_POINTER;
    }
    *rt_capable = FALSE;
    return S_OK;
}

HRESULT RenderEndpoint::GetEventDrivenCapable(BOOL* event_capable)
{
    if (!event_capable) {
        return E_POINTER;
    }
    *event_capable = FALSE;
    return S_OK;
}

HRESULT RenderEndpoint::WriteExclusiveModeParametersToSharedMemory(UINT_PTR, HNSTIME, HNSTIME, UINT32, UINT32*,
                                                                   UINT_PTR*)
{
    AUDIO_LOG(L"render endpoint %p: WriteExclusiveModeParametersToSharedMemory: not supported", this);
    return E_NOTIMPL;
}

HRESULT RenderEndpoint::Start()
{
    started_ = true;
    return S_OK;
}

HRESULT RenderEndpoint::Reset()
{
    return S_OK;
}

HRESULT RenderEndpoint::Stop()
{
    started_ = false;
    return S_OK;
}

}  // namespace ghost_audio
