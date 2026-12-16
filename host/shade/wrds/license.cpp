// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "license.hpp"

#include <bcrypt.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "config.hpp"
#include "wrds_log.hpp"

namespace wrds {

namespace license {

namespace {

// [MS-RDPBCGR] 2.2.1.12.1.1: message types and the preamble's version.
constexpr uint8_t kLicenseRequest = 0x01;
constexpr uint8_t kPlatformChallenge = 0x02;
constexpr uint8_t kNewLicense = 0x03;
constexpr uint8_t kUpgradeLicense = 0x04;
constexpr uint8_t kNewLicenseRequest = 0x13;
constexpr uint8_t kPlatformChallengeResponse = 0x15;
constexpr uint8_t kErrorAlert = 0xFF;
constexpr uint8_t kPreambleVersion3 = 0x03;

// Binary blob types.
constexpr uint16_t kRandomBlob = 0x0002;
constexpr uint16_t kErrorBlob = 0x0004;
constexpr uint16_t kEncryptedDataBlob = 0x0009;
constexpr uint16_t kUserNameBlob = 0x000F;
constexpr uint16_t kMachineNameBlob = 0x0010;

constexpr uint32_t kKeyExchangeRsa = 0x00000001;
// CLIENT_OS_ID_WINNT_POST_52 | CLIENT_IMAGE_ID_MICROSOFT
constexpr uint32_t kPlatformId = 0x03010000;
constexpr uint32_t kStatusValidClient = 0x00000007;

class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    explicit Reader(const Bytes& b) : Reader(b.data(), b.size()) {}
    bool ok() const { return ok_; }
    size_t left() const { return n_ - pos_; }
    const uint8_t* bytes(size_t len)
    {
        if (!ok_ || left() < len) {
            ok_ = false;
            return nullptr;
        }
        const uint8_t* r = p_ + pos_;
        pos_ += len;
        return r;
    }
    uint16_t u16()
    {
        const uint8_t* b = bytes(2);
        return b ? uint16_t(b[0] | b[1] << 8) : 0;
    }
    uint32_t u32()
    {
        const uint8_t* b = bytes(4);
        return b ? uint32_t(b[0]) | uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24 : 0;
    }
    Bytes blob(uint16_t* type = nullptr)
    {
        uint16_t t = u16();
        uint16_t len = u16();
        if (type) {
            *type = t;
        }
        const uint8_t* b = bytes(len);
        return b ? Bytes(b, b + len) : Bytes();
    }

private:
    const uint8_t* p_;
    size_t n_;
    size_t pos_ = 0;
    bool ok_ = true;
};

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

void put(Bytes& b, const uint8_t* p, size_t n)
{
    b.insert(b.end(), p, p + n);
}

void put_blob(Bytes& b, uint16_t type, const Bytes& data)
{
    put16(b, type);
    put16(b, static_cast<uint16_t>(data.size()));
    put(b, data.data(), data.size());
}

Bytes digest(BCRYPT_ALG_HANDLE alg, size_t out_len, const Bytes& input)
{
    Bytes out(out_len);
    BCryptHash(alg, nullptr, 0, const_cast<PUCHAR>(input.data()), static_cast<ULONG>(input.size()), out.data(),
               static_cast<ULONG>(out_len));
    return out;
}

Bytes md5(const Bytes& in)
{
    return digest(BCRYPT_MD5_ALG_HANDLE, 16, in);
}

Bytes sha1(const Bytes& in)
{
    return digest(BCRYPT_SHA1_ALG_HANDLE, 20, in);
}

// SaltedHash(S, I, R1, R2) = MD5(S + SHA1(I + S + R1 + R2)).
Bytes salted_hash(const Bytes& s, const char* in, const uint8_t r1[32], const uint8_t r2[32])
{
    Bytes inner(in, in + std::strlen(in));
    put(inner, s.data(), s.size());
    put(inner, r1, 32);
    put(inner, r2, 32);
    Bytes outer = s;
    Bytes h = sha1(inner);
    put(outer, h.data(), h.size());
    return md5(outer);
}

// The 48 bytes of SaltedHash(S, "A"), (S, "BB"), (S, "CCC").
Bytes triple(const Bytes& s, const uint8_t r1[32], const uint8_t r2[32])
{
    Bytes out;
    for (const char* in : {"A", "BB", "CCC"}) {
        Bytes h = salted_hash(s, in, r1, r2);
        put(out, h.data(), h.size());
    }
    return out;
}

// A DER element's tag and contents.
bool der(Reader& r, uint8_t& tag, Reader& contents)
{
    const uint8_t* t = r.bytes(1);
    const uint8_t* l = r.bytes(1);
    if (!t || !l) {
        return false;
    }
    tag = *t;
    size_t len = *l;
    if (len & 0x80) {
        size_t n = len & 0x7F;
        if (n == 0 || n > 4) {
            return false;
        }
        const uint8_t* lb = r.bytes(n);
        if (!lb) {
            return false;
        }
        len = 0;
        for (size_t i = 0; i < n; ++i) {
            len = len << 8 | lb[i];
        }
    }
    const uint8_t* c = r.bytes(len);
    if (!c) {
        return false;
    }
    contents = Reader(c, len);
    return true;
}

// The RSA key of an X.509 certificate, walked by hand: licensing's
// certificates aren't always what a strict parser accepts.
bool x509_public_key(const Bytes& cert, PublicKey& key)
{
    Reader top(cert);
    uint8_t tag = 0;
    Reader certificate(nullptr, 0), tbs(nullptr, 0), field(nullptr, 0);
    if (!der(top, tag, certificate) || tag != 0x30 || !der(certificate, tag, tbs) || tag != 0x30) {
        return false;
    }
    // [0] version (optional) and serial, then signature, issuer, validity
    // and subject, then the subject's public key.
    if (!der(tbs, tag, field)) {
        return false;
    }
    if (tag == 0xA0 && !der(tbs, tag, field)) {
        return false;
    }
    for (int i = 0; i < 4; ++i) {
        if (!der(tbs, tag, field)) {
            return false;
        }
    }
    Reader spki(nullptr, 0), alg(nullptr, 0), bits(nullptr, 0), rsa(nullptr, 0), n(nullptr, 0), e(nullptr, 0);
    if (!der(tbs, tag, spki) || tag != 0x30 || !der(spki, tag, alg) || !der(spki, tag, bits) || tag != 0x03) {
        return false;
    }
    if (!bits.bytes(1) || !der(bits, tag, rsa) || tag != 0x30 || !der(rsa, tag, n) || tag != 0x02 ||
        !der(rsa, tag, e) || tag != 0x02) {
        return false;
    }
    size_t n_len = n.left();
    const uint8_t* np = n.bytes(n_len);
    while (n_len > 0 && *np == 0) {
        ++np;
        --n_len;
    }
    size_t e_len = e.left();
    const uint8_t* ep = e.bytes(e_len);
    if (n_len == 0 || e_len == 0 || e_len > 4) {
        return false;
    }
    key.modulus.assign(np, np + n_len);
    std::reverse(key.modulus.begin(), key.modulus.end());
    key.exponent = 0;
    for (size_t i = 0; i < e_len; ++i) {
        key.exponent = key.exponent << 8 | ep[i];
    }
    return true;
}

}  // namespace

Keys derive_keys(const uint8_t premaster[48], const uint8_t client_random[32], const uint8_t server_random[32])
{
    Bytes pre(premaster, premaster + 48);
    Bytes master = triple(pre, client_random, server_random);
    Bytes session_key_blob = triple(master, server_random, client_random);
    Keys k;
    std::memcpy(k.mac_salt.data(), session_key_blob.data(), 16);
    Bytes final_in(session_key_blob.begin() + 16, session_key_blob.begin() + 32);
    put(final_in, client_random, 32);
    put(final_in, server_random, 32);
    Bytes enc = md5(final_in);
    std::memcpy(k.encryption.data(), enc.data(), 16);
    SecureZeroMemory(master.data(), master.size());
    SecureZeroMemory(session_key_blob.data(), session_key_blob.size());
    SecureZeroMemory(pre.data(), pre.size());
    return k;
}

std::array<uint8_t, 16> mac(const std::array<uint8_t, 16>& mac_salt, const Bytes& data)
{
    Bytes inner(mac_salt.begin(), mac_salt.end());
    inner.insert(inner.end(), 40, 0x36);
    put32(inner, static_cast<uint32_t>(data.size()));
    put(inner, data.data(), data.size());
    Bytes outer(mac_salt.begin(), mac_salt.end());
    outer.insert(outer.end(), 48, 0x5C);
    Bytes h = sha1(inner);
    put(outer, h.data(), h.size());
    Bytes m = md5(outer);
    std::array<uint8_t, 16> out{};
    std::memcpy(out.data(), m.data(), 16);
    return out;
}

Bytes rc4(const std::array<uint8_t, 16>& key, const Bytes& data)
{
    Bytes out(data.size());
    BCRYPT_KEY_HANDLE k = nullptr;
    if (BCryptGenerateSymmetricKey(BCRYPT_RC4_ALG_HANDLE, &k, nullptr, 0, const_cast<PUCHAR>(key.data()), 16, 0) !=
        0) {
        return {};
    }
    ULONG n = 0;
    BCryptEncrypt(k, const_cast<PUCHAR>(data.data()), static_cast<ULONG>(data.size()), nullptr, nullptr, 0,
                  out.data(), static_cast<ULONG>(out.size()), &n, 0);
    BCryptDestroyKey(k);
    return out;
}

bool parse_server_certificate(const Bytes& cert, PublicKey& key, std::wstring& kind)
{
    Reader r(cert);
    uint32_t version = r.u32() & 0x7FFFFFFF;
    if (version == 1) {
        // Proprietary: an RSA1 blob, modulus little-endian with 8 bytes of
        // padding ([MS-RDPBCGR] 2.2.1.4.3.1.1).
        kind = L"proprietary";
        r.u32();  // dwSigAlgId
        r.u32();  // dwKeyAlgId
        uint16_t type = 0;
        Bytes blob = r.blob(&type);
        Reader k(blob);
        uint32_t magic = k.u32();
        uint32_t keylen = k.u32();
        k.u32();  // bitlen
        k.u32();  // datalen
        key.exponent = k.u32();
        if (!r.ok() || magic != 0x31415352 || keylen <= 8) {
            return false;
        }
        const uint8_t* m = k.bytes(keylen - 8);
        if (!m) {
            return false;
        }
        key.modulus.assign(m, m + keylen - 8);
        return true;
    }
    if (version == 2) {
        // An X.509 chain; the server's own certificate is the last.
        kind = L"X.509";
        uint32_t count = r.u32();
        Bytes last;
        for (uint32_t i = 0; i < count && r.ok(); ++i) {
            uint32_t len = r.u32();
            const uint8_t* c = r.bytes(len);
            if (c) {
                last.assign(c, c + len);
            }
        }
        return r.ok() && !last.empty() && x509_public_key(last, key);
    }
    kind = L"unknown";
    return false;
}

bool rsa_encrypt(const PublicKey& key, const Bytes& value_le, Bytes& out_le)
{
    const size_t n = key.modulus.size();
    if (n == 0 || value_le.size() > n) {
        return false;
    }
    Bytes exp_be;
    for (int i = 3; i >= 0; --i) {
        uint8_t b = uint8_t(key.exponent >> (8 * i));
        if (b || !exp_be.empty()) {
            exp_be.push_back(b);
        }
    }
    BCRYPT_RSAKEY_BLOB header{};
    header.Magic = BCRYPT_RSAPUBLIC_MAGIC;
    header.BitLength = static_cast<ULONG>(n * 8);
    header.cbPublicExp = static_cast<ULONG>(exp_be.size());
    header.cbModulus = static_cast<ULONG>(n);
    Bytes blob(reinterpret_cast<uint8_t*>(&header), reinterpret_cast<uint8_t*>(&header) + sizeof header);
    put(blob, exp_be.data(), exp_be.size());
    blob.insert(blob.end(), key.modulus.rbegin(), key.modulus.rend());

    BCRYPT_KEY_HANDLE k = nullptr;
    if (BCryptImportKeyPair(BCRYPT_RSA_ALG_HANDLE, nullptr, BCRYPT_RSAPUBLIC_BLOB, &k, blob.data(),
                            static_cast<ULONG>(blob.size()), 0) != 0) {
        return false;
    }
    Bytes in_be(n, 0);
    std::reverse_copy(value_le.begin(), value_le.end(), in_be.end() - value_le.size());
    Bytes out_be(n);
    ULONG got = 0;
    NTSTATUS st = BCryptEncrypt(k, in_be.data(), static_cast<ULONG>(n), nullptr, nullptr, 0, out_be.data(),
                                static_cast<ULONG>(n), &got, BCRYPT_PAD_NONE);
    BCryptDestroyKey(k);
    SecureZeroMemory(in_be.data(), in_be.size());
    if (st != 0 || got != n) {
        return false;
    }
    out_le.assign(out_be.rbegin(), out_be.rend());
    return true;
}

}  // namespace license

using license::Bytes;

namespace {

std::string ansi(const std::wstring& s)
{
    if (s.empty()) {
        return {};
    }
    int n = WideCharToMultiByte(CP_ACP, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_ACP, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring hex_prefix(const uint8_t* p, size_t n)
{
    std::wstring s;
    wchar_t b[4];
    for (size_t i = 0; i < n && i < 24; ++i) {
        _snwprintf_s(b, _TRUNCATE, L"%02x", p[i]);
        s += b;
    }
    if (n > 24) {
        s += L"...";
    }
    return s;
}

const wchar_t* type_name(uint8_t t)
{
    switch (t) {
    case 0x01: return L"License Request";
    case 0x02: return L"Platform Challenge";
    case 0x03: return L"New License";
    case 0x04: return L"Upgrade License";
    case 0xFF: return L"Error Alert";
    default: return L"unknown";
    }
}

}  // namespace

LicenseConnection::LicenseConnection(std::function<void(const std::wstring&)> trace, std::wstring user,
                                     std::wstring client)
    : trace_(std::move(trace)), user_(ansi(user)), client_(ansi(client))
{
    // Stable for a user and client: a Per Device server reissues the same
    // license rather than spending another.
    Bytes seed(user_.begin(), user_.end());
    seed.push_back('|');
    seed.insert(seed.end(), client_.begin(), client_.end());
    Bytes h = license::digest(BCRYPT_SHA1_ALG_HANDLE, 20, seed);
    Bytes id;
    license::put32(id, license::kPlatformId);
    id.insert(id.end(), h.begin(), h.begin() + 16);
    std::memcpy(hwid_.data(), id.data(), 20);
    BCryptGenRandom(nullptr, client_random_.data(), 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    BCryptGenRandom(nullptr, premaster_.data(), 48, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

LicenseConnection::~LicenseConnection()
{
    SecureZeroMemory(premaster_.data(), premaster_.size());
    SecureZeroMemory(&keys_, sizeof keys_);
}

HRESULT LicenseConnection::QueryInterface(REFIID riid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IWRdsProtocolLicenseConnection)) {
        *out = static_cast<IWRdsProtocolLicenseConnection*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

void LicenseConnection::trace(const wchar_t* fmt, ...)
{
    wchar_t msg[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _TRUNCATE, fmt, ap);
    va_end(ap);
    trace_(std::wstring(L"licensing: ") + msg);
}

HRESULT LicenseConnection::RequestLicensingCapabilities(PWRDS_LICENSE_CAPABILITIES caps, ULONG* size)
{
    if (!caps || !size) {
        return E_POINTER;
    }
    if (*size < sizeof *caps) {
        trace(L"RequestLicensingCapabilities: buffer of %lu bytes, need %zu", *size, sizeof *caps);
        *size = sizeof *caps;
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    std::memset(caps, 0, sizeof *caps);
    caps->KeyExchangeAlg = WRDS_KEY_EXCHANGE_ALG_RSA;
    caps->ProtocolVer = WRDS_LICENSE_CURRENT_PROTOCOL_VERSION;
    // GDP has no RDP security exchange that would have given the client
    // the server's certificate: it comes with the License Request.
    caps->fAuthenticateServer = TRUE;
    caps->CertType = static_cast<WRDS_CERT_TYPE>(config::license_cert_type());
    std::wstring name(client_.begin(), client_.end());
    size_t bytes = std::min((name.size() + 1) * sizeof(wchar_t), sizeof caps->rgbClientName);
    std::memcpy(caps->rgbClientName, name.c_str(), bytes);
    caps->cbClientName = static_cast<DWORD>(bytes);
    *size = sizeof *caps;
    trace(L"RequestLicensingCapabilities: RSA, version 0x%08lx, certificate type %d", caps->ProtocolVer,
          static_cast<int>(caps->CertType));
    return S_OK;
}

HRESULT LicenseConnection::SendClientLicense(PBYTE data, ULONG size)
{
    if (!data || size == 0) {
        trace(L"SendClientLicense: empty");
        return E_INVALIDARG;
    }
    return on_server_message(data, size) ? S_OK : E_FAIL;
}

bool LicenseConnection::on_server_message(const uint8_t* data, size_t size)
{
    uint8_t type = 0;
    Bytes body;
    // With the preamble: type, flags (version 3), and the whole size.
    if (size >= 4 && (data[1] & 0x0F) == license::kPreambleVersion3 && uint16_t(data[2] | data[3] << 8) == size) {
        preamble_ = true;
        type = data[0];
        body.assign(data + 4, data + size);
    } else {
        // Without: told apart by what comes next in the exchange.
        preamble_ = false;
        body.assign(data, data + size);
        if (answer_.empty() && keys_.encryption == license::Keys{}.encryption) {
            type = license::kLicenseRequest;
        } else if (size >= 12 && uint16_t(data[8] | data[9] << 8) == license::kErrorBlob) {
            type = license::kErrorAlert;
        } else {
            type = license::kPlatformChallenge;
        }
    }
    trace(L"server sent %s (0x%02x, %zu bytes%s): %s", type_name(type), type, size,
          preamble_ ? L"" : L", no preamble", hex_prefix(data, size).c_str());

    bool ok = true;
    switch (type) {
    case license::kLicenseRequest:
        ok = on_license_request(body);
        break;
    case license::kPlatformChallenge:
        ok = on_platform_challenge(body);
        break;
    case license::kErrorAlert:
        on_error_alert(body);
        break;
    case license::kNewLicense:
    case license::kUpgradeLicense:
        trace(L"the server issued a license (not kept: its hardware ID gets it again)");
        break;
    default:
        ok = false;
        break;
    }
    return ok;
}

bool LicenseConnection::on_license_request(const Bytes& body)
{
    license::Reader r(body);
    const uint8_t* server_random = r.bytes(32);
    r.u32();  // ProductInfo.dwVersion
    r.bytes(r.u32());  // company name
    r.bytes(r.u32());  // product id
    r.blob();  // key exchange list
    Bytes cert = r.blob();
    if (!r.ok() || !server_random) {
        trace(L"License Request: malformed");
        return false;
    }
    license::PublicKey key;
    std::wstring kind;
    if (cert.empty() || !license::parse_server_certificate(cert, key, kind)) {
        trace(L"License Request: no usable server certificate (%zu bytes, %s)", cert.size(), kind.c_str());
        return false;
    }
    trace(L"License Request: %s certificate, %zu-bit key", kind.c_str(), key.modulus.size() * 8);

    keys_ = license::derive_keys(premaster_.data(), client_random_.data(), server_random);
    Bytes encrypted;
    if (!license::rsa_encrypt(key, Bytes(premaster_.begin(), premaster_.end()), encrypted)) {
        trace(L"License Request: RSA encryption failed");
        return false;
    }
    encrypted.insert(encrypted.end(), 8, 0);

    Bytes out;
    license::put32(out, license::kKeyExchangeRsa);
    license::put32(out, license::kPlatformId);
    license::put(out, client_random_.data(), 32);
    license::put_blob(out, license::kRandomBlob, encrypted);
    Bytes user(user_.begin(), user_.end());
    user.push_back(0);
    license::put_blob(out, license::kUserNameBlob, user);
    Bytes machine(client_.begin(), client_.end());
    machine.push_back(0);
    license::put_blob(out, license::kMachineNameBlob, machine);
    answer(license::kNewLicenseRequest, out);
    return true;
}

bool LicenseConnection::on_platform_challenge(const Bytes& body)
{
    license::Reader r(body);
    r.u32();  // ConnectFlags
    Bytes encrypted = r.blob();
    const uint8_t* mac_data = r.bytes(16);
    if (!r.ok() || !mac_data) {
        trace(L"Platform Challenge: malformed");
        return false;
    }
    Bytes challenge = license::rc4(keys_.encryption, encrypted);
    // The server's MAC over the challenge proves both sides derived the
    // same keys.
    auto expected = license::mac(keys_.mac_salt, challenge);
    bool keys_agree = std::memcmp(expected.data(), mac_data, 16) == 0;
    trace(L"Platform Challenge: %zu bytes; MAC %s", challenge.size(),
          keys_agree ? L"verifies (the keys agree)" : L"does NOT verify (key derivation differs)");

    Bytes response;
    license::put16(response, 0x0100);  // wVersion
    license::put16(response, 0xFF00);  // wClientType: OTHER_PLATFORM_CHALLENGE_TYPE
    license::put16(response, 0x0003);  // wLicenseDetailLevel: LICENSE_DETAIL_DETAIL
    license::put16(response, static_cast<uint16_t>(challenge.size()));
    license::put(response, challenge.data(), challenge.size());
    Bytes hwid(hwid_.begin(), hwid_.end());
    Bytes macced = response;
    license::put(macced, hwid.data(), hwid.size());

    Bytes out;
    license::put_blob(out, license::kEncryptedDataBlob, license::rc4(keys_.encryption, response));
    license::put_blob(out, license::kEncryptedDataBlob, license::rc4(keys_.encryption, hwid));
    auto m = license::mac(keys_.mac_salt, macced);
    license::put(out, m.data(), m.size());
    answer(license::kPlatformChallengeResponse, out);
    return true;
}

void LicenseConnection::on_error_alert(const Bytes& body)
{
    license::Reader r(body);
    uint32_t code = r.u32();
    uint32_t transition = r.u32();
    trace(L"Error Alert: code 0x%08lx, transition 0x%08lx%s", code, transition,
          code == license::kStatusValidClient ? L" (STATUS_VALID_CLIENT: licensed)" : L"");
}

void LicenseConnection::answer(uint8_t type, const Bytes& body)
{
    answer_.clear();
    if (preamble_) {
        answer_.push_back(type);
        answer_.push_back(license::kPreambleVersion3);
        license::put16(answer_, static_cast<uint16_t>(body.size() + 4));
    }
    license::put(answer_, body.data(), body.size());
    trace(L"answer ready: 0x%02x, %zu bytes", type, answer_.size());
}

HRESULT LicenseConnection::RequestClientLicense(PBYTE reserve1, ULONG reserve2, PBYTE out, ULONG* size)
{
    if (!size) {
        return E_POINTER;
    }
    // TermService passes the server's message here, in what wtsprotocol.idl
    // calls reserved parameters, and takes the answer back from the same
    // call; SendClientLicense isn't used for it. The same message twice (a
    // caller sizing its buffer) gets the same answer: the client random and
    // premaster secret are fixed for the connection.
    if (reserve1 && reserve2 > 0) {
        answer_.clear();
        if (!on_server_message(reserve1, reserve2)) {
            *size = 0;
            return E_FAIL;
        }
        if (answer_.empty()) {
            *size = 0;  // nothing to say back (an Error Alert, a license)
            return S_OK;
        }
    }
    if (answer_.empty()) {
        trace(L"RequestClientLicense: nothing to answer");
        *size = 0;
        return E_UNEXPECTED;
    }
    if (!out || *size < answer_.size()) {
        trace(L"RequestClientLicense: buffer of %lu bytes, need %zu", *size, answer_.size());
        *size = static_cast<ULONG>(answer_.size());
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    std::memcpy(out, answer_.data(), answer_.size());
    *size = static_cast<ULONG>(answer_.size());
    trace(L"RequestClientLicense: sent %lu bytes", *size);
    answer_.clear();
    return S_OK;
}

HRESULT LicenseConnection::ProtocolComplete(ULONG complete)
{
    // What the value means isn't documented: TermService passes 241 after
    // STATUS_VALID_CLIENT, and goes on.
    trace(L"ProtocolComplete(%lu)", complete);
    return S_OK;
}

}  // namespace wrds
