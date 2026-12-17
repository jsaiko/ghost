// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "input_devices.hpp"

#include <initguid.h>

#include <cfgmgr32.h>
#include <devpkey.h>

#include <cstdio>

namespace wrds {

namespace {

// How long PnP has to create a device and start terminpt.sys on it.
constexpr DWORD kDeviceTimeoutMs = 10000;

struct Created {
    HANDLE done = nullptr;
    HRESULT result = E_PENDING;
    std::wstring instance;
};

VOID WINAPI on_created(HSWDEVICE, HRESULT result, PVOID context, PCWSTR instance)
{
    auto* created = static_cast<Created*>(context);
    created->result = result;
    if (instance) {
        created->instance = instance;
    }
    SetEvent(created->done);
}

std::wstring hresult_hex(HRESULT hr)
{
    wchar_t buf[16];
    swprintf_s(buf, L"0x%08lx", static_cast<unsigned long>(hr));
    return buf;
}

}  // namespace

InputDevices::~InputDevices()
{
    destroy(keyboard_);
    destroy(mouse_);
}

void InputDevices::destroy(Device& device)
{
    // `read` is TermService's once GetInputHandles has handed it over.
    if (device.control) {
        CloseHandle(device.control);
        device.control = nullptr;
    }
    if (device.sw) {
        SwDeviceClose(device.sw);
        device.sw = nullptr;
    }
}

bool InputDevices::create(unsigned long session, unsigned tag, std::wstring& error)
{
    if (!create_one(session, tag, true, keyboard_, error) || !create_one(session, tag, false, mouse_, error)) {
        destroy(keyboard_);
        destroy(mouse_);
        if (keyboard_.read) {
            CloseHandle(keyboard_.read);
            keyboard_.read = nullptr;
        }
        return false;
    }
    return true;
}

bool InputDevices::create_one(unsigned long session, unsigned tag, bool keyboard, Device& device,
                              std::wstring& error)
{
    const wchar_t* kind = keyboard ? L"keyboard" : L"mouse";
    wchar_t instance_id[64];
    swprintf_s(instance_id, L"ghost_%s_%lu_%u", keyboard ? L"kbd" : L"mou", session, tag);

    // As rdpcorets.dll asks for them: terminpt.sys's hardware ids, under
    // the root, installed silently, useless without their driver.
    SW_DEVICE_CREATE_INFO info{};
    info.cbSize = sizeof info;
    info.pszInstanceId = instance_id;
    info.pszzHardwareIds = keyboard ? L"TS_INPT\\TS_KBD\0" : L"TS_INPT\\TS_MOU\0";
    info.pszzCompatibleIds = L"TI_COMPAT_DEVICE\0";
    info.CapabilityFlags = SWDeviceCapabilitiesSilentInstall | SWDeviceCapabilitiesDriverRequired;
    info.pszDeviceDescription = keyboard ? L"ghost keyboard" : L"ghost mouse";

    // terminpt.sys files the device under this, the session it serves.
    ULONG session_id = session;
    DEVPROPERTY property{};
    property.CompKey.Key = DEVPKEY_Device_SessionId;
    property.CompKey.Store = DEVPROP_STORE_SYSTEM;
    property.Type = DEVPROP_TYPE_UINT32;
    property.BufferSize = sizeof session_id;
    property.Buffer = &session_id;

    Created created;
    created.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!created.done) {
        error = L"CreateEvent failed";
        return false;
    }
    HRESULT hr = SwDeviceCreate(L"TS_INPT", L"HTREE\\ROOT\\0", &info, 1, &property, on_created, &created,
                                &device.sw);
    if (SUCCEEDED(hr) && WaitForSingleObject(created.done, kDeviceTimeoutMs) != WAIT_OBJECT_0) {
        hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
    } else if (SUCCEEDED(hr)) {
        hr = created.result;
    }
    if (FAILED(hr)) {
        // Closing the device waits out a callback still to come.
        if (device.sw) {
            SwDeviceClose(device.sw);
            device.sw = nullptr;
        }
        CloseHandle(created.done);
        error = std::wstring(L"cannot create the ") + kind + L" device: " + hresult_hex(hr);
        return false;
    }
    CloseHandle(created.done);

    // Its PDO's name, once terminpt.sys has started on it.
    DEVINST node = 0;
    wchar_t pdo[128] = L"";
    for (DWORD waited = 0;; waited += 50) {
        ULONG status = 0;
        ULONG problem = 0;
        if (!node) {
            CM_Locate_DevNodeW(&node, const_cast<DEVINSTID_W>(created.instance.c_str()), CM_LOCATE_DEVNODE_NORMAL);
        }
        if (node && CM_Get_DevNode_Status(&status, &problem, node, 0) == CR_SUCCESS && (status & DN_STARTED)) {
            DEVPROPTYPE type = 0;
            ULONG size = sizeof pdo;
            if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_PDOName, &type, reinterpret_cast<PBYTE>(pdo), &size,
                                         0) == CR_SUCCESS) {
                break;
            }
        }
        if (waited >= kDeviceTimeoutMs) {
            error = std::wstring(L"the ") + kind + L" device " + created.instance + L" did not start";
            return false;
        }
        Sleep(50);
    }

    wchar_t path[256];
    swprintf_s(path, L"\\\\.\\TermInptCDO\\%lu%s", session, pdo);
    device.control = CreateFileW(path, FILE_WRITE_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, 0, nullptr);
    if (device.control == INVALID_HANDLE_VALUE) {
        device.control = nullptr;
        wchar_t code[16];
        swprintf_s(code, L"%lu", GetLastError());
        error = std::wstring(L"cannot open ") + path + L": error " + code;
        return false;
    }
    HANDLE read = nullptr;
    DWORD returned = 0;
    BOOL ok = DeviceIoControl(device.control, kIoctlOpenInput, nullptr, 0, &read, sizeof read, &returned, nullptr);
    if (!ok || returned != sizeof read || !read) {
        wchar_t why[64];
        swprintf_s(why, L"error %lu, %lu bytes", ok ? 0 : GetLastError(), returned);
        error = std::wstring(L"the ") + kind + L" device gave no input handle: " + why;
        return false;
    }
    device.read = read;
    return true;
}

}  // namespace wrds
