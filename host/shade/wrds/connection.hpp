// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// One GDP connection as TermService sees it: an IWRdsProtocolConnection
// that hands over the user's credentials, so TermService signs them in to a
// new session (or reconnects their disconnected one), and reports what
// happens to ghostd.exe over the control pipe.
//
// There is no wire protocol here: the GDP session itself is shade's
// business, started by ghostd.exe in the session this connection lands in.
// Display comes from a remote-session IDD (IWRdsWddmIddProps, ghost-idd)
// once it exists.

#pragma once

#include <windows.h>
#include <wtsprotocol.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "com_util.hpp"
#include "pipe_link.hpp"

namespace wrds {

class InputDevices;

// What ghostd.exe asks for: whose session, at what size, from where.
struct ClientRequest {
    std::wstring user;
    std::wstring domain;
    std::wstring password;
    uint32_t width = 0;
    uint32_t height = 0;
    std::wstring client_name;
    std::wstring client_address;

    ClientRequest() = default;
    ClientRequest(ClientRequest&&) = default;
    ClientRequest& operator=(ClientRequest&&) = default;
    ~ClientRequest() { wipe(); }
    void wipe();
    ClientRequest copy() const;
};

// The groups of WRDS_CONNECTION_SETTINGS fields the provider fills. While
// what TermService insists on is being found out, OnConnected is retried
// without each in turn when TermService rejects the settings
// (protocol_manager.cpp).
enum SettingsGroup : unsigned {
    kGroupCredentials = 1u << 0,
    kGroupShell = 1u << 1,
    kGroupDisplay = 1u << 2,
    kGroupInput = 1u << 3,
    kGroupRedirection = 1u << 4,
    kGroupProtocol = 1u << 5,
    kGroupClient = 1u << 6,
    kGroupTimeZone = 1u << 7,
    kGroupSessionLimits = 1u << 8,
    kGroupListener = 1u << 9,
    kGroupAll = (1u << 10) - 1,
};

class Connection final : public RefCounted,
                         public IWRdsProtocolConnection,
                         public IWRdsWddmIddProps,
                         public IWRdsProtocolLogonErrorRedirector {
public:
    Connection(std::shared_ptr<PipeLink> link, ClientRequest request);

    // What OnConnected passes TermService about this connection: the
    // fields of `groups`, the rest zero. `security`, the WinStation's
    // security descriptor, must outlive the use of `settings`.
    void fill_settings(WRDS_CONNECTION_SETTINGS& settings, unsigned groups,
                       const std::vector<uint8_t>& security) const;

    // Signalled when TermService closes the connection.
    HANDLE closed_event() const { return closed_; }

    // SIZE: the size and DPI scale (percent; 0 keeps it) the session should
    // be, for ghost-idd -- now, or when its device loads.
    void set_size(uint32_t width, uint32_t height, uint32_t refresh_hz, uint32_t scale_percent);

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override;
    WRDS_IMPLEMENT_REFCOUNT

    // IWRdsProtocolConnection
    HRESULT STDMETHODCALLTYPE GetLogonErrorRedirector(IWRdsProtocolLogonErrorRedirector** out) override;
    HRESULT STDMETHODCALLTYPE AcceptConnection() override;
    HRESULT STDMETHODCALLTYPE GetClientData(WRDS_CLIENT_DATA* data) override;
    HRESULT STDMETHODCALLTYPE GetClientMonitorData(UINT* num_monitors, UINT* primary) override;
    HRESULT STDMETHODCALLTYPE GetUserCredentials(WRDS_USER_CREDENTIAL* creds) override;
    HRESULT STDMETHODCALLTYPE GetLicenseConnection(IWRdsProtocolLicenseConnection** out) override;
    HRESULT STDMETHODCALLTYPE AuthenticateClientToSession(WRDS_SESSION_ID* session) override;
    HRESULT STDMETHODCALLTYPE NotifySessionId(WRDS_SESSION_ID* session, HANDLE_PTR session_handle) override;
    HRESULT STDMETHODCALLTYPE GetInputHandles(HANDLE_PTR* keyboard, HANDLE_PTR* mouse, HANDLE_PTR* beep) override;
    HRESULT STDMETHODCALLTYPE GetVideoHandle(HANDLE_PTR* video) override;
    HRESULT STDMETHODCALLTYPE ConnectNotify(ULONG session_id) override;
    HRESULT STDMETHODCALLTYPE IsUserAllowedToLogon(ULONG session_id, HANDLE_PTR token, WCHAR* domain,
                                                   WCHAR* user) override;
    HRESULT STDMETHODCALLTYPE SessionArbitrationEnumeration(HANDLE_PTR token, BOOL single_session,
                                                            ULONG* session_ids, ULONG* count) override;
    HRESULT STDMETHODCALLTYPE LogonNotify(HANDLE_PTR token, WCHAR* user, WCHAR* domain, WRDS_SESSION_ID* session,
                                          PWRDS_CONNECTION_SETTINGS settings) override;
    HRESULT STDMETHODCALLTYPE PreDisconnect(ULONG reason) override;
    HRESULT STDMETHODCALLTYPE DisconnectNotify() override;
    HRESULT STDMETHODCALLTYPE Close() override;
    HRESULT STDMETHODCALLTYPE GetProtocolStatus(WRDS_PROTOCOL_STATUS* status) override;
    HRESULT STDMETHODCALLTYPE GetLastInputTime(ULONG64* time) override;
    HRESULT STDMETHODCALLTYPE SetErrorInfo(ULONG error) override;
    HRESULT STDMETHODCALLTYPE CreateVirtualChannel(CHAR* endpoint, BOOL is_static, ULONG priority,
                                                   ULONG_PTR* channel) override;
    HRESULT STDMETHODCALLTYPE QueryProperty(GUID query, ULONG num_in, ULONG num_out, PWRDS_PROPERTY_VALUE in,
                                            PWRDS_PROPERTY_VALUE out) override;
    HRESULT STDMETHODCALLTYPE GetShadowConnection(IWRdsProtocolShadowConnection** out) override;
    HRESULT STDMETHODCALLTYPE NotifyCommandProcessCreated(ULONG session_id) override;

    // IWRdsWddmIddProps
    HRESULT STDMETHODCALLTYPE GetHardwareId(WCHAR* id, DWORD count) override;
    HRESULT STDMETHODCALLTYPE OnDriverLoad(ULONG session_id, HANDLE_PTR driver) override;
    HRESULT STDMETHODCALLTYPE OnDriverUnload(ULONG session_id) override;
    HRESULT STDMETHODCALLTYPE EnableWddmIdd(BOOL enabled) override;

    // IWRdsProtocolLogonErrorRedirector
    HRESULT STDMETHODCALLTYPE OnBeginPainting() override;
    HRESULT STDMETHODCALLTYPE RedirectStatus(LPCWSTR message, WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE* response) override;
    HRESULT STDMETHODCALLTYPE RedirectMessage(LPCWSTR caption, LPCWSTR message, UINT type,
                                              WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE* response) override;
    HRESULT STDMETHODCALLTYPE RedirectLogonError(LONG status, LONG substatus, LPCWSTR caption, LPCWSTR message,
                                                 UINT type, WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE* response) override;

private:
    ~Connection() override;

    // Logs a line and sends it to ghostd.exe as a TRACE.
    void trace(_Printf_format_string_ const wchar_t* fmt, ...);
    // Passes the wanted size to ghost-idd, if its device is loaded.
    void send_size_locked();
    template <class T>
    void fill_common(T& s, unsigned groups) const;

    std::shared_ptr<PipeLink> link_;
    ClientRequest request_;
    unsigned id_;
    HANDLE closed_;
    // Whether LogonNotify came: until then a LogonUI error ends the sign-in.
    std::atomic<bool> logged_on_{false};
    // The session TermService created for this connection (NotifySessionId).
    static constexpr unsigned long kNoSession = ~0ul;
    std::atomic<unsigned long> session_id_{kNoSession};
    // Its keyboard and mouse, from GetInputHandles on, and the session they
    // were made for: reconnecting someone, TermService moves the connection
    // to their old session and asks again, for that session's.
    std::unique_ptr<InputDevices> input_;
    unsigned long input_session_ = kNoSession;
    // The session's ghost-idd device (OnDriverLoad), and the size and scale it
    // should be: CONNECT's size, then each SIZE's. All under idd_mutex_.
    std::mutex idd_mutex_;
    HANDLE idd_driver_ = nullptr;
    uint32_t want_width_ = 0;
    uint32_t want_height_ = 0;
    uint32_t want_refresh_ = 0;
    uint32_t want_scale_ = 0;
    // shade's ends of the virtual channels TermService opened
    // (CreateVirtualChannel), kept until the connection goes: ghostd.exe
    // duplicates them by value, which must not name something else by then.
    std::mutex channel_mutex_;
    std::vector<HANDLE> channel_ends_;
    // Whether WTS_QUERY_AUDIOENUM_DLL's answer has been logged.
    std::atomic<bool> audio_enum_told_{false};
};

}  // namespace wrds
