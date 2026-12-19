// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The client's side of RDS licensing ([MS-RDPELE]), which TermService runs
// with every connection, whatever its protocol: without it, it refuses the
// connection (ERRINFO_LICENSE_CANT_FINISH_PROTOCOL). An RDP client does
// this itself; for GDP the provider stands in for it, as Horizon's does.
//
// TermService hands each server message to RequestClientLicense and takes
// the client's answer back from the same call (SendClientLicense, which
// wtsprotocol.idl suggests, is handled too):
//
//   License Request    -> New License Request: a premaster secret,
//                         encrypted to the server's certificate
//   Platform Challenge -> Platform Challenge Response: the challenge and a
//                         hardware ID, under keys derived from that secret
//   Error Alert (STATUS_VALID_CLIENT), or a New/Upgrade License: done
//
// Under Per User licensing nothing comes back to keep; under Per Device the
// license that does isn't kept either, but the hardware ID is stable for a
// user and client, so the server reissues the same one.

#pragma once

#include <windows.h>
#include <wtsprotocol.h>

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "com_util.hpp"

namespace wrds {

namespace license {

using Bytes = std::vector<uint8_t>;

// The keys a premaster secret and the two randoms make ([MS-RDPELE] 5.1.3).
struct Keys {
    std::array<uint8_t, 16> mac_salt{};
    std::array<uint8_t, 16> encryption{};
};
Keys derive_keys(const uint8_t premaster[48], const uint8_t client_random[32], const uint8_t server_random[32]);

// [MS-RDPELE] 5.1.4's MAC of `data`.
std::array<uint8_t, 16> mac(const std::array<uint8_t, 16>& mac_salt, const Bytes& data);

// RC4 of `data` under `key`, from the start of the key stream.
Bytes rc4(const std::array<uint8_t, 16>& key, const Bytes& data);

// The server's RSA public key, from a proprietary certificate or the last
// certificate of an X.509 chain; modulus little-endian, as RDP has it.
struct PublicKey {
    Bytes modulus;
    uint32_t exponent = 0;
};
bool parse_server_certificate(const Bytes& cert, PublicKey& key, std::wstring& kind);

// Raw RSA of a little-endian value; the result is little-endian, the
// modulus's length.
bool rsa_encrypt(const PublicKey& key, const Bytes& value_le, Bytes& out_le);

}  // namespace license

class LicenseConnection final : public RefCounted, public IWRdsProtocolLicenseConnection {
public:
    // `trace` reports progress; `user` and `client` name the client to the
    // server and seed its hardware ID.
    LicenseConnection(std::function<void(const std::wstring&)> trace, std::wstring user, std::wstring client);

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override;
    WRDS_IMPLEMENT_REFCOUNT

    HRESULT STDMETHODCALLTYPE RequestLicensingCapabilities(PWRDS_LICENSE_CAPABILITIES caps, ULONG* size) override;
    HRESULT STDMETHODCALLTYPE SendClientLicense(PBYTE data, ULONG size) override;
    HRESULT STDMETHODCALLTYPE RequestClientLicense(PBYTE reserve1, ULONG reserve2, PBYTE out, ULONG* size) override;
    HRESULT STDMETHODCALLTYPE ProtocolComplete(ULONG complete) override;

private:
    ~LicenseConnection() override;

    void trace(_Printf_format_string_ const wchar_t* fmt, ...);
    // A message from the server, with or without the preamble; any answer
    // waits in answer_.
    bool on_server_message(const uint8_t* data, size_t size);
    bool on_license_request(const license::Bytes& body);
    bool on_platform_challenge(const license::Bytes& body);
    void on_error_alert(const license::Bytes& body);
    void answer(uint8_t type, const license::Bytes& body);

    std::function<void(const std::wstring&)> trace_;
    std::string user_;    // ANSI, as the protocol carries them
    std::string client_;
    std::array<uint8_t, 20> hwid_{};
    std::array<uint8_t, 32> client_random_{};
    std::array<uint8_t, 48> premaster_{};
    license::Keys keys_;
    // Whether TermService's messages carry the licensing preamble; the
    // answers follow suit.
    bool preamble_ = true;
    license::Bytes answer_;
};

}  // namespace wrds
