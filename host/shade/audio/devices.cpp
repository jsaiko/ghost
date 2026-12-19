// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The property keys' storage: defined here, from the SDK's headers.
#include <initguid.h>

#include "devices.hpp"

#include <audioclient.h>
#include <audiopolicy.h>
#include <devicetopology.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmreg.h>
#include <propsys.h>

#include <atomic>
#include <cstring>
#include <cwchar>
#include <new>
#include <string>

#include "audio_log.hpp"
#include "capture_endpoint.hpp"
#include "float_format.hpp"
#include "render_endpoint.hpp"

namespace ghost_audio {

namespace {

// What sets one device apart from the other.
struct DeviceInfo {
    EDataFlow flow;
    // The ID and endpoint GUID: the form MMDevAPI's own IDs take,
    // {0.0.0.00000000} for an output and {0.0.1.00000000} for an input.
    const wchar_t* id;
    const wchar_t* guid;
    const wchar_t* friendly_name;
    const wchar_t* description;
    // Windows's own icons, as its devices name theirs.
    const wchar_t* icon;
    EndpointFormFactor form_factor;
    uint32_t channels;
};

constexpr DeviceInfo kRender = {
    eRender,
    L"{0.0.0.00000000}.{6a3f5b2c-9d1e-4c7a-b8e2-3f4d5c6b7a81}",
    L"{6a3f5b2c-9d1e-4c7a-b8e2-3f4d5c6b7a81}",
    L"Remote Audio (Ghost)",
    L"Remote Audio",
    L"%windir%\\system32\\mmres.dll,-3010",
    Speakers,
    kRingChannels,
};

constexpr DeviceInfo kCapture = {
    eCapture,
    L"{0.0.1.00000000}.{c4e1a7d2-5b3f-4e8a-9d6c-2a7f1b8e3d94}",
    L"{c4e1a7d2-5b3f-4e8a-9d6c-2a7f1b8e3d94}",
    L"Remote Microphone (Ghost)",
    L"Remote Microphone",
    L"%windir%\\system32\\mmres.dll,-3014",
    Microphone,
    kMicRingChannels,
};

constexpr wchar_t kInterfaceName[] = L"Ghost";

// AudioCapture DWORD under ghost-wrds's key (wrds/config.hpp): whether
// sessions get a microphone. 1, the default, or 0.
bool capture_enabled()
{
    DWORD v = 1;
    DWORD size = sizeof v;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ghost\\wrds", L"AudioCapture", RRF_RT_REG_DWORD, nullptr, &v,
                     &size) != ERROR_SUCCESS) {
        return true;
    }
    return v != 0;
}

std::wstring guid_text(const GUID& g)
{
    wchar_t buf[64];
    StringFromGUID2(g, buf, 64);
    return buf;
}

const wchar_t* iid_name(REFIID riid)
{
    if (riid == __uuidof(IAudioClient)) return L"IAudioClient";
    if (riid == __uuidof(IAudioClient2)) return L"IAudioClient2";
    if (riid == __uuidof(IAudioClient3)) return L"IAudioClient3";
    if (riid == __uuidof(IAudioEndpointVolume)) return L"IAudioEndpointVolume";
    if (riid == __uuidof(IAudioMeterInformation)) return L"IAudioMeterInformation";
    if (riid == __uuidof(IAudioSessionManager)) return L"IAudioSessionManager";
    if (riid == __uuidof(IAudioSessionManager2)) return L"IAudioSessionManager2";
    if (riid == __uuidof(IDeviceTopology)) return L"IDeviceTopology";
    if (riid == __uuidof(IAudioEndpoint)) return L"IAudioEndpoint";
    if (riid == __uuidof(IAudioEndpointRT)) return L"IAudioEndpointRT";
    if (riid == __uuidof(IAudioOutputEndpointRT)) return L"IAudioOutputEndpointRT";
    if (riid == __uuidof(IAudioInputEndpointRT)) return L"IAudioInputEndpointRT";
    if (riid == __uuidof(IAudioDeviceEndpoint)) return L"IAudioDeviceEndpoint";
    if (riid == __uuidof(IAudioEndpointControl)) return L"IAudioEndpointControl";
    return L"?";
}

wchar_t* co_string(const wchar_t* s)
{
    size_t bytes = (wcslen(s) + 1) * sizeof(wchar_t);
    auto* out = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
    if (out) {
        std::memcpy(out, s, bytes);
    }
    return out;
}

HRESULT string_value(const wchar_t* s, PROPVARIANT* v)
{
    v->pwszVal = co_string(s);
    if (!v->pwszVal) {
        return E_OUTOFMEMORY;
    }
    v->vt = VT_LPWSTR;
    return S_OK;
}

// The engine's format (float_format.hpp).
HRESULT format_value(uint32_t channels, PROPVARIANT* v)
{
    WAVEFORMATEXTENSIBLE* f = new_float_format(channels);
    if (!f) {
        return E_OUTOFMEMORY;
    }
    v->vt = VT_BLOB;
    v->blob.cbSize = sizeof(WAVEFORMATEXTENSIBLE);
    v->blob.pBlobData = reinterpret_cast<BYTE*>(f);
    return S_OK;
}

template <class Iface>
class RefCounted : public Iface {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG n = --refs_;
        if (n == 0) {
            delete this;
        }
        return n;
    }

protected:
    virtual ~RefCounted() = default;
    std::atomic<ULONG> refs_{1};
};

class PropertyStore final : public RefCounted<IPropertyStore> {
public:
    explicit PropertyStore(const DeviceInfo& info) : info_(info) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IPropertyStore)) {
            *out = static_cast<IPropertyStore*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE GetCount(DWORD* count) override
    {
        if (!count) {
            return E_POINTER;
        }
        *count = static_cast<DWORD>(std::size(kKeys));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetAt(DWORD i, PROPERTYKEY* key) override
    {
        if (!key) {
            return E_POINTER;
        }
        if (i >= std::size(kKeys)) {
            return E_INVALIDARG;
        }
        *key = *kKeys[i];
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetValue(REFPROPERTYKEY key, PROPVARIANT* v) override
    {
        if (!v) {
            return E_POINTER;
        }
        PropVariantInit(v);
        if (key == PKEY_Device_FriendlyName) {
            return string_value(info_.friendly_name, v);
        }
        if (key == PKEY_Device_DeviceDesc) {
            return string_value(info_.description, v);
        }
        if (key == PKEY_DeviceInterface_FriendlyName) {
            return string_value(kInterfaceName, v);
        }
        if (key == PKEY_AudioEndpoint_GUID) {
            return string_value(info_.guid, v);
        }
        if (key == PKEY_DeviceClass_IconPath) {
            // Without one, the taskbar's volume icon shows no device.
            return string_value(info_.icon, v);
        }
        if (key == PKEY_AudioEngine_DeviceFormat || key == PKEY_AudioEngine_OEMFormat) {
            return format_value(info_.channels, v);
        }
        if (key == PKEY_AudioEndpoint_FormFactor) {
            v->vt = VT_UI4;
            v->ulVal = info_.form_factor;
            return S_OK;
        }
        if (key == PKEY_AudioEndpoint_PhysicalSpeakers && info_.flow == eRender) {
            v->vt = VT_UI4;
            v->ulVal = KSAUDIO_SPEAKER_STEREO;
            return S_OK;
        }
        // Windows asks for many more (audiosrv, the engine, Settings), and
        // does without them.
        return S_OK; // VT_EMPTY: no such property
    }

    HRESULT STDMETHODCALLTYPE SetValue(REFPROPERTYKEY, REFPROPVARIANT) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE Commit() override { return S_OK; }

private:
    static constexpr const PROPERTYKEY* kKeys[] = {
        &PKEY_Device_FriendlyName,         &PKEY_Device_DeviceDesc,      &PKEY_DeviceInterface_FriendlyName,
        &PKEY_AudioEndpoint_GUID,          &PKEY_AudioEngine_DeviceFormat, &PKEY_AudioEngine_OEMFormat,
        &PKEY_AudioEndpoint_FormFactor,    &PKEY_AudioEndpoint_PhysicalSpeakers, &PKEY_DeviceClass_IconPath,
    };
    const DeviceInfo& info_;
};

class Device final : public RefCounted<IMMDevice>, public IMMEndpoint {
public:
    Device(const DeviceInfo& info, DWORD session) : info_(info), session_(session) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return RefCounted::AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return RefCounted::Release(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMDevice)) {
            *out = static_cast<IMMDevice*>(this);
        } else if (riid == __uuidof(IMMEndpoint)) {
            *out = static_cast<IMMEndpoint*>(this);
        } else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    // IMMDevice
    HRESULT STDMETHODCALLTYPE Activate(REFIID riid, DWORD ctx, PROPVARIANT* params, void** out) override
    {
        (void)ctx;
        (void)params;
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        bool render = info_.flow == eRender;
        bool ours = riid == (render ? __uuidof(IAudioOutputEndpointRT) : __uuidof(IAudioInputEndpointRT)) ||
                    riid == __uuidof(IAudioEndpoint) || riid == __uuidof(IAudioEndpointRT) ||
                    riid == __uuidof(IAudioDeviceEndpoint) || riid == __uuidof(IAudioEndpointControl);
        if (!ours) {
            return E_NOINTERFACE;
        }
        AUDIO_LOG(L"device: Activate(%s): the session's %s, session %lu", iid_name(riid),
                  render ? L"output" : L"microphone", session_);
        if (render) {
            RenderEndpoint* e = RenderEndpoint::create(session_);
            if (!e) {
                return E_OUTOFMEMORY;
            }
            HRESULT hr = e->QueryInterface(riid, out);
            e->Release();
            return hr;
        }
        CaptureEndpoint* e = CaptureEndpoint::create(session_);
        if (!e) {
            return E_OUTOFMEMORY;
        }
        HRESULT hr = e->QueryInterface(riid, out);
        e->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD access, IPropertyStore** out) override
    {
        (void)access;
        if (!out) {
            return E_POINTER;
        }
        *out = new (std::nothrow) PropertyStore(info_);
        return *out ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT STDMETHODCALLTYPE GetId(LPWSTR* id) override
    {
        if (!id) {
            return E_POINTER;
        }
        *id = co_string(info_.id);
        return *id ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT STDMETHODCALLTYPE GetState(DWORD* state) override
    {
        if (!state) {
            return E_POINTER;
        }
        *state = DEVICE_STATE_ACTIVE;
        return S_OK;
    }

    // IMMEndpoint
    HRESULT STDMETHODCALLTYPE GetDataFlow(EDataFlow* flow) override
    {
        if (!flow) {
            return E_POINTER;
        }
        *flow = info_.flow;
        return S_OK;
    }

private:
    const DeviceInfo& info_;
    DWORD session_;
};

class Collection final : public RefCounted<IMMDeviceCollection> {
public:
    explicit Collection(DWORD session) : session_(session) {}

    void add(const DeviceInfo& info) { devices_[count_++] = &info; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMDeviceCollection)) {
            *out = static_cast<IMMDeviceCollection*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE GetCount(UINT* count) override
    {
        if (!count) {
            return E_POINTER;
        }
        *count = count_;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Item(UINT i, IMMDevice** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (i >= count_) {
            return E_INVALIDARG;
        }
        *out = new (std::nothrow) Device(*devices_[i], session_);
        return *out ? S_OK : E_OUTOFMEMORY;
    }

private:
    const DeviceInfo* devices_[2] = {};
    UINT count_ = 0;
    DWORD session_;
};

class Enumerator final : public RefCounted<IMMDeviceEnumerator> {
public:
    Enumerator(DWORD session, bool capture) : session_(session), capture_(capture) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMDeviceEnumerator)) {
            *out = static_cast<IMMDeviceEnumerator*>(this);
            AddRef();
            return S_OK;
        }
        AUDIO_LOG(L"enumerator: QueryInterface(%s): no", guid_text(riid).c_str());
        *out = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow flow, DWORD mask, IMMDeviceCollection** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        auto* c = new (std::nothrow) Collection(session_);
        if (!c) {
            *out = nullptr;
            return E_OUTOFMEMORY;
        }
        if (mask & DEVICE_STATE_ACTIVE) {
            if (flow == eRender || flow == eAll) {
                c->add(kRender);
            }
            if ((flow == eCapture || flow == eAll) && capture_) {
                c->add(kCapture);
            }
        }
        *out = c;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow flow, ERole, IMMDevice** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        const DeviceInfo* info = flow == eRender ? &kRender : flow == eCapture && capture_ ? &kCapture : nullptr;
        if (!info) {
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }
        *out = new (std::nothrow) Device(*info, session_);
        return *out ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR id, IMMDevice** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        const DeviceInfo* info = nullptr;
        if (id && _wcsicmp(id, kRender.id) == 0) {
            info = &kRender;
        } else if (id && capture_ && _wcsicmp(id, kCapture.id) == 0) {
            info = &kCapture;
        }
        if (!info) {
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }
        *out = new (std::nothrow) Device(*info, session_);
        return *out ? S_OK : E_OUTOFMEMORY;
    }

    // The devices never come or go: nothing to tell.
    HRESULT STDMETHODCALLTYPE RegisterEndpointNotificationCallback(IMMNotificationClient*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UnregisterEndpointNotificationCallback(IMMNotificationClient*) override { return S_OK; }

private:
    DWORD session_;
    bool capture_;
};

}  // namespace

IMMDeviceEnumerator* create_enumerator(DWORD session)
{
    return new (std::nothrow) Enumerator(session, capture_enabled());
}

}  // namespace ghost_audio
