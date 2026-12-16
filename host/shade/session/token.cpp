// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/token.hpp"

#include <windows.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <cstring>

namespace shade {

namespace {

constexpr size_t kNonceLen = 16;
constexpr size_t kExpiryLen = 8;
constexpr size_t kTagLen = 32;
constexpr size_t kTokenLen = kNonceLen + kExpiryLen + kTagLen; // 56

int b64url_value(char c) {
	if (c >= 'A' && c <= 'Z') {
		return c - 'A';
	}
	if (c >= 'a' && c <= 'z') {
		return c - 'a' + 26;
	}
	if (c >= '0' && c <= '9') {
		return c - '0' + 52;
	}
	if (c == '-') {
		return 62;
	}
	if (c == '_') {
		return 63;
	}
	return -1;
}

} // namespace

std::optional<std::vector<uint8_t>> base64url_decode(const std::string &s) {
	if (s.size() % 4 == 1) {
		return std::nullopt;
	}
	std::vector<uint8_t> out;
	out.reserve(s.size() * 3 / 4);
	uint32_t acc = 0;
	int bits = 0;
	for (char c : s) {
		int v = b64url_value(c);
		if (v < 0) {
			return std::nullopt;
		}
		acc = (acc << 6) | (uint32_t)v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out.push_back((uint8_t)(acc >> bits));
		}
	}
	// Leftover bits (at most 4) are the ones the encoding pads with; §4.8
	// says a decoder ignores them, which is why tokens are matched by nonce.
	return out;
}

bool TokenVerifier::verify(const std::string &token, int64_t now_unix) {
	// Forget nonces whose tokens have expired: they can't verify again anyway.
	for (auto it = spent_.begin(); it != spent_.end();) {
		it = it->second < now_unix ? spent_.erase(it) : std::next(it);
	}
	std::optional<std::vector<uint8_t>> raw = base64url_decode(token);
	if (!raw || raw->size() != kTokenLen) {
		return false;
	}
	const uint8_t *nonce = raw->data();
	const uint8_t *expiry_le = nonce + kNonceLen;
	const uint8_t *tag = expiry_le + kExpiryLen;
	int64_t expiry = 0;
	for (int i = 7; i >= 0; --i) {
		expiry = (expiry << 8) | expiry_le[i];
	}
	if (expiry < now_unix) {
		return false;
	}
	// tag = HMAC-SHA256(secret, uid || nonce || expiry), uid u32 LE.
	uint8_t msg[4 + kNonceLen + kExpiryLen];
	for (int i = 0; i < 4; ++i) {
		msg[i] = (uint8_t)(uid_ >> (8 * i));
	}
	memcpy(msg + 4, nonce, kNonceLen);
	memcpy(msg + 4 + kNonceLen, expiry_le, kExpiryLen);
	uint8_t expected[EVP_MAX_MD_SIZE];
	unsigned int expected_len = 0;
	if (!HMAC(EVP_sha256(), secret_.data(), (int)secret_.size(), msg, sizeof msg, expected, &expected_len) ||
		expected_len != kTagLen || CRYPTO_memcmp(expected, tag, kTagLen) != 0) {
		return false;
	}
	std::array<uint8_t, 16> key;
	memcpy(key.data(), nonce, kNonceLen);
	if (spent_.count(key)) {
		return false;
	}
	spent_[key] = expiry;
	return true;
}

std::optional<uint32_t> current_user_rid() {
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
		return std::nullopt;
	}
	DWORD len = 0;
	GetTokenInformation(token, TokenUser, nullptr, 0, &len);
	std::vector<uint8_t> buf(len);
	std::optional<uint32_t> rid;
	if (len && GetTokenInformation(token, TokenUser, buf.data(), len, &len)) {
		PSID sid = ((TOKEN_USER *)buf.data())->User.Sid;
		UCHAR count = *GetSidSubAuthorityCount(sid);
		if (count > 0) {
			rid = *GetSidSubAuthority(sid, count - 1u);
		}
	}
	CloseHandle(token);
	return rid;
}

} // namespace shade
