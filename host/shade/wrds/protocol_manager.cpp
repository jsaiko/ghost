// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "protocol_manager.hpp"

#include <sddl.h>

#include <atomic>
#include <memory>

#include "config.hpp"
#include "connection.hpp"
#include "pipe_link.hpp"
#include "wrds_log.hpp"

namespace wrds {

namespace {

// SYSTEM (ghostd.exe) and Administrators (ghostd wrds test). The provider's
// own account (NetworkService, the pipe's owner) needs read and write too:
// making each further instance is checked against this ACL, for the
// instance's access and FILE_CREATE_PIPE_INSTANCE. Another NetworkService
// process could open it as a client, which gets nothing a password it
// already knows wouldn't; and ghostd.exe talks only to TermService's server.
// The test opens its own pipe to the account it runs as.
#ifndef WRDS_PIPE_SDDL
#define WRDS_PIPE_SDDL L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;FRFW;;;OW)(A;;FRFW;;;NS)"
#endif
constexpr wchar_t kPipeSddl[] = WRDS_PIPE_SDDL;

// How long ghostd.exe has to send CONNECT, and TermService to close a
// connection after it broke.
constexpr DWORD kConnectTimeoutMs = 10000;
constexpr DWORD kCloseTimeoutMs = 60000;

void send_failed(PipeLink& link, HRESULT hr, const wchar_t* what)
{
    wchar_t text[600];
    WRDS_LOG(L"%s failed: %s", what, hr_text(hr, text, 600));
    FrameWriter f(kFailed);
    f.u32(static_cast<uint32_t>(hr)).str(std::wstring(what) + L": " + text);
    link.send(f);
}

}  // namespace

// --- ProtocolManager ---

ProtocolManager::ProtocolManager()
{
    WRDS_LOG(L"protocol manager created");
}

ProtocolManager::~ProtocolManager()
{
    WRDS_LOG(L"protocol manager released");
}

HRESULT ProtocolManager::QueryInterface(REFIID riid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IWRdsProtocolManager)) {
        *out = static_cast<IWRdsProtocolManager*>(this);
        AddRef();
        return S_OK;
    }
    WRDS_LOG(L"ProtocolManager::QueryInterface(%s): no", guid_text(riid).c_str());
    return E_NOINTERFACE;
}

HRESULT ProtocolManager::Initialize(IWRdsProtocolSettings* settings_iface, PWRDS_SETTINGS settings)
{
    (void)settings_iface;
    WRDS_LOG(L"Initialize (settings type %d)", settings ? static_cast<int>(settings->WRdsSettingType) : -1);
    return S_OK;
}

HRESULT ProtocolManager::CreateListener(WCHAR* name, IWRdsProtocolListener** out)
{
    WRDS_LOG(L"CreateListener(%s)", name ? name : L"");
    if (!out) {
        return E_POINTER;
    }
    *out = new (std::nothrow) Listener(name ? name : L"");
    return *out ? S_OK : E_OUTOFMEMORY;
}

HRESULT ProtocolManager::NotifyServiceStateChange(WRDS_SERVICE_STATE* state)
{
    WRDS_LOG(L"NotifyServiceStateChange(service %d, drain %d)", state ? static_cast<int>(state->RcmServiceState) : -1,
             state ? static_cast<int>(state->RcmDrainState) : -1);
    return S_OK;
}

HRESULT ProtocolManager::NotifySessionOfServiceStart(WRDS_SESSION_ID* session)
{
    WRDS_LOG(L"NotifySessionOfServiceStart(%lu)", session ? session->SessionId : 0);
    return S_OK;
}

HRESULT ProtocolManager::NotifySessionOfServiceStop(WRDS_SESSION_ID* session)
{
    WRDS_LOG(L"NotifySessionOfServiceStop(%lu)", session ? session->SessionId : 0);
    return S_OK;
}

HRESULT ProtocolManager::NotifySessionStateChange(WRDS_SESSION_ID* session, ULONG event)
{
    WRDS_LOG(L"NotifySessionStateChange(%lu, event %lu)", session ? session->SessionId : 0, event);
    return S_OK;
}

HRESULT ProtocolManager::NotifySettingsChange(PWRDS_SETTINGS settings)
{
    (void)settings;
    WRDS_LOG(L"NotifySettingsChange");
    return S_OK;
}

HRESULT ProtocolManager::Uninitialize()
{
    WRDS_LOG(L"Uninitialize");
    return S_OK;
}

// --- Listener ---

Listener::Listener(std::wstring name) : name_(std::move(name)), stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
{
}

Listener::~Listener()
{
    StopListen();
    CloseHandle(stop_);
    WRDS_LOG(L"listener %s released", name_.c_str());
}

HRESULT Listener::QueryInterface(REFIID riid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IWRdsProtocolListener)) {
        *out = static_cast<IWRdsProtocolListener*>(this);
        AddRef();
        return S_OK;
    }
    WRDS_LOG(L"Listener::QueryInterface(%s): no", guid_text(riid).c_str());
    return E_NOINTERFACE;
}

HRESULT Listener::GetSettings(WRDS_LISTENER_SETTING_LEVEL level, PWRDS_LISTENER_SETTINGS settings)
{
    WRDS_LOG(L"listener %s: GetSettings(level %d)", name_.c_str(), static_cast<int>(level));
    if (!settings) {
        return E_POINTER;
    }
    if (level != WRDS_LISTENER_SETTING_LEVEL_1) {
        return E_INVALIDARG;
    }
    ZeroMemory(settings, sizeof *settings);
    settings->WRdsListenerSettingLevel = WRDS_LISTENER_SETTING_LEVEL_1;
    settings->WRdsListenerSetting.WRdsListenerSettings1.MaxProtocolListenerConnectionCount = ULONG_MAX;
    return S_OK;
}

HRESULT Listener::StartListen(IWRdsProtocolListenerCallback* callback)
{
    WRDS_LOG(L"listener %s: StartListen", name_.c_str());
    if (!callback) {
        return E_POINTER;
    }
    if (acceptor_.joinable()) {
        return E_UNEXPECTED;
    }
    callback_ = Ref<IWRdsProtocolListenerCallback>(callback);
    ResetEvent(stop_);
    acceptor_ = std::thread([this] { accept_loop(); });
    return S_OK;
}

HRESULT Listener::StopListen()
{
    if (!acceptor_.joinable()) {
        return S_OK;
    }
    WRDS_LOG(L"listener %s: StopListen", name_.c_str());
    SetEvent(stop_);
    acceptor_.join();
    std::vector<std::thread> clients;
    {
        std::lock_guard lock(clients_mutex_);
        clients.swap(clients_);
    }
    for (std::thread& t : clients) {
        t.join();
    }
    callback_ = Ref<IWRdsProtocolListenerCallback>();
    return S_OK;
}

void Listener::accept_loop()
{
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kPipeSddl, SDDL_REVISION_1, &sd, nullptr)) {
        WRDS_LOG(L"control pipe: cannot build its security descriptor (%lu)", GetLastError());
        return;
    }
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // The first instance must be ours: anyone could have made a pipe of
    // this name first, to collect what ghostd.exe sends.
    bool first = true;

    while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
        HANDLE pipe = CreateNamedPipeW(kPipeName,
                                       PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
                                           (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                       PIPE_UNLIMITED_INSTANCES, kMaxFrame, kMaxFrame, 0, &sa);
        if (pipe == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            WRDS_LOG(L"control pipe: cannot create %s (%lu)%s", kPipeName, err,
                     first && err == ERROR_ACCESS_DENIED ? L"; another process holds the name" : L"");
            WaitForSingleObject(stop_, 5000);
            continue;
        }
        if (first) {
            WRDS_LOG(L"control pipe: listening on %s", kPipeName);
            first = false;
        }

        ResetEvent(ov.hEvent);
        bool connected = ConnectNamedPipe(pipe, &ov) != 0;
        DWORD err = connected ? 0 : GetLastError();
        if (err == ERROR_PIPE_CONNECTED) {
            connected = true;
        } else if (err == ERROR_IO_PENDING) {
            HANDLE wait[2] = {ov.hEvent, stop_};
            DWORD n = 0;
            if (WaitForMultipleObjects(2, wait, FALSE, INFINITE) != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ov);
                GetOverlappedResult(pipe, &ov, &n, TRUE);
                CloseHandle(pipe);
                break;
            }
            connected = GetOverlappedResult(pipe, &ov, &n, FALSE) != 0;
        }
        if (!connected) {
            WRDS_LOG(L"control pipe: connect failed (%lu)", GetLastError());
            CloseHandle(pipe);
            continue;
        }
        std::lock_guard lock(clients_mutex_);
        clients_.emplace_back([this, pipe] { serve_client(pipe); });
    }

    CloseHandle(ov.hEvent);
    LocalFree(sd);
}

HRESULT Listener::offer(const std::shared_ptr<PipeLink>& link, const ClientRequest& request, Ref<Connection>& conn,
                        Ref<IWRdsProtocolConnectionCallback>& callback)
{
    // Which settings TermService accepts isn't documented, and it says
    // only E_INVALIDARG about the rest. So: everything, then everything but
    // each group in turn, then the bare minimum, until it takes one -- and
    // that's the first tried from then on, unless SettingsGroups says
    // otherwise.
    //
    // Everything but the credentials: TermService takes them in the
    // settings, but then closes the connection at once for most users
    // (all but admins of long standing, it seems), with no reason given.
    // Without them, it asks GetUserCredentials, as it does an RDP client.
    constexpr unsigned kAll = kGroupAll & ~kGroupCredentials;
    static std::atomic<unsigned> accepted{kAll};
    unsigned first = accepted.load();
    config::settings_groups(first);
    std::vector<unsigned> attempts{first, kAll};
    for (unsigned bit = kGroupCredentials << 1; bit < kGroupAll; bit <<= 1) {
        attempts.push_back(kAll & ~bit);
    }
    attempts.push_back(kGroupListener);
    attempts.push_back(0);

    const std::vector<uint8_t> security = config::winstation_security(name_);
    if (security.empty()) {
        WRDS_LOG(L"listener %s: no valid Security or DefaultSecurity for the WinStation", name_.c_str());
    }

    HRESULT hr = E_FAIL;
    for (size_t i = 0; i < attempts.size(); ++i) {
        unsigned groups = attempts[i];
        if (i > 0 && groups == attempts[0]) {
            continue;
        }
        conn = Ref<Connection>::adopt(new Connection(link, request.copy()));
        WRDS_CONNECTION_SETTINGS settings;
        conn->fill_settings(settings, groups, security);
        hr = callback_->OnConnected(static_cast<IWRdsProtocolConnection*>(conn.get()), &settings, callback.put());
        SecureZeroMemory(&settings, sizeof settings);
        wchar_t text[600];
        wchar_t line[700];
        _snwprintf_s(line, _TRUNCATE, L"OnConnected with settings groups 0x%03x: %s", groups,
                     hr_text(hr, text, 600));
        WRDS_LOG(L"%s", line);
        link->trace(line);
        if (SUCCEEDED(hr) && callback) {
            accepted = groups;
            return hr;
        }
        conn = Ref<Connection>();
        if (hr != E_INVALIDARG) {
            return hr;
        }
    }
    return hr;
}

void Listener::serve_client(HANDLE pipe)
{
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    auto link = std::make_shared<PipeLink>(pipe);
    ULONG pid = 0;
    GetNamedPipeClientProcessId(pipe, &pid);
    WRDS_LOG(L"control pipe: client process %lu connected", pid);

    // CONNECT first.
    std::vector<std::vector<uint8_t>> frames;
    ULONGLONG deadline = GetTickCount64() + kConnectTimeoutMs;
    while (frames.empty()) {
        ULONGLONG now = GetTickCount64();
        HANDLE wait[2] = {link->read_event(), stop_};
        if (now >= deadline || !link->start_read() ||
            WaitForMultipleObjects(2, wait, FALSE, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0 ||
            !link->finish_read(frames)) {
            WRDS_LOG(L"control pipe: client %lu sent no request", pid);
            link->close();
            if (SUCCEEDED(co)) {
                CoUninitialize();
            }
            return;
        }
    }

    ClientRequest request;
    {
        FrameReader r(frames[0]);
        if (r.type() == kConnect) {
            request.user = r.str();
            request.domain = r.str();
            request.password = r.str();
            request.width = r.u32();
            request.height = r.u32();
            request.client_name = r.str();
            request.client_address = r.str();
        }
        bool ok = r.type() == kConnect && r.ok() && !request.user.empty();
        for (auto& f : frames) {
            SecureZeroMemory(f.data(), f.size());
        }
        frames.clear();
        if (!ok) {
            WRDS_LOG(L"control pipe: client %lu sent a bad request", pid);
            send_failed(*link, E_INVALIDARG, L"request");
            link->close();
            if (SUCCEEDED(co)) {
                CoUninitialize();
            }
            return;
        }
    }

    {
        Ref<Connection> conn;
        Ref<IWRdsProtocolConnectionCallback> callback;
        HRESULT hr = offer(link, request, conn, callback);
        request.wipe();

        if (FAILED(hr) || !callback) {
            send_failed(*link, FAILED(hr) ? hr : E_POINTER, L"OnConnected");
        } else {
            WRDS_LOG(L"control pipe: client %lu: OnConnected", pid);
            // The provider is ready at once: there is no client handshake
            // to finish first. TermService waits for this before anything
            // else, AcceptConnection included (Horizon's provider does the
            // same; wtsprotocol.idl's comments have it the other way round).
            {
                HRESULT r = callback->OnReady();
                wchar_t text[600];
                wchar_t line[700];
                _snwprintf_s(line, _TRUNCATE, L"OnReady: %s", hr_text(r, text, 600));
                WRDS_LOG(L"control pipe: client %lu: %s", pid, line);
                link->trace(line);
                if (FAILED(r)) {
                    send_failed(*link, r, L"OnReady");
                }
            }
            bool peer_gone = !link->start_read();
            bool broken = false;
            auto break_connection = [&](const wchar_t* why) {
                if (broken) {
                    return;
                }
                broken = true;
                HRESULT b = callback->BrokenConnection(0, 0);
                wchar_t text[600];
                WRDS_LOG(L"control pipe: client %lu: %s; BrokenConnection: %s", pid, why, hr_text(b, text, 600));
            };
            if (peer_gone) {
                break_connection(L"ghostd.exe went away");
            }

            for (;;) {
                HANDLE wait[3];
                DWORD count = 0;
                wait[count++] = conn->closed_event();
                wait[count++] = stop_;
                const DWORD read_index = peer_gone ? MAXDWORD : count;
                if (!peer_gone) {
                    wait[count++] = link->read_event();
                }
                DWORD w = WaitForMultipleObjects(count, wait, FALSE, broken ? kCloseTimeoutMs : INFINITE);
                if (w == WAIT_OBJECT_0) {
                    break;  // TermService closed the connection
                }
                if (w == WAIT_OBJECT_0 + 1) {
                    break_connection(L"the listener is stopping");
                    WaitForSingleObject(conn->closed_event(), 5000);
                    break;
                }
                if (w == WAIT_TIMEOUT) {
                    WRDS_LOG(L"control pipe: client %lu: TermService did not close the connection", pid);
                    break;
                }
                if (w == WAIT_OBJECT_0 + read_index) {
                    bool alive = link->finish_read(frames);
                    for (auto& f : frames) {
                        FrameReader r(f);
                        if (r.type() == kDisconnect) {
                            break_connection(L"ghostd.exe disconnected");
                        } else if (r.type() == kSize) {
                            uint32_t width = r.u32();
                            uint32_t height = r.u32();
                            uint32_t refresh = r.u32();
                            uint32_t scale = r.u32();
                            if (r.ok()) {
                                conn->set_size(width, height, refresh, scale);
                            }
                        }
                    }
                    frames.clear();
                    if (!alive || !link->start_read()) {
                        peer_gone = true;
                        break_connection(L"ghostd.exe went away");
                    }
                    continue;
                }
                WRDS_LOG(L"control pipe: client %lu: wait failed (%lu)", pid, GetLastError());
                break;
            }
        }
        link->close();
    }
    WRDS_LOG(L"control pipe: client %lu done", pid);
    if (SUCCEEDED(co)) {
        CoUninitialize();
    }
}

}  // namespace wrds
