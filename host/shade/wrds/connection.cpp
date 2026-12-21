// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "connection.hpp"

#include <wtsdefs.h>
#include <sddl.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <new>

#include "../idd/ghost_idd_ioctl.h"
#include "config.hpp"
#include "input_devices.hpp"
#include "license.hpp"
#include "wrds_log.hpp"

namespace wrds {

namespace {

std::atomic<unsigned> g_next_id{1};

void copy(wchar_t* dst, size_t dst_len, const std::wstring& src)
{
    wcsncpy_s(dst, dst_len, src.c_str(), _TRUNCATE);
}

template <size_t N>
void copy(wchar_t (&dst)[N], const std::wstring& src)
{
    copy(dst, N, src);
}

const wchar_t* property_name(const GUID& g)
{
    if (g == WTS_QUERY_ALLOWED_INITIAL_APP) return L"WTS_QUERY_ALLOWED_INITIAL_APP";
    if (g == WTS_QUERY_LOGON_SCREEN_SIZE) return L"WTS_QUERY_LOGON_SCREEN_SIZE";
    if (g == WTS_QUERY_AUDIOENUM_DLL) return L"WTS_QUERY_AUDIOENUM_DLL";
    if (g == WTS_QUERY_MF_FORMAT_SUPPORT) return L"WTS_QUERY_MF_FORMAT_SUPPORT";
    if (g == PROPERTY_DYNAMIC_TIME_ZONE_INFORMATION) return L"PROPERTY_DYNAMIC_TIME_ZONE_INFORMATION";
    if (g == PROPERTY_TYPE_GET_FAST_RECONNECT) return L"PROPERTY_TYPE_GET_FAST_RECONNECT";
    if (g == PROPERTY_TYPE_GET_FAST_RECONNECT_USER_SID) return L"PROPERTY_TYPE_GET_FAST_RECONNECT_USER_SID";
    if (g == PROPERTY_TYPE_ENABLE_UNIVERSAL_APPS_FOR_CUSTOM_SHELL)
        return L"PROPERTY_TYPE_ENABLE_UNIVERSAL_APPS_FOR_CUSTOM_SHELL";
    if (g == CONNECTION_PROPERTY_IDLE_TIME_WARNING) return L"CONNECTION_PROPERTY_IDLE_TIME_WARNING";
    if (g == CONNECTION_PROPERTY_CURSOR_BLINK_DISABLED) return L"CONNECTION_PROPERTY_CURSOR_BLINK_DISABLED";
    return L"unknown";
}

}  // namespace

std::wstring guid_text(const GUID& g)
{
    wchar_t buf[64];
    StringFromGUID2(g, buf, 64);
    return buf;
}

void ClientRequest::wipe()
{
    if (!password.empty()) {
        SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    }
    password.clear();
}

ClientRequest ClientRequest::copy() const
{
    ClientRequest c;
    c.user = user;
    c.domain = domain;
    c.password = password;
    c.width = width;
    c.height = height;
    c.client_name = client_name;
    c.client_address = client_address;
    return c;
}

Connection::Connection(std::shared_ptr<PipeLink> link, ClientRequest request)
    : link_(std::move(link)),
      request_(std::move(request)),
      id_(g_next_id++),
      closed_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
{
    want_width_ = request_.width;
    want_height_ = request_.height;
    trace(L"connection for %s\\%s, %ux%u, from %s (%s)", request_.domain.c_str(), request_.user.c_str(),
          request_.width, request_.height, request_.client_name.c_str(), request_.client_address.c_str());
}

Connection::~Connection()
{
    WRDS_LOG(L"connection %u: released", id_);
    for (HANDLE h : channel_ends_) {
        CloseHandle(h);
    }
    if (idd_driver_) {
        CloseHandle(idd_driver_);
    }
    CloseHandle(closed_);
}

void Connection::trace(const wchar_t* fmt, ...)
{
    wchar_t msg[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _TRUNCATE, fmt, ap);
    va_end(ap);
    WRDS_LOG(L"connection %u: %s", id_, msg);
    link_->trace(msg);
}

// The fields WRDS_CONNECTION_SETTINGS_1 and WTS_CLIENT_DATA share, those
// of the groups in `groups` (SettingsGroup).
template <class T>
void Connection::fill_common(T& s, unsigned groups) const
{
    if (groups & kGroupCredentials) {
        // Sign in with the credentials ghostd.exe already checked: no prompt.
        s.fInheritAutoLogon = TRUE;
        s.fPromptForPassword = FALSE;
        s.fUsingSavedCreds = FALSE;
        s.fPasswordIsScPin = FALSE;
        copy(s.UserName, request_.user);
        copy(s.Domain, request_.domain);
        copy(s.Password, request_.password);
    }

    if (groups & kGroupShell) {
        // The user's own shell; no title bar or initial program.
        s.fInheritInitialProgram = TRUE;
        s.WorkDirectory[0] = 0;
        s.InitialProgram[0] = 0;
        s.fMaximizeShell = FALSE;
        s.fHideTitleBar = FALSE;
    }

    if (groups & kGroupDisplay) {
        s.fInheritColorDepth = TRUE;
        s.ColorDepth = 32;
        s.HRes = static_cast<USHORT>(request_.width ? request_.width : 1920);
        s.VRes = static_cast<USHORT>(request_.height ? request_.height : 1080);
        // The features a client turns on, as an RDP client's experience
        // settings do. Font smoothing is opt-in: without it Windows draws
        // the session's text with no anti-aliasing at all, which lossless
        // refinement then shows exactly. Composition is always on since
        // Windows 8, but asked for as RDP clients do.
        s.PerformanceFlags = WTS_PERF_ENABLE_FONT_SMOOTHING | WTS_PERF_ENABLE_DESKTOP_COMPOSITION;
    }

    if (groups & kGroupInput) {
        s.fMouse = TRUE;
        s.fEnableWindowsKey = TRUE;
        s.fDoubleClickDetect = FALSE;
        // The provider signs the user in itself; nothing needs the secure
        // attention sequence.
        s.fDisableCtrlAltDel = TRUE;
        s.KeyboardLayout = 0x00000409;
        s.ActiveInputLocale = 0x04090409;
        s.KeyboardType = 4;  // IBM enhanced (101/102-key)
        s.KeyboardSubType = 0;
        s.KeyboardFunctionKey = 12;
    }

    if (groups & kGroupRedirection) {
        // No RDP device redirection, GDP carrying what it supports itself,
        // but drives: the viewer's shared folders reach the session
        // through Windows' own drive redirection (CreateVirtualChannel).
        s.fDisableCpm = TRUE;
        s.fDisableCdm = !config::drive_redirection();
        s.fDisableCcm = TRUE;
        s.fDisableLPT = TRUE;
        s.fDisableClip = TRUE;
        s.fDisablePNP = TRUE;
        // Audio, though, the session plays on devices of its own, which
        // ghost-audio.dll gives it (WTS_QUERY_AUDIOENUM_DLL).
        s.fNoAudioPlayback = !config::audio_playback();
        s.fRemoteConsoleAudio = FALSE;
    }

    if (groups & kGroupProtocol) {
        // The GDP connection is TLS 1.3 (QUIC), which RCM can't see; it
        // only needs to know the link meets its policy's level.
        s.EncryptionLevel = 3;
        s.ProtocolType = config::protocol_type();
        copy(s.ProtocolName, L"GDP");
    }

    if (groups & kGroupClient) {
        copy(s.ClientName, request_.client_name);
        copy(s.ClientAddress, request_.client_address);
        // AF_INET6 or AF_INET, without winsock's headers.
        s.ClientAddressFamily = request_.client_address.find(L':') != std::wstring::npos ? 23 : 2;
        // What marks the session as GDP's (WTSClientProductId), connected or
        // not, until another client connects it: an RDP client's is 1, the
        // console's 0.
        s.ClientProductId = kGdpClientProductId;
    }

    if (groups & kGroupTimeZone) {
        TIME_ZONE_INFORMATION tz{};
        GetTimeZoneInformation(&tz);
        static_assert(sizeof(s.ClientTimeZone) == sizeof(tz), "time zone layouts differ");
        std::memcpy(&s.ClientTimeZone, &tz, sizeof tz);
    }
}

void Connection::fill_settings(WRDS_CONNECTION_SETTINGS& settings, unsigned groups,
                               const std::vector<uint8_t>& security) const
{
    std::memset(&settings, 0, sizeof settings);
    settings.WRdsConnectionSettingLevel = WRDS_CONNECTION_SETTING_LEVEL_1;
    WRDS_CONNECTION_SETTINGS_1& s = settings.WRdsConnectionSetting.WRdsConnectionSettings1;
    fill_common(s, groups);
    if (groups & kGroupSessionLimits) {
        s.fResetBroken = FALSE;  // a dropped connection leaves the session disconnected, to come back to
        s.fDisableEncryption = TRUE;
        s.fDisableAutoReconnect = TRUE;
    }
    if (groups & kGroupListener) {
        s.WRdsListenerSettings.WRdsListenerSettingLevel = WRDS_LISTENER_SETTING_LEVEL_1;
        WRDS_LISTENER_SETTINGS_1& l = s.WRdsListenerSettings.WRdsListenerSetting.WRdsListenerSettings1;
        l.MaxProtocolListenerConnectionCount = ULONG_MAX;
        // Who may connect through the WinStation, as RDP-Tcp's has it.
        l.SecurityDescriptorSize = static_cast<ULONG>(security.size());
        l.pSecurityDescriptor = security.empty() ? nullptr : const_cast<BYTE*>(security.data());
    }
}

HRESULT Connection::QueryInterface(REFIID riid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IWRdsProtocolConnection)) {
        *out = static_cast<IWRdsProtocolConnection*>(this);
    } else if (riid == __uuidof(IWRdsProtocolLogonErrorRedirector)) {
        *out = static_cast<IWRdsProtocolLogonErrorRedirector*>(this);
    } else if (riid == __uuidof(IWRdsWddmIddProps)) {
        if (config::idd_hardware_id().empty()) {
            trace(L"QueryInterface(IWRdsWddmIddProps): not offered (no IddHardwareId set)");
            return E_NOINTERFACE;
        }
        trace(L"QueryInterface(IWRdsWddmIddProps): offered");
        *out = static_cast<IWRdsWddmIddProps*>(this);
    } else {
        trace(L"QueryInterface(%s): no", guid_text(riid).c_str());
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

// --- IWRdsProtocolConnection, in the order TermService calls it ---

HRESULT Connection::GetLogonErrorRedirector(IWRdsProtocolLogonErrorRedirector** out)
{
    trace(L"GetLogonErrorRedirector");
    if (!out) {
        return E_POINTER;
    }
    AddRef();
    *out = static_cast<IWRdsProtocolLogonErrorRedirector*>(this);
    return S_OK;
}

HRESULT Connection::AcceptConnection()
{
    // Nothing to do: the provider called OnReady as soon as TermService
    // took the connection (protocol_manager.cpp).
    trace(L"AcceptConnection");
    return S_OK;
}

HRESULT Connection::GetClientData(WRDS_CLIENT_DATA* data)
{
    trace(L"GetClientData");
    if (!data) {
        return E_POINTER;
    }
    std::memset(data, 0, sizeof *data);
    fill_common(*data, kGroupAll);
    return S_OK;
}

HRESULT Connection::GetClientMonitorData(UINT* num_monitors, UINT* primary)
{
    trace(L"GetClientMonitorData");
    if (!num_monitors || !primary) {
        return E_POINTER;
    }
    *num_monitors = 1;
    *primary = 0;
    return S_OK;
}

HRESULT Connection::GetUserCredentials(WRDS_USER_CREDENTIAL* creds)
{
    trace(L"GetUserCredentials");
    if (!creds) {
        return E_POINTER;
    }
    std::memset(creds, 0, sizeof *creds);
    copy(creds->UserName, request_.user);
    copy(creds->Domain, request_.domain);
    copy(creds->Password, request_.password);
    return S_OK;
}

HRESULT Connection::GetLicenseConnection(IWRdsProtocolLicenseConnection** out)
{
    trace(L"GetLicenseConnection");
    if (!out) {
        return E_POINTER;
    }
    // It may outlive this object, so it reports through the pipe directly.
    std::shared_ptr<PipeLink> link = link_;
    unsigned id = id_;
    auto report = [link, id](const std::wstring& text) {
        WRDS_LOG(L"connection %u: %s", id, text.c_str());
        link->trace(text);
    };
    *out = new (std::nothrow) LicenseConnection(report, request_.user, request_.client_name);
    return *out ? S_OK : E_OUTOFMEMORY;
}

HRESULT Connection::AuthenticateClientToSession(WRDS_SESSION_ID* session)
{
    (void)session;
    trace(L"AuthenticateClientToSession: not implemented (RCM arbitrates)");
    return E_NOTIMPL;
}

HRESULT Connection::NotifySessionId(WRDS_SESSION_ID* session, HANDLE_PTR session_handle)
{
    (void)session_handle;
    if (!session) {
        return E_POINTER;
    }
    trace(L"NotifySessionId: session %lu", session->SessionId);
    session_id_ = session->SessionId;
    FrameWriter f(kSessionId);
    f.u32(session->SessionId);
    link_->send(f);
    return S_OK;
}

HRESULT Connection::GetInputHandles(HANDLE_PTR* keyboard, HANDLE_PTR* mouse, HANDLE_PTR* beep)
{
    if (!keyboard || !mouse || !beep) {
        return E_POINTER;
    }
    *keyboard = *mouse = *beep = 0;
    // The session's keyboard and mouse (input_devices.hpp), for TermService
    // to give the session, and their control handles for ghostd.exe, which
    // sends the viewer's input through them.
    unsigned long session = session_id_.load();
#ifdef WRDS_NO_INPUT_DEVICES
    session = kNoSession;
#endif
    if (session != input_session_) {
        // Another session's are no use here, and their read handles are
        // TermService's already: handing them over again, it gives up on
        // the reconnect.
        input_.reset();
        input_session_ = session;
    }
    if (!input_ && session != kNoSession) {
        auto devices = std::make_unique<InputDevices>();
        std::wstring error;
        if (devices->create(session, id_, error)) {
            input_ = std::move(devices);
        } else {
            trace(L"GetInputHandles: %s", error.c_str());
        }
    }
    FrameWriter f(kInputDevices);
    f.u32(input_ ? HandleToULong(input_->keyboard_control()) : 0);
    f.u32(input_ ? HandleToULong(input_->mouse_control()) : 0);
    link_->send(f);
    if (input_) {
        trace(L"GetInputHandles: session %lu's keyboard and mouse", session);
        *keyboard = reinterpret_cast<HANDLE_PTR>(input_->keyboard_read());
        *mouse = reinterpret_cast<HANDLE_PTR>(input_->mouse_read());
        return S_OK;
    }
    if (config::input_handles() == 1) {
        trace(L"GetInputHandles: S_OK, no handles");
        return S_OK;
    }
    trace(L"GetInputHandles: not implemented");
    return E_NOTIMPL;
}

HRESULT Connection::GetVideoHandle(HANDLE_PTR* video)
{
    if (!video) {
        return E_POINTER;
    }
    *video = 0;
    if (config::video_handle() == 1) {
        trace(L"GetVideoHandle: S_OK, no handle");
        return S_OK;
    }
    trace(L"GetVideoHandle: not implemented");
    return E_NOTIMPL;
}

HRESULT Connection::ConnectNotify(ULONG session_id)
{
    trace(L"ConnectNotify: session %lu", session_id);
    return S_OK;
}

HRESULT Connection::IsUserAllowedToLogon(ULONG session_id, HANDLE_PTR token, WCHAR* domain, WCHAR* user)
{
    (void)token;
    trace(L"IsUserAllowedToLogon: session %lu, %s\\%s", session_id, domain ? domain : L"", user ? user : L"");
    return S_OK;
}

HRESULT Connection::SessionArbitrationEnumeration(HANDLE_PTR token, BOOL single_session, ULONG* session_ids,
                                                  ULONG* count)
{
    (void)token;
    (void)session_ids;
    // TermService's own arbitration reconnects a session GDP connected
    // before, but never one RDP or the console did: it signs the user in to
    // a second session instead, which is why ghostd.exe offers to log those
    // out (gdp-spec.md §4.6), as Horizon does. Naming the session here isn't
    // possible: TermService passes no array and *count 0, and answering a
    // count crashes it.
    trace(L"SessionArbitrationEnumeration: single session per user %d, %lu slots; default arbitration",
          single_session, count ? *count : 0);
    return E_NOTIMPL;
}

HRESULT Connection::LogonNotify(HANDLE_PTR token, WCHAR* user, WCHAR* domain, WRDS_SESSION_ID* session,
                                PWRDS_CONNECTION_SETTINGS settings)
{
    (void)token;
    (void)settings;
    // TermService is done with the password.
    request_.wipe();
    logged_on_ = true;
    ULONG id = session ? session->SessionId : ULONG(-1);
    trace(L"LogonNotify: %s\\%s in session %lu", domain ? domain : L"", user ? user : L"", id);
    FrameWriter f(kLoggedOn);
    f.u32(id).str(user ? user : L"").str(domain ? domain : L"");
    link_->send(f);
    return S_OK;
}

HRESULT Connection::PreDisconnect(ULONG reason)
{
    trace(L"PreDisconnect: reason %lu", reason);
    return S_OK;
}

HRESULT Connection::DisconnectNotify()
{
    trace(L"DisconnectNotify");
    FrameWriter f(kDisconnected);
    link_->send(f);
    return S_OK;
}

HRESULT Connection::Close()
{
    trace(L"Close");
    request_.wipe();
    FrameWriter f(kClosed);
    link_->send(f);
    SetEvent(closed_);
    return S_OK;
}

// --- IWRdsProtocolConnection, any time ---

HRESULT Connection::GetProtocolStatus(WRDS_PROTOCOL_STATUS* status)
{
    if (!status) {
        return E_POINTER;
    }
    std::memset(status, 0, sizeof *status);
    return S_OK;
}

HRESULT Connection::GetLastInputTime(ULONG64* time)
{
    // TermService asks this for any query of the session's WinStation
    // information (qwinsta, quser, WTSQuerySessionInformation's
    // WTSConnectState ...), and fails them all with
    // ERROR_CALL_NOT_IMPLEMENTED without it. A GDP viewer's input reaches
    // the session through shade, not here, so: now, never idle --
    // rather than idle since the connection, which an idle-time limit
    // would disconnect someone at work for.
    if (!time) {
        return E_POINTER;
    }
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    *time = (static_cast<ULONG64>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    return S_OK;
}

HRESULT Connection::SetErrorInfo(ULONG error)
{
    wchar_t text[600];
    trace(L"SetErrorInfo: %s", hr_text(static_cast<long>(error), text, 600));
    return S_OK;
}

namespace {

// A connected pipe pair for one virtual channel: `server`, for TermService,
// and `client`, shade's, both overlapped, one message a PDU unless
// ChannelByteMode. Unnamed in effect: a random name, one instance, and
// connected before this returns, so nobody else can open it.
bool make_channel_pipe(unsigned connection, HANDLE& server, HANDLE& client, std::wstring& error)
{
    server = client = INVALID_HANDLE_VALUE;
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    wchar_t name[128];
    swprintf_s(name, L"\\\\.\\pipe\\ghost-wrds-channel-%lu-%u-%llx", GetCurrentProcessId(), connection,
               static_cast<unsigned long long>(counter.QuadPart));
    const bool bytes = config::channel_byte_mode();
    const DWORD mode = bytes ? (PIPE_TYPE_BYTE | PIPE_READMODE_BYTE) : (PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE);
    // This process's own account, and SYSTEM, which duplicates shade's end.
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;OW)", SDDL_REVISION_1, &sd,
                                                              nullptr)) {
        error = L"cannot build the channel pipe's security descriptor";
        return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    server = CreateNamedPipeW(name,
                              PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                              mode | PIPE_REJECT_REMOTE_CLIENTS, 1, 64 * 1024, 64 * 1024, 0, &sa);
    DWORD create_error = GetLastError();
    LocalFree(sd);
    if (server == INVALID_HANDLE_VALUE) {
        error = L"CreateNamedPipe failed: " + std::to_wstring(create_error);
        return false;
    }
    client = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (client == INVALID_HANDLE_VALUE) {
        error = L"opening the channel pipe failed: " + std::to_wstring(GetLastError());
        CloseHandle(server);
        server = INVALID_HANDLE_VALUE;
        return false;
    }
    DWORD read_mode = bytes ? PIPE_READMODE_BYTE : PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(client, &read_mode, nullptr, nullptr);
    return true;
}

}  // namespace

HRESULT Connection::CreateVirtualChannel(CHAR* endpoint, BOOL is_static, ULONG priority, ULONG_PTR* channel)
{
    if (!channel) {
        return E_POINTER;
    }
    *channel = 0;
    const char* name = endpoint ? endpoint : "";
    // Drive redirection: Windows' own RDPDR server (UmRdpService and
    // rdpdr.sys) on one end, shade, which plays the RDP client's part
    // with the viewer's shared folders, on the other.
    if (is_static && _stricmp(name, "RDPDR") == 0 && config::drive_redirection()) {
        HANDLE server = INVALID_HANDLE_VALUE;
        HANDLE client = INVALID_HANDLE_VALUE;
        std::wstring error;
        if (!make_channel_pipe(id_, server, client, error)) {
            trace(L"CreateVirtualChannel(%S): %s", name, error.c_str());
            return E_FAIL;
        }
        {
            std::lock_guard<std::mutex> lock(channel_mutex_);
            channel_ends_.push_back(client);
        }
        FrameWriter f(kVirtualChannel);
        f.str(L"RDPDR");
        f.u32(HandleToULong(client));
        link_->send(f);
        trace(L"CreateVirtualChannel(%S, static %d, priority %lu): a pipe for shade", name, is_static, priority);
        *channel = reinterpret_cast<ULONG_PTR>(server);
        return S_OK;
    }
    trace(L"CreateVirtualChannel(%S, static %d, priority %lu): not implemented", name, is_static, priority);
    return E_NOTIMPL;
}

HRESULT Connection::QueryProperty(GUID query, ULONG num_in, ULONG num_out, PWRDS_PROPERTY_VALUE in,
                                  PWRDS_PROPERTY_VALUE out)
{
    (void)in;
    if (query == WTS_QUERY_AUDIOENUM_DLL && config::audio_playback() && num_out >= 1 && out) {
        // Which DLL gives the session its audio devices: ghost-audio.dll
        // (audio/dllmain.cpp), which MMDevAPI loads in each of the
        // session's programs that uses audio, and in the audio engine.
        // Unanswered, the session has no audio devices at all, whatever
        // the WinStation says. Asked over and over: told once.
        std::wstring dll = config::audio_enumerator_dll();
        size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
        auto* name = static_cast<WCHAR*>(CoTaskMemAlloc(bytes));
        if (!name) {
            return E_OUTOFMEMORY;
        }
        std::memcpy(name, dll.c_str(), bytes);
        out[0].Type = WRDS_VALUE_TYPE_STRING;
        out[0].u.strVal.size = static_cast<ULONG>(dll.size() + 1);
        out[0].u.strVal.pstrVal = name;
        if (!audio_enum_told_.exchange(true)) {
            trace(L"QueryProperty(WTS_QUERY_AUDIOENUM_DLL): %s", dll.c_str());
        }
        return S_OK;
    }
    trace(L"QueryProperty(%s %s, %lu in, %lu out): not implemented", property_name(query), guid_text(query).c_str(),
          num_in, num_out);
    return E_NOTIMPL;
}

HRESULT Connection::GetShadowConnection(IWRdsProtocolShadowConnection** out)
{
    trace(L"GetShadowConnection: not implemented");
    if (out) {
        *out = nullptr;
    }
    return E_NOTIMPL;
}

HRESULT Connection::NotifyCommandProcessCreated(ULONG session_id)
{
    trace(L"NotifyCommandProcessCreated: session %lu", session_id);
    return S_OK;
}

// --- IWRdsWddmIddProps ---

HRESULT Connection::GetHardwareId(WCHAR* id, DWORD count)
{
    std::wstring hw = config::idd_hardware_id();
    trace(L"GetHardwareId: %s", hw.c_str());
    if (!id || count == 0) {
        return E_POINTER;
    }
    if (hw.empty() || hw.size() >= count) {
        return E_FAIL;
    }
    copy(id, count, hw);
    return S_OK;
}

HRESULT Connection::OnDriverLoad(ULONG session_id, HANDLE_PTR driver)
{
    trace(L"OnDriverLoad: session %lu, handle %p", session_id, reinterpret_cast<void*>(driver));
    // Ours now (wtsprotocol.idl): what ghost-idd's IOCTLs go through. A
    // reconnection loads the old session's driver in place of the new one's.
    std::lock_guard<std::mutex> lock(idd_mutex_);
    if (idd_driver_) {
        CloseHandle(idd_driver_);
    }
    idd_driver_ = reinterpret_cast<HANDLE>(driver);
    send_size_locked();
    return S_OK;
}

HRESULT Connection::OnDriverUnload(ULONG session_id)
{
    trace(L"OnDriverUnload: session %lu", session_id);
    std::lock_guard<std::mutex> lock(idd_mutex_);
    if (idd_driver_) {
        CloseHandle(idd_driver_);
        idd_driver_ = nullptr;
    }
    return S_OK;
}

void Connection::set_size(uint32_t width, uint32_t height, uint32_t refresh_hz, uint32_t scale_percent)
{
    std::lock_guard<std::mutex> lock(idd_mutex_);
    want_width_ = width;
    want_height_ = height;
    want_refresh_ = refresh_hz;
    want_scale_ = scale_percent;
    send_size_locked();
}

void Connection::send_size_locked()
{
    if (!idd_driver_ || want_width_ == 0 || want_height_ == 0) {
        return;
    }
    // Only ghost-idd knows this IOCTL; another IDD (RdpIdd) refuses it.
    GhostIddSize size{want_width_, want_height_, want_refresh_, want_scale_};
    DWORD returned = 0;
    if (DeviceIoControl(idd_driver_, IOCTL_GHOST_IDD_SET_SIZE, &size, sizeof size, nullptr, 0, &returned, nullptr)) {
        trace(L"display: %ux%u at %u%%", size.width, size.height, size.scale_percent);
    } else {
        trace(L"display: %ux%u at %u%% refused (error %lu)", size.width, size.height, size.scale_percent,
              GetLastError());
    }
}

HRESULT Connection::EnableWddmIdd(BOOL enabled)
{
    trace(L"EnableWddmIdd: %d", enabled);
    return S_OK;
}

// --- IWRdsProtocolLogonErrorRedirector: logged, and left to LogonUI ---

HRESULT Connection::OnBeginPainting()
{
    trace(L"LogonUI: begin painting");
    return S_OK;
}

HRESULT Connection::RedirectStatus(LPCWSTR message, WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE* response)
{
    trace(L"LogonUI status: %s", message ? message : L"");
    if (response) {
        *response = WRDS_LOGON_ERR_NOT_HANDLED;
    }
    return S_OK;
}

HRESULT Connection::RedirectMessage(LPCWSTR caption, LPCWSTR message, UINT type,
                                    WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE* response)
{
    trace(L"LogonUI message (type %u): %s: %s", type, caption ? caption : L"", message ? message : L"");
    // An error before the user is signed in ("The requested session access
    // is denied" for someone the WinStation won't take): nobody sees the
    // session's LogonUI, so pass it to ghostd.exe, which ends the sign-in
    // with it, and dismiss it, rather than leave it up until TermService
    // gives up 30 seconds later.
    const bool error = (type & MB_ICONMASK) == MB_ICONERROR;
    if (error && !logged_on_) {
        FrameWriter f(kFailed);
        f.u32(static_cast<uint32_t>(E_ACCESSDENIED)).str(message && *message ? message : L"logon refused");
        link_->send(f);
        if (response) {
            *response = WRDS_LOGON_ERR_HANDLED_DONT_SHOW;
        }
        return S_OK;
    }
    if (response) {
        *response = WRDS_LOGON_ERR_NOT_HANDLED;
    }
    return S_OK;
}

HRESULT Connection::RedirectLogonError(LONG status, LONG substatus, LPCWSTR caption, LPCWSTR message, UINT type,
                                       WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE* response)
{
    trace(L"LogonUI error 0x%08lx/0x%08lx (type %u): %s: %s", static_cast<unsigned long>(status),
          static_cast<unsigned long>(substatus), type, caption ? caption : L"", message ? message : L"");
    FrameWriter f(kFailed);
    f.u32(static_cast<uint32_t>(status)).str(message ? message : L"logon failed");
    link_->send(f);
    if (response) {
        *response = WRDS_LOGON_ERR_NOT_HANDLED;
    }
    return S_OK;
}

}  // namespace wrds
