// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "capture_endpoint.hpp"

#include <cstring>
#include <new>

#include "audio_log.hpp"
#include "float_format.hpp"

namespace ghost_audio {

namespace {

constexpr HNSTIME kHnsPerSecond = 10'000'000;
// How far behind the writer reading starts: three of the viewer's 10 ms
// packets, enough to ride out a LAN's jitter without a delay anyone
// hears (as wraith's microphone source).
constexpr uint64_t kTargetFrames = kRingRate * 30 / 1000;
// How far behind it may fall before it skips back to kTargetFrames: the
// viewer's clock running ahead of the engine's, or the engine pausing.
constexpr uint64_t kMaxLagFrames = kRingRate * 120 / 1000;

}  // namespace

CaptureEndpoint* CaptureEndpoint::create(unsigned long session)
{
    // As RenderEndpoint::create: the engine holds the endpoint past the
    // enumerator's objects, which is all MMDevAPI keeps the DLL loaded for.
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&CaptureEndpoint::create), &self);
    auto* e = new (std::nothrow) CaptureEndpoint(session);
    if (e && !e->buffer_) {
        e->Release();
        return nullptr;
    }
    return e;
}

CaptureEndpoint::CaptureEndpoint(unsigned long session) : session_(session)
{
    buffer_frames_ = kRingRate;
    size_t bytes = buffer_frames_ * kMicRingChannels * sizeof(float);
    // Locked: the real-time thread writes it.
    buffer_ = static_cast<float*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (buffer_) {
        VirtualLock(buffer_, bytes);
    }
    if (session_ == 0xFFFFFFFF) {
        ProcessIdToSessionId(GetCurrentProcessId(), &session_);
    }
    map_ring();
    stop_service_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    service_thread_ = CreateThread(
        nullptr, 0,
        [](void* self) -> DWORD {
            static_cast<CaptureEndpoint*>(self)->service_loop();
            return 0;
        },
        this, 0, nullptr);
    AUDIO_LOG(L"capture endpoint %p: created for session %lu%s", this, session_,
              ring_.load() ? L"" : L", no mic ring yet (no shade-session)");
}

CaptureEndpoint::~CaptureEndpoint()
{
    SetEvent(stop_service_);
    if (service_thread_) {
        WaitForSingleObject(service_thread_, INFINITE);
        CloseHandle(service_thread_);
    }
    CloseHandle(stop_service_);
    if (const RingHeader* r = ring_.exchange(nullptr)) {
        UnmapViewOfFile(r);
    }
    if (mapping_) {
        CloseHandle(mapping_);
    }
    if (buffer_) {
        VirtualFree(buffer_, 0, MEM_RELEASE);
    }
    AUDIO_LOG(L"capture endpoint %p: released after %llu frames, %llu of them heard", this,
              static_cast<unsigned long long>(frames_.load()), static_cast<unsigned long long>(heard_frames_.load()));
}

void CaptureEndpoint::map_ring()
{
    if (ring_.load()) {
        return;
    }
    wchar_t name[64];
    mic_ring_name(name, session_);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    if (!mapping) {
        return;
    }
    auto* r = static_cast<const RingHeader*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, kMicRingBytes));
    if (!r || r->magic != kMicRingMagic || r->rate != kRingRate || r->channels != kMicRingChannels ||
        r->frames != kRingFrames) {
        AUDIO_LOG(L"capture endpoint %p: %s is not a mic ring of ours", this, name);
        if (r) {
            UnmapViewOfFile(r);
        }
        CloseHandle(mapping);
        return;
    }
    // The real-time thread reads it; locked if the working set allows.
    VirtualLock(const_cast<RingHeader*>(r), kMicRingBytes);
    mapping_ = mapping;
    resync_.store(true);
    ring_.store(r, std::memory_order_release);
    AUDIO_LOG(L"capture endpoint %p: reading from %s", this, name);
}

void CaptureEndpoint::service_loop()
{
    uint64_t last_frames = 0;
    uint64_t last_heard = 0;
    int ticks = 0;
    while (WaitForSingleObject(stop_service_, 500) == WAIT_TIMEOUT) {
        // shade-session may start after the session's audio does.
        map_ring();
        if (++ticks % 4 != 0) {
            continue;
        }
        uint64_t frames = frames_.load();
        uint64_t heard = heard_frames_.load();
        // Only while something is heard: a recording of silence says nothing.
        if (heard != last_heard) {
            AUDIO_LOG(L"capture endpoint %p: %llu frames (%llu new, %llu heard) in %llu reads, %llu underruns, "
                      L"%llu skips",
                      this, static_cast<unsigned long long>(frames),
                      static_cast<unsigned long long>(frames - last_frames),
                      static_cast<unsigned long long>(heard - last_heard),
                      static_cast<unsigned long long>(reads_.load()),
                      static_cast<unsigned long long>(underruns_.load()),
                      static_cast<unsigned long long>(skips_.load()));
        }
        last_frames = frames;
        last_heard = heard;
    }
}

bool CaptureEndpoint::fill(uint32_t frames)
{
    const RingHeader* r = ring_.load(std::memory_order_acquire);
    if (!r) {
        std::memset(buffer_, 0, size_t{frames} * sizeof(float));
        return false;
    }
    uint64_t w = r->write.load(std::memory_order_acquire);
    if (resync_.exchange(false, std::memory_order_relaxed) || w < read_ || w - read_ > kRingFrames) {
        // Started anew, or a ring's worth behind: only what comes next.
        read_ = w;
        primed_ = false;
    }
    uint64_t avail = w - read_;
    if (!primed_) {
        if (avail < kTargetFrames) {
            std::memset(buffer_, 0, size_t{frames} * sizeof(float));
            return false;
        }
        primed_ = true;
    }
    if (avail > kMaxLagFrames) {
        read_ = w - kTargetFrames;
        avail = kTargetFrames;
        skips_.fetch_add(1, std::memory_order_relaxed);
    }
    uint32_t n = avail < frames ? static_cast<uint32_t>(avail) : frames;
    const float* samples = ring_samples(r);
    for (uint32_t done = 0; done < n;) {
        uint32_t at = static_cast<uint32_t>((read_ + done) % kRingFrames);
        uint32_t m = n - done;
        if (m > kRingFrames - at) {
            m = kRingFrames - at;
        }
        std::memcpy(buffer_ + done, samples + at, size_t{m} * sizeof(float));
        done += m;
    }
    read_ += n;
    if (n < frames) {
        // Ran dry: silence, and wait for kTargetFrames again.
        std::memset(buffer_ + n, 0, size_t{frames - n} * sizeof(float));
        primed_ = false;
        underruns_.fetch_add(1, std::memory_order_relaxed);
    }
    heard_frames_.fetch_add(n, std::memory_order_relaxed);
    return n > 0;
}

HRESULT CaptureEndpoint::QueryInterface(REFIID riid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioEndpoint)) {
        *out = static_cast<IAudioEndpoint*>(this);
    } else if (riid == __uuidof(IAudioEndpointRT)) {
        *out = static_cast<IAudioEndpointRT*>(this);
    } else if (riid == __uuidof(IAudioInputEndpointRT)) {
        *out = static_cast<IAudioInputEndpointRT*>(this);
    } else if (riid == __uuidof(IAudioDeviceEndpoint)) {
        *out = static_cast<IAudioDeviceEndpoint*>(this);
    } else if (riid == __uuidof(IAudioEndpointControl)) {
        *out = static_cast<IAudioEndpointControl*>(this);
    } else {
        wchar_t iid[64];
        StringFromGUID2(riid, iid, 64);
        AUDIO_LOG(L"capture endpoint %p: QueryInterface(%s): no", this, iid);
        *out = nullptr;
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

ULONG CaptureEndpoint::AddRef()
{
    return ++refs_;
}

ULONG CaptureEndpoint::Release()
{
    ULONG n = --refs_;
    if (n == 0) {
        delete this;
    }
    return n;
}

HRESULT CaptureEndpoint::GetFrameFormat(WAVEFORMATEX** format)
{
    if (!format) {
        return E_POINTER;
    }
    WAVEFORMATEXTENSIBLE* f = new_float_format(kMicRingChannels);
    if (!f) {
        return E_OUTOFMEMORY;
    }
    *format = &f->Format;
    return S_OK;
}

HRESULT CaptureEndpoint::GetFramesPerPacket(UINT32* frames)
{
    if (!frames) {
        return E_POINTER;
    }
    *frames = frames_per_packet_;
    return S_OK;
}

HRESULT CaptureEndpoint::GetLatency(HNSTIME* latency)
{
    if (!latency) {
        return E_POINTER;
    }
    *latency = static_cast<HNSTIME>(kTargetFrames * kHnsPerSecond / kRingRate);
    return S_OK;
}

HRESULT CaptureEndpoint::SetStreamFlags(DWORD)
{
    return S_OK;
}

HRESULT CaptureEndpoint::SetEventHandle(HANDLE event)
{
    event_ = event;
    return S_OK;
}

uint64_t CaptureEndpoint::available()
{
    int64_t start = start_hns_.load(std::memory_order_acquire);
    if (start == 0) {
        return 0;
    }
    int64_t elapsed = qpc_hns() - start;
    uint64_t captured = elapsed > 0 ? static_cast<uint64_t>(elapsed) * kRingRate / kHnsPerSecond : 0;
    uint64_t start_frames = start_frames_.load(std::memory_order_relaxed);
    uint64_t read = frames_.load(std::memory_order_relaxed) - start_frames;
    uint64_t avail = captured > read ? captured - read : 0;
    if (avail > kMaxLagFrames) {
        // The engine stalled: what it missed is gone, as a device's
        // overrun, rather than read late.
        start_frames_.store(start_frames + (avail - kMaxLagFrames), std::memory_order_relaxed);
        avail = kMaxLagFrames;
    }
    return avail;
}

int64_t CaptureEndpoint::captured_at(uint64_t position) const
{
    int64_t start = start_hns_.load(std::memory_order_acquire);
    if (start == 0) {
        return qpc_hns();
    }
    uint64_t since = position - start_frames_.load(std::memory_order_relaxed);
    return start + static_cast<int64_t>(since * kHnsPerSecond / kRingRate);
}

void CaptureEndpoint::GetCurrentPadding(HNSTIME* padding, AE_CURRENT_POSITION* position)
{
    // What the device's clock has captured and the engine not yet read:
    // the engine reads that much, no more, so it keeps the device's time.
    uint64_t avail = available();
    if (padding) {
        *padding = static_cast<HNSTIME>(avail * kHnsPerSecond / kRingRate);
    }
    if (position) {
        position->u64DevicePosition = frames_.load(std::memory_order_relaxed);
        position->u64StreamPosition = position->u64DevicePosition;
        position->u64PaddingFrames = avail;
        position->hnsQPCPosition = qpc_hns();
        position->f32FramesPerSecond = static_cast<FLOAT32>(kRingRate);
        position->Flag = POSITION_CONTINUOUS;
    }
}

void CaptureEndpoint::ProcessingComplete() {}

HRESULT CaptureEndpoint::SetPinInactive()
{
    return S_OK;
}

HRESULT CaptureEndpoint::SetPinActive()
{
    return S_OK;
}

void CaptureEndpoint::GetInputDataPointer(APO_CONNECTION_PROPERTY* property, AE_CURRENT_POSITION* timestamp)
{
    if (!property) {
        return;
    }
    // u32ValidFrameCount is how many the engine wants, and stays so.
    uint32_t frames = property->u32ValidFrameCount;
    if (frames > buffer_frames_) {
        frames = static_cast<uint32_t>(buffer_frames_);
    }
    uint64_t position = frames_.fetch_add(frames, std::memory_order_relaxed);
    reads_.fetch_add(1, std::memory_order_relaxed);
    bool heard = fill(frames);
    property->pBuffer = reinterpret_cast<UINT_PTR>(buffer_);
    property->u32BufferFlags = heard ? BUFFER_VALID : BUFFER_SILENT;
    if (timestamp) {
        timestamp->u64DevicePosition = position;
        timestamp->u64StreamPosition = position;
        timestamp->u64PaddingFrames = 0;
        timestamp->hnsQPCPosition = captured_at(position);
        timestamp->f32FramesPerSecond = static_cast<FLOAT32>(kRingRate);
        timestamp->Flag = POSITION_CONTINUOUS;
    }
}

void CaptureEndpoint::ReleaseInputDataPointer(UINT32, UINT_PTR) {}

void CaptureEndpoint::PulseEndpoint()
{
    if (event_) {
        SetEvent(event_);
    }
}

HRESULT CaptureEndpoint::SetBuffer(HNSTIME max_period, UINT32 latency_coefficient)
{
    uint64_t frames = static_cast<uint64_t>(max_period) * kRingRate / kHnsPerSecond;
    if (frames > 0 && frames <= buffer_frames_) {
        frames_per_packet_ = static_cast<uint32_t>(frames);
    }
    AUDIO_LOG(L"capture endpoint %p: SetBuffer(period %lld hns, latency coefficient %u): %u frames a packet", this,
              max_period, latency_coefficient, frames_per_packet_);
    return S_OK;
}

HRESULT CaptureEndpoint::GetRTCaps(BOOL* rt_capable)
{
    if (!rt_capable) {
        return E_POINTER;
    }
    *rt_capable = FALSE;
    return S_OK;
}

HRESULT CaptureEndpoint::GetEventDrivenCapable(BOOL* event_capable)
{
    if (!event_capable) {
        return E_POINTER;
    }
    *event_capable = FALSE;
    return S_OK;
}

HRESULT CaptureEndpoint::WriteExclusiveModeParametersToSharedMemory(UINT_PTR, HNSTIME, HNSTIME, UINT32, UINT32*,
                                                                    UINT_PTR*)
{
    AUDIO_LOG(L"capture endpoint %p: WriteExclusiveModeParametersToSharedMemory: not supported", this);
    return E_NOTIMPL;
}

HRESULT CaptureEndpoint::Start()
{
    resync_.store(true);
    start_frames_.store(frames_.load());
    start_hns_.store(qpc_hns(), std::memory_order_release);
    AUDIO_LOG(L"capture endpoint %p: Start", this);
    return S_OK;
}

HRESULT CaptureEndpoint::Reset()
{
    resync_.store(true);
    return S_OK;
}

HRESULT CaptureEndpoint::Stop()
{
    start_hns_.store(0, std::memory_order_release);
    AUDIO_LOG(L"capture endpoint %p: Stop", this);
    return S_OK;
}

}  // namespace ghost_audio
