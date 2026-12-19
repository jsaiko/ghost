// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "config.hpp"

#include <windows.h>

namespace wrds::config {

namespace {

constexpr wchar_t kKey[] = L"SOFTWARE\\ghost\\wrds";

unsigned long dword(const wchar_t* name, unsigned long fallback)
{
    DWORD v = 0;
    DWORD size = sizeof v;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kKey, name, RRF_RT_REG_DWORD, nullptr, &v, &size) != ERROR_SUCCESS) {
        return fallback;
    }
    return v;
}

}  // namespace

unsigned long input_handles()
{
    return dword(L"InputHandles", 0);
}

unsigned long video_handle()
{
    return dword(L"VideoHandle", 0);
}

std::wstring idd_hardware_id()
{
    wchar_t buf[256];
    DWORD size = sizeof buf;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kKey, L"IddHardwareId", RRF_RT_REG_SZ, nullptr, buf, &size) !=
        ERROR_SUCCESS) {
        return {};
    }
    return buf;
}

unsigned short protocol_type()
{
    return static_cast<unsigned short>(dword(L"ProtocolType", 2));
}

unsigned long license_cert_type()
{
    return dword(L"LicenseCertType", 1);
}

bool audio_playback()
{
    return dword(L"AudioPlayback", 1) != 0;
}

bool drive_redirection()
{
    return dword(L"DriveRedirection", 1) != 0;
}

bool channel_byte_mode()
{
    return dword(L"ChannelByteMode", 0) != 0;
}

std::wstring audio_enumerator_dll()
{
    wchar_t buf[MAX_PATH];
    DWORD size = sizeof buf;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kKey, L"AudioEnumeratorDll", RRF_RT_REG_SZ, nullptr, buf, &size) ==
            ERROR_SUCCESS &&
        buf[0]) {
        return buf;
    }
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&audio_enumerator_dll), &self) ||
        !GetModuleFileNameW(self, buf, MAX_PATH)) {
        return L"ghost-audio.dll";
    }
    std::wstring path = buf;
    return path.substr(0, path.find_last_of(L'\\') + 1) + L"ghost-audio.dll";
}

bool settings_groups(unsigned& groups)
{
    DWORD v = 0;
    DWORD size = sizeof v;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kKey, L"SettingsGroups", RRF_RT_REG_DWORD, nullptr, &v, &size) !=
        ERROR_SUCCESS) {
        return false;
    }
    groups = v;
    return true;
}

namespace {

std::vector<uint8_t> binary(const std::wstring& key, const wchar_t* name)
{
    DWORD size = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), name, RRF_RT_REG_BINARY, nullptr, nullptr, &size) !=
            ERROR_SUCCESS ||
        size == 0) {
        return {};
    }
    std::vector<uint8_t> v(size);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), name, RRF_RT_REG_BINARY, nullptr, v.data(), &size) !=
        ERROR_SUCCESS) {
        return {};
    }
    v.resize(size);
    return v;
}

bool valid(const std::vector<uint8_t>& sd)
{
    return sd.size() >= sizeof(SECURITY_DESCRIPTOR_RELATIVE) &&
           IsValidSecurityDescriptor(const_cast<uint8_t*>(sd.data())) &&
           GetSecurityDescriptorLength(const_cast<uint8_t*>(sd.data())) <= sd.size();
}

}  // namespace

std::vector<uint8_t> winstation_security(const std::wstring& winstation)
{
    const std::wstring stations = L"SYSTEM\\CurrentControlSet\\Control\\Terminal Server\\WinStations";
    std::vector<uint8_t> sd = binary(stations + L"\\" + winstation, L"Security");
    if (!valid(sd)) {
        sd = binary(stations, L"DefaultSecurity");
    }
    if (!valid(sd)) {
        sd.clear();
    }
    return sd;
}

}  // namespace wrds::config
