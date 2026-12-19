// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// ghost-wrds against a stand-in for TermService: a listener callback that
// makes the calls TermService makes on a connection, in its order, while
// this test plays ghostd.exe on the control pipe. Built with a pipe name and
// ACL of its own (CMakeLists.txt), so it runs unelevated beside a real one.

#include <windows.h>
#include <wtsprotocol.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "wrds/com_util.hpp"
#include "wrds/config.hpp"
#include "wrds/license.hpp"
#include "wrds/pipe_link.hpp"
#include "wrds/protocol_manager.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            std::fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                              \
        }                                                              \
    } while (0)

using wrds::license::Bytes;

void put16(Bytes& b, uint16_t v)
{
    b.push_back(uint8_t(v));
    b.push_back(uint8_t(v >> 8));
}

void put32(Bytes& b, uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        b.push_back(uint8_t(v >> (8 * i)));
    }
}

void put_blob(Bytes& b, uint16_t type, const Bytes& data)
{
    put16(b, type);
    put16(b, static_cast<uint16_t>(data.size()));
    b.insert(b.end(), data.begin(), data.end());
}

uint16_t get16(const uint8_t* p)
{
    return uint16_t(p[0] | p[1] << 8);
}

uint32_t get32(const uint8_t* p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

Bytes with_preamble(uint8_t type, const Bytes& body)
{
    Bytes m{type, 0x83};
    put16(m, static_cast<uint16_t>(body.size() + 4));
    m.insert(m.end(), body.begin(), body.end());
    return m;
}

// Hands the provider a server message as TermService does, in
// RequestClientLicense's "reserved" input, and takes its answer; checks the
// answer's preamble and returns its body.
Bytes client_answer(IWRdsProtocolLicenseConnection* lic, Bytes server_msg, uint8_t expected_type)
{
    BYTE out[4096];
    ULONG n = 0;
    // Asked with no room first, as a caller sizing its buffer would.
    CHECK(lic->RequestClientLicense(server_msg.data(), static_cast<ULONG>(server_msg.size()), nullptr, &n) ==
          HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    CHECK(n > 4 && n <= sizeof out);
    CHECK(lic->RequestClientLicense(server_msg.data(), static_cast<ULONG>(server_msg.size()), out, &n) == S_OK);
    CHECK(n >= 4 && out[0] == expected_type && out[1] == 0x03 && get16(out + 2) == n);
    return Bytes(out + 4, out + n);
}

// RDS licensing's server side, as TermService runs it: a proprietary
// certificate, a platform challenge, then STATUS_VALID_CLIENT.
// One read or write on an overlapped handle, waited for: the bytes moved,
// or -1.
long overlapped_io(HANDLE h, bool write, char* buf, DWORD len)
{
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    BOOL ok = write ? WriteFile(h, buf, len, nullptr, &ov) : ReadFile(h, buf, len, nullptr, &ov);
    DWORD n = 0;
    if (!ok && GetLastError() != ERROR_IO_PENDING) {
        CloseHandle(ov.hEvent);
        return -1;
    }
    ok = GetOverlappedResult(h, &ov, &n, TRUE);
    CloseHandle(ov.hEvent);
    return ok ? static_cast<long>(n) : -1;
}

void license_exchange(IWRdsProtocolLicenseConnection* lic)
{
    WRDS_LICENSE_CAPABILITIES caps{};
    ULONG cb = sizeof caps;
    CHECK(lic->RequestLicensingCapabilities(&caps, &cb) == S_OK);
    CHECK(caps.KeyExchangeAlg == WRDS_KEY_EXCHANGE_ALG_RSA && caps.fAuthenticateServer);

    BCRYPT_KEY_HANDLE key = nullptr;
    CHECK(BCryptGenerateKeyPair(BCRYPT_RSA_ALG_HANDLE, &key, 1024, 0) == 0);
    CHECK(BCryptFinalizeKeyPair(key, 0) == 0);
    ULONG blob_len = 0;
    BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, nullptr, 0, &blob_len, 0);
    Bytes pub(blob_len);
    CHECK(BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, pub.data(), blob_len, &blob_len, 0) == 0);
    auto* hdr = reinterpret_cast<BCRYPT_RSAKEY_BLOB*>(pub.data());
    const uint8_t* exp_be = pub.data() + sizeof *hdr;
    const uint8_t* mod_be = exp_be + hdr->cbPublicExp;
    const size_t modlen = hdr->cbModulus;
    uint32_t exponent = 0;
    for (ULONG i = 0; i < hdr->cbPublicExp; ++i) {
        exponent = exponent << 8 | exp_be[i];
    }

    // The proprietary certificate: an RSA1 blob, modulus little-endian
    // with 8 bytes of padding.
    Bytes rsa1;
    put32(rsa1, 0x31415352);
    put32(rsa1, static_cast<uint32_t>(modlen + 8));
    put32(rsa1, static_cast<uint32_t>(modlen * 8));
    put32(rsa1, static_cast<uint32_t>(modlen - 1));
    put32(rsa1, exponent);
    for (size_t i = 0; i < modlen; ++i) {
        rsa1.push_back(mod_be[modlen - 1 - i]);
    }
    rsa1.insert(rsa1.end(), 8, 0);
    Bytes cert;
    put32(cert, 1);  // CERT_CHAIN_VERSION_1
    put32(cert, 1);
    put32(cert, 1);
    put_blob(cert, 0x0006, rsa1);
    put_blob(cert, 0x0008, Bytes(72, 0));

    Bytes server_random(32);
    BCryptGenRandom(nullptr, server_random.data(), 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    Bytes request = server_random;
    put32(request, 0x00060000);
    const wchar_t company[] = L"Microsoft Corporation";
    put32(request, sizeof company);
    request.insert(request.end(), reinterpret_cast<const uint8_t*>(company),
                   reinterpret_cast<const uint8_t*>(company) + sizeof company);
    const wchar_t product[] = L"A02";
    put32(request, sizeof product);
    request.insert(request.end(), reinterpret_cast<const uint8_t*>(product),
                   reinterpret_cast<const uint8_t*>(product) + sizeof product);
    Bytes exchange;
    put32(exchange, 1);
    put_blob(request, 0x000D, exchange);
    put_blob(request, 0x0003, cert);
    put32(request, 1);
    const char scope[] = "microsoft.com";
    put_blob(request, 0x000E, Bytes(scope, scope + sizeof scope));
    Bytes msg = with_preamble(0x01, request);

    // New License Request: decrypt the premaster secret with the private key.
    Bytes nlr = client_answer(lic, msg, 0x13);
    CHECK(nlr.size() > 44 + 4 + modlen + 8);
    if (nlr.size() <= 44 + 4 + modlen + 8) {
        BCryptDestroyKey(key);
        return;
    }
    CHECK(get32(nlr.data()) == 1);
    const uint8_t* client_random = nlr.data() + 8;
    const uint8_t* blob = nlr.data() + 40;
    CHECK(get16(blob) == 0x0002 && get16(blob + 2) == modlen + 8);
    Bytes enc_be(modlen);
    for (size_t i = 0; i < modlen; ++i) {
        enc_be[i] = blob[4 + modlen - 1 - i];
    }
    Bytes dec_be(modlen);
    ULONG got = 0;
    CHECK(BCryptDecrypt(key, enc_be.data(), static_cast<ULONG>(modlen), nullptr, nullptr, 0, dec_be.data(),
                        static_cast<ULONG>(modlen), &got, BCRYPT_PAD_NONE) == 0);
    uint8_t premaster[48];
    for (size_t i = 0; i < 48; ++i) {
        premaster[i] = dec_be[modlen - 1 - i];
    }
    const uint8_t* names = blob + 4 + modlen + 8;
    CHECK(get16(names) == 0x000F);
    CHECK(std::string(reinterpret_cast<const char*>(names + 4)) == "alice");
    const uint8_t* machine = names + 4 + get16(names + 2);
    CHECK(get16(machine) == 0x0010);
    CHECK(std::string(reinterpret_cast<const char*>(machine + 4)) == "client-pc");

    // Platform Challenge under the keys both sides derive.
    auto keys = wrds::license::derive_keys(premaster, client_random, server_random.data());
    const char text[] = "TEST CHALLENGE";
    Bytes challenge(text, text + sizeof text);
    Bytes pc;
    put32(pc, 0);
    put_blob(pc, 0x0009, wrds::license::rc4(keys.encryption, challenge));
    auto pc_mac = wrds::license::mac(keys.mac_salt, challenge);
    pc.insert(pc.end(), pc_mac.begin(), pc_mac.end());
    msg = with_preamble(0x02, pc);

    // Platform Challenge Response: the challenge back, a hardware ID, and
    // a MAC over both.
    Bytes resp = client_answer(lic, msg, 0x15);
    CHECK(resp.size() >= 4 + 8 + challenge.size() + 4 + 20 + 16);
    if (resp.size() >= 4 + 8 + challenge.size() + 4 + 20 + 16) {
        CHECK(get16(resp.data()) == 0x0009);
        size_t len1 = get16(resp.data() + 2);
        Bytes data = wrds::license::rc4(keys.encryption, Bytes(resp.begin() + 4, resp.begin() + 4 + len1));
        CHECK(data.size() == 8 + challenge.size() && get16(data.data()) == 0x0100 &&
              get16(data.data() + 6) == challenge.size() &&
              std::memcmp(data.data() + 8, challenge.data(), challenge.size()) == 0);
        const uint8_t* b2 = resp.data() + 4 + len1;
        CHECK(get16(b2) == 0x0009 && get16(b2 + 2) == 20);
        Bytes hwid = wrds::license::rc4(keys.encryption, Bytes(b2 + 4, b2 + 24));
        CHECK(get32(hwid.data()) == 0x03010000);
        Bytes macced = data;
        macced.insert(macced.end(), hwid.begin(), hwid.end());
        auto m = wrds::license::mac(keys.mac_salt, macced);
        CHECK(std::memcmp(m.data(), b2 + 24, 16) == 0);
    }

    Bytes alert;
    put32(alert, 7);  // STATUS_VALID_CLIENT
    put32(alert, 2);  // ST_NO_TRANSITION
    put_blob(alert, 0x0004, Bytes());
    msg = with_preamble(0xFF, alert);
    // Nothing to answer, whichever way it comes.
    ULONG none = 64;
    BYTE spare[64];
    CHECK(lic->RequestClientLicense(msg.data(), static_cast<ULONG>(msg.size()), spare, &none) == S_OK && none == 0);
    CHECK(lic->SendClientLicense(msg.data(), static_cast<ULONG>(msg.size())) == S_OK);
    CHECK(lic->ProtocolComplete(1) == S_OK);
    BCryptDestroyKey(key);
}

// An X.509 chain's server key, read by hand. The certificate is encoded
// here rather than signed: the parser reads only the key.
void x509_chain()
{
    BCRYPT_KEY_HANDLE key = nullptr;
    CHECK(BCryptGenerateKeyPair(BCRYPT_RSA_ALG_HANDLE, &key, 2048, 0) == 0);
    CHECK(BCryptFinalizeKeyPair(key, 0) == 0);
    ULONG len = 0;
    BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, nullptr, 0, &len, 0);
    Bytes pub(len);
    BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, pub.data(), len, &len, 0);
    auto* hdr = reinterpret_cast<BCRYPT_RSAKEY_BLOB*>(pub.data());
    const uint8_t* mod_be = pub.data() + sizeof *hdr + hdr->cbPublicExp;

    DWORD info_len = 0;
    char rsa_oid[] = szOID_RSA_RSA;
    CryptExportPublicKeyInfoFromBCryptKeyHandle(key, X509_ASN_ENCODING, rsa_oid, 0, nullptr, nullptr, &info_len);
    Bytes info_buf(info_len);
    auto* info = reinterpret_cast<CERT_PUBLIC_KEY_INFO*>(info_buf.data());
    CHECK(CryptExportPublicKeyInfoFromBCryptKeyHandle(key, X509_ASN_ENCODING, rsa_oid, 0, nullptr, info,
                                                      &info_len));
    BCryptDestroyKey(key);

    BYTE name_buf[128];
    DWORD name_len = sizeof name_buf;
    CHECK(CertStrToNameW(X509_ASN_ENCODING, L"CN=wrds-test", CERT_X500_NAME_STR, nullptr, name_buf, &name_len,
                         nullptr));
    BYTE serial = 1;
    char sig_oid[] = szOID_RSA_SHA256RSA;
    CERT_INFO ci{};
    ci.dwVersion = CERT_V3;
    ci.SerialNumber = {1, &serial};
    ci.SignatureAlgorithm.pszObjId = sig_oid;
    ci.Issuer = {name_len, name_buf};
    ci.Subject = {name_len, name_buf};
    SYSTEMTIME now;
    GetSystemTime(&now);
    SystemTimeToFileTime(&now, &ci.NotBefore);
    ci.NotAfter = ci.NotBefore;
    ci.SubjectPublicKeyInfo = *info;
    BYTE* tbs = nullptr;
    DWORD tbs_len = 0;
    CHECK(CryptEncodeObjectEx(X509_ASN_ENCODING, X509_CERT_TO_BE_SIGNED, &ci, CRYPT_ENCODE_ALLOC_FLAG, nullptr,
                              &tbs, &tbs_len));
    BYTE signature[256] = {};
    CERT_SIGNED_CONTENT_INFO signed_info{};
    signed_info.ToBeSigned = {tbs_len, tbs};
    signed_info.SignatureAlgorithm.pszObjId = sig_oid;
    signed_info.Signature = {sizeof signature, signature, 0};
    BYTE* der = nullptr;
    DWORD der_len = 0;
    CHECK(CryptEncodeObjectEx(X509_ASN_ENCODING, X509_CERT, &signed_info, CRYPT_ENCODE_ALLOC_FLAG, nullptr, &der,
                              &der_len));

    // A chain of two: something first, the server's own last.
    Bytes chain;
    put32(chain, 0x80000002);  // CERT_CHAIN_VERSION_2, temporary
    put32(chain, 2);
    put32(chain, 3);
    chain.insert(chain.end(), {1, 2, 3});
    put32(chain, der_len);
    chain.insert(chain.end(), der, der + der_len);
    wrds::license::PublicKey parsed;
    std::wstring kind;
    CHECK(wrds::license::parse_server_certificate(chain, parsed, kind));
    CHECK(kind == L"X.509");
    CHECK(parsed.exponent == 65537);
    CHECK(parsed.modulus.size() == hdr->cbModulus);
    bool same = parsed.modulus.size() == hdr->cbModulus;
    for (size_t i = 0; same && i < parsed.modulus.size(); ++i) {
        same = parsed.modulus[i] == mod_be[hdr->cbModulus - 1 - i];
    }
    CHECK(same);
    LocalFree(tbs);
    LocalFree(der);
}

// TermService's side of one connection.
class FakeConnectionCallback final : public wrds::RefCounted, public IWRdsProtocolConnectionCallback {
public:
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE broken = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IWRdsProtocolConnectionCallback)) {
            *out = static_cast<IWRdsProtocolConnectionCallback*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    WRDS_IMPLEMENT_REFCOUNT

    HRESULT STDMETHODCALLTYPE OnReady() override
    {
        SetEvent(ready);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE BrokenConnection(ULONG, ULONG) override
    {
        SetEvent(broken);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE StopScreenUpdates() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE RedrawWindow(WRDS_SMALL_RECT*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetConnectionId(ULONG* id) override
    {
        *id = 1;
        return S_OK;
    }

private:
    ~FakeConnectionCallback() override
    {
        CloseHandle(ready);
        CloseHandle(broken);
    }
};

// TermService's listener callback: drives each connection it's given
// through a sign-in on a thread of its own, as RCM does.
class FakeListenerCallback final : public wrds::RefCounted, public IWRdsProtocolListenerCallback {
public:
    std::thread driver;
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::wstring seen_user, seen_domain, seen_password;
    USHORT seen_width = 0;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IWRdsProtocolListenerCallback)) {
            *out = static_cast<IWRdsProtocolListenerCallback*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    WRDS_IMPLEMENT_REFCOUNT

    // Refuse the next connection, as TermService does when it won't have it.
    bool refuse = false;
    // Reject settings with display fields, as E_INVALIDARG: the provider
    // should find the settings without them.
    bool reject_display = false;
    USHORT accepted_hres = 0;

    HRESULT STDMETHODCALLTYPE OnConnected(IWRdsProtocolConnection* conn, PWRDS_CONNECTION_SETTINGS settings,
                                          IWRdsProtocolConnectionCallback** out) override
    {
        if (refuse) {
            *out = nullptr;
            return E_ACCESSDENIED;
        }
        // As TermService: no connection without a valid security descriptor.
        const WRDS_LISTENER_SETTINGS_1& ls =
            settings->WRdsConnectionSetting.WRdsConnectionSettings1.WRdsListenerSettings.WRdsListenerSetting
                .WRdsListenerSettings1;
        if (!ls.pSecurityDescriptor || ls.SecurityDescriptorSize == 0 ||
            !IsValidSecurityDescriptor(ls.pSecurityDescriptor)) {
            *out = nullptr;
            return E_INVALIDARG;
        }
        if (reject_display && settings->WRdsConnectionSetting.WRdsConnectionSettings1.HRes != 0) {
            *out = nullptr;
            return E_INVALIDARG;
        }
        accepted_hres = settings->WRdsConnectionSetting.WRdsConnectionSettings1.HRes;
        CHECK(settings->WRdsConnectionSettingLevel == WRDS_CONNECTION_SETTING_LEVEL_1);
        // TermService closes connections that bring credentials here for
        // most users; they go to GetUserCredentials.
        CHECK(settings->WRdsConnectionSetting.WRdsConnectionSettings1.UserName[0] == 0);
        CHECK(settings->WRdsConnectionSetting.WRdsConnectionSettings1.Password[0] == 0);
        auto* cb = new FakeConnectionCallback();
        cb->AddRef();
        *out = cb;
        conn->AddRef();
        driver = std::thread([this, conn, cb] {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            drive(conn, cb);
            conn->Release();
            cb->Release();
            SetEvent(done);
            CoUninitialize();
        });
        return S_OK;
    }

    void drive(IWRdsProtocolConnection* conn, FakeConnectionCallback* cb)
    {
        IWRdsProtocolLogonErrorRedirector* redirector = nullptr;
        CHECK(SUCCEEDED(conn->GetLogonErrorRedirector(&redirector)));
        if (redirector) {
            redirector->Release();
        }
        // As TermService: nothing until the provider says it's ready.
        CHECK(WaitForSingleObject(cb->ready, 5000) == WAIT_OBJECT_0);
        CHECK(conn->AcceptConnection() == S_OK);

        WRDS_CLIENT_DATA data;
        CHECK(conn->GetClientData(&data) == S_OK);
        seen_width = data.HRes;
        UINT monitors = 0, primary = 9;
        CHECK(conn->GetClientMonitorData(&monitors, &primary) == S_OK && monitors == 1 && primary == 0);
        WRDS_USER_CREDENTIAL creds;
        CHECK(conn->GetUserCredentials(&creds) == S_OK);
        seen_user = creds.UserName;
        seen_domain = creds.Domain;
        seen_password = creds.Password;
        SecureZeroMemory(&creds, sizeof creds);

        IWRdsProtocolLicenseConnection* license = nullptr;
        CHECK(conn->GetLicenseConnection(&license) == S_OK);
        if (license) {
            license_exchange(license);
            license->Release();
        }
        WRDS_SESSION_ID session{};
        CHECK(conn->AuthenticateClientToSession(&session) == E_NOTIMPL);
        session.SessionId = 7;
        CHECK(conn->NotifySessionId(&session, 0) == S_OK);
        HANDLE_PTR kbd = 1, mouse = 1, beep = 1, video = 1;
        conn->GetInputHandles(&kbd, &mouse, &beep);
        CHECK(kbd == 0 && mouse == 0 && beep == 0);
        conn->GetVideoHandle(&video);
        CHECK(video == 0);
        CHECK(conn->ConnectNotify(7) == S_OK);
        // Offered when this host's HKLM\SOFTWARE\ghost\wrds names an IDD.
        IUnknown* idd = nullptr;
        HRESULT idd_hr = conn->QueryInterface(__uuidof(IWRdsWddmIddProps), reinterpret_cast<void**>(&idd));
        CHECK(idd_hr == (wrds::config::idd_hardware_id().empty() ? E_NOINTERFACE : S_OK));
        if (idd) {
            idd->Release();
        }
        // UmRdpService opens drive redirection's channel while Windows
        // signs the user in; other channels the provider doesn't carry.
        ULONG_PTR channel = 0;
        CHECK(conn->CreateVirtualChannel(const_cast<CHAR*>("RDCamera_Device_Enumerator"), FALSE, 0, &channel) ==
              E_NOTIMPL);
        if (wrds::config::drive_redirection()) {
            CHECK(conn->CreateVirtualChannel(const_cast<CHAR*>("RDPDR"), TRUE, 0, &channel) == S_OK && channel);
            // The RDPDR server's first PDUs, which shade reads one at a time.
            HANDLE server = reinterpret_cast<HANDLE>(channel);
            CHECK(overlapped_io(server, true, const_cast<char*>("rDnI announce"), 13) == 13);
            CHECK(overlapped_io(server, true, const_cast<char*>("rDPS caps"), 9) == 9);
            channel_server = server;
        }
        CHECK(conn->IsUserAllowedToLogon(7, 0, const_cast<WCHAR*>(L"DOM"), const_cast<WCHAR*>(L"alice")) == S_OK);
        WCHAR user[] = L"alice";
        WCHAR domain[] = L"DOM";
        CHECK(conn->LogonNotify(0, user, domain, &session, nullptr) == S_OK);

        // ghostd.exe disconnects; TermService finishes the connection.
        CHECK(WaitForSingleObject(cb->broken, 10000) == WAIT_OBJECT_0);
        CHECK(conn->PreDisconnect(0) == S_OK);
        CHECK(conn->DisconnectNotify() == S_OK);
        CHECK(conn->Close() == S_OK);
    }

    // TermService's end of the last RDPDR channel, which it closes itself.
    HANDLE channel_server = nullptr;

private:
    ~FakeListenerCallback() override
    {
        if (driver.joinable()) {
            driver.join();
        }
        CloseHandle(done);
    }
};

void put_u32(std::vector<uint8_t>& b, uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        b.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
}

void put_str(std::vector<uint8_t>& b, const char* s)
{
    put_u32(b, static_cast<uint32_t>(std::strlen(s)));
    b.insert(b.end(), s, s + std::strlen(s));
}

bool write_frame(HANDLE pipe, const std::vector<uint8_t>& body)
{
    std::vector<uint8_t> f;
    put_u32(f, static_cast<uint32_t>(body.size()));
    f.insert(f.end(), body.begin(), body.end());
    DWORD n = 0;
    return WriteFile(pipe, f.data(), static_cast<DWORD>(f.size()), &n, nullptr) && n == f.size();
}

bool read_exact(HANDLE pipe, uint8_t* p, DWORD len)
{
    while (len > 0) {
        DWORD n = 0;
        if (!ReadFile(pipe, p, len, &n, nullptr) || n == 0) {
            return false;
        }
        p += n;
        len -= n;
    }
    return true;
}

// The next event's type and body, skipping TRACEs; 0 at the end.
uint8_t next_event(HANDLE pipe, std::vector<uint8_t>& body)
{
    for (;;) {
        uint8_t len_bytes[4];
        if (!read_exact(pipe, len_bytes, 4)) {
            return 0;
        }
        uint32_t len = len_bytes[0] | len_bytes[1] << 8 | len_bytes[2] << 16 | uint32_t(len_bytes[3]) << 24;
        body.resize(len);
        if (len == 0 || !read_exact(pipe, body.data(), len)) {
            return 0;
        }
        if (body[0] != wrds::kTrace) {
            return body[0];
        }
    }
}

uint32_t u32_at(const std::vector<uint8_t>& b, size_t pos)
{
    return b[pos] | b[pos + 1] << 8 | b[pos + 2] << 16 | uint32_t(b[pos + 3]) << 24;
}

HANDLE open_pipe()
{
    for (int i = 0; i < 100; ++i) {
        HANDLE h = CreateFileW(wrds::kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }
        Sleep(20);
    }
    return INVALID_HANDLE_VALUE;
}

}  // namespace

int main()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    x509_chain();

    auto* manager = new wrds::ProtocolManager();
    CHECK(manager->Initialize(nullptr, nullptr) == S_OK);
    IWRdsProtocolListener* listener = nullptr;
    CHECK(manager->CreateListener(const_cast<WCHAR*>(L"GDP-Tcp"), &listener) == S_OK);
    WRDS_LISTENER_SETTINGS ls;
    CHECK(listener->GetSettings(WRDS_LISTENER_SETTING_LEVEL_1, &ls) == S_OK);
    auto* callback = new FakeListenerCallback();
    CHECK(listener->StartListen(callback) == S_OK);

    // A client that never sends a request is dropped, and the listener
    // keeps serving.
    HANDLE idle = open_pipe();
    CHECK(idle != INVALID_HANDLE_VALUE);

    HANDLE pipe = open_pipe();
    CHECK(pipe != INVALID_HANDLE_VALUE);
    std::vector<uint8_t> req{wrds::kConnect};
    put_str(req, "alice");
    put_str(req, "DOM");
    put_str(req, "s3cret");
    put_u32(req, 2560);
    put_u32(req, 1440);
    put_str(req, "client-pc");
    put_str(req, "192.0.2.7");
    CHECK(write_frame(pipe, req));

    std::vector<uint8_t> body;
    CHECK(next_event(pipe, body) == wrds::kSessionId);
    CHECK(body.size() == 5 && u32_at(body, 1) == 7);
    // No input devices in the test (wrds_test_config.h).
    CHECK(next_event(pipe, body) == wrds::kInputDevices);
    CHECK(body.size() == 9 && u32_at(body, 1) == 0 && u32_at(body, 5) == 0);
    if (wrds::config::drive_redirection()) {
        // shade's end of RDPDR, for ghostd.exe to duplicate (here, in this
        // process already): each PDU one message.
        CHECK(next_event(pipe, body) == wrds::kVirtualChannel);
        CHECK(body.size() == 1 + 4 + 5 + 4 && u32_at(body, 1) == 5 && std::memcmp(&body[5], "RDPDR", 5) == 0);
        HANDLE shade_end = ULongToHandle(u32_at(body, 10));
        char pdu[64];
        CHECK(overlapped_io(shade_end, false, pdu, sizeof pdu) == 13 && std::memcmp(pdu, "rDnI", 4) == 0);
        CHECK(overlapped_io(shade_end, false, pdu, sizeof pdu) == 9 && std::memcmp(pdu, "rDPS", 4) == 0);
        CHECK(overlapped_io(shade_end, true, const_cast<char*>("rDCC reply"), 10) == 10);
        CHECK(overlapped_io(callback->channel_server, false, pdu, sizeof pdu) == 10);
        CloseHandle(callback->channel_server);
    }
    CHECK(next_event(pipe, body) == wrds::kLoggedOn);
    CHECK(body.size() >= 5 && u32_at(body, 1) == 7);

    CHECK(write_frame(pipe, {wrds::kDisconnect}));
    CHECK(next_event(pipe, body) == wrds::kDisconnected);
    CHECK(next_event(pipe, body) == wrds::kClosed);
    CHECK(next_event(pipe, body) == 0);  // the provider hangs up after Close
    CloseHandle(pipe);

    CHECK(WaitForSingleObject(callback->done, 10000) == WAIT_OBJECT_0);
    CHECK(callback->seen_user == L"alice");
    CHECK(callback->seen_domain == L"DOM");
    CHECK(callback->seen_password == L"s3cret");
    CHECK(callback->seen_width == 2560);

    // A connection whose client just goes away is broken too; and this
    // time TermService rejects the display settings.
    callback->reject_display = true;
    pipe = open_pipe();
    CHECK(pipe != INVALID_HANDLE_VALUE);
    ResetEvent(callback->done);
    if (callback->driver.joinable()) {
        callback->driver.join();
    }
    CHECK(write_frame(pipe, req));
    CHECK(next_event(pipe, body) == wrds::kSessionId);
    CHECK(next_event(pipe, body) == wrds::kInputDevices);
    if (wrds::config::drive_redirection()) {
        CHECK(next_event(pipe, body) == wrds::kVirtualChannel);
    }
    CHECK(next_event(pipe, body) == wrds::kLoggedOn);
    CloseHandle(pipe);
    CHECK(WaitForSingleObject(callback->done, 10000) == WAIT_OBJECT_0);
    CHECK(callback->accepted_hres == 0);
    callback->reject_display = false;

    // A refused connection: ghostd.exe hears why before the pipe closes,
    // however late it reads.
    callback->refuse = true;
    pipe = open_pipe();
    CHECK(pipe != INVALID_HANDLE_VALUE);
    CHECK(write_frame(pipe, req));
    Sleep(500);
    CHECK(next_event(pipe, body) == wrds::kFailed);
    CHECK(body.size() >= 5 && u32_at(body, 1) == static_cast<uint32_t>(E_ACCESSDENIED));
    CHECK(next_event(pipe, body) == 0);
    CloseHandle(pipe);

    CHECK(listener->StopListen() == S_OK);
    CloseHandle(idle);
    listener->Release();
    callback->Release();
    CHECK(manager->Uninitialize() == S_OK);
    manager->Release();
    CoUninitialize();

    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("ok\n");
    return 0;
}
