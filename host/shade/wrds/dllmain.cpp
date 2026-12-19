// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// ghost-wrds.dll: an RDS protocol provider, loaded by TermService for the
// GDP-Tcp WinStation. It makes GDP a way into Windows sessions, as RDP and
// Horizon are: ghostd.exe asks it for a user's session, and TermService
// creates and signs in to one (or reconnects their disconnected one), with
// no RDP client or console involved.
//
// Registration (the CLSID and the WinStation) is ghostd.exe's job:
// `ghostd wrds install` (service/src/wrds.rs).

#include <windows.h>

#include <new>

#include "com_util.hpp"
#include "protocol_manager.hpp"
#include "wrds_log.hpp"

namespace {

class ClassFactory final : public wrds::RefCounted, public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) {
            *out = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    WRDS_IMPLEMENT_REFCOUNT

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (outer) {
            return CLASS_E_NOAGGREGATION;
        }
        auto* manager = new (std::nothrow) wrds::ProtocolManager();
        if (!manager) {
            return E_OUTOFMEMORY;
        }
        HRESULT hr = manager->QueryInterface(riid, out);
        manager->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }
};

}  // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}

extern "C" HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID clsid, REFIID riid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (clsid != wrds::kClsidProtocolManager) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    WRDS_LOG(L"DllGetClassObject (process %lu)", GetCurrentProcessId());
    auto* factory = new (std::nothrow) ClassFactory();
    if (!factory) {
        return E_OUTOFMEMORY;
    }
    HRESULT hr = factory->QueryInterface(riid, out);
    factory->Release();
    return hr;
}

// Never: the provider's threads run for as long as TermService does, and
// TermService has no reason to unload it before it stops.
extern "C" HRESULT STDAPICALLTYPE DllCanUnloadNow()
{
    return S_FALSE;
}
