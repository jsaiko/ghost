// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The protocol manager TermService creates for the GDP-Tcp WinStation, and
// its listener. "Listening" means serving the control pipe: each ghostd.exe
// connection to it becomes one incoming RDS connection.

#pragma once

#include <windows.h>
#include <wtsprotocol.h>

#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "com_util.hpp"

namespace wrds {

class Connection;
class PipeLink;
struct ClientRequest;

// {6F32DA9C-4DDC-4811-8B39-3AEE4FF21341}, as registered under the
// WinStation's LoadableProtocol_Object (service/src/wrds.rs).
constexpr CLSID kClsidProtocolManager = {
    0x6f32da9c, 0x4ddc, 0x4811, {0x8b, 0x39, 0x3a, 0xee, 0x4f, 0xf2, 0x13, 0x41}};

class ProtocolManager final : public RefCounted, public IWRdsProtocolManager {
public:
    ProtocolManager();

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override;
    WRDS_IMPLEMENT_REFCOUNT

    HRESULT STDMETHODCALLTYPE Initialize(IWRdsProtocolSettings* settings_iface, PWRDS_SETTINGS settings) override;
    HRESULT STDMETHODCALLTYPE CreateListener(WCHAR* name, IWRdsProtocolListener** out) override;
    HRESULT STDMETHODCALLTYPE NotifyServiceStateChange(WRDS_SERVICE_STATE* state) override;
    HRESULT STDMETHODCALLTYPE NotifySessionOfServiceStart(WRDS_SESSION_ID* session) override;
    HRESULT STDMETHODCALLTYPE NotifySessionOfServiceStop(WRDS_SESSION_ID* session) override;
    HRESULT STDMETHODCALLTYPE NotifySessionStateChange(WRDS_SESSION_ID* session, ULONG event) override;
    HRESULT STDMETHODCALLTYPE NotifySettingsChange(PWRDS_SETTINGS settings) override;
    HRESULT STDMETHODCALLTYPE Uninitialize() override;

private:
    ~ProtocolManager() override;
};

class Listener final : public RefCounted, public IWRdsProtocolListener {
public:
    explicit Listener(std::wstring name);

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override;
    WRDS_IMPLEMENT_REFCOUNT

    HRESULT STDMETHODCALLTYPE GetSettings(WRDS_LISTENER_SETTING_LEVEL level, PWRDS_LISTENER_SETTINGS settings) override;
    HRESULT STDMETHODCALLTYPE StartListen(IWRdsProtocolListenerCallback* callback) override;
    HRESULT STDMETHODCALLTYPE StopListen() override;

private:
    ~Listener() override;
    void accept_loop();
    void serve_client(HANDLE pipe);
    // Hands TermService the connection (OnConnected).
    HRESULT offer(const std::shared_ptr<PipeLink>& link, const ClientRequest& request, Ref<Connection>& conn,
                  Ref<IWRdsProtocolConnectionCallback>& callback);

    std::wstring name_;
    Ref<IWRdsProtocolListenerCallback> callback_;
    HANDLE stop_;
    std::thread acceptor_;
    std::mutex clients_mutex_;
    std::vector<std::thread> clients_;
};

}  // namespace wrds
