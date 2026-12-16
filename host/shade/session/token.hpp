// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Session tokens (gdp-spec.md §4.8), the verifying side. shade.exe mints
// them with the session's secret; shade-session accepts one if it decodes
// to 56 bytes, hasn't expired, its HMAC checks out against the secret and
// this session's user id, and its nonce hasn't been used. On Windows the
// "uid" is the relative identifier (the last sub-authority) of the
// session user's SID.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace shade {

class TokenVerifier {
public:
	TokenVerifier(const std::vector<uint8_t> &secret, uint32_t uid) : secret_(secret), uid_(uid) {}

	// `now_unix` is the current time, Unix seconds.
	bool verify(const std::string &token, int64_t now_unix);

private:
	std::vector<uint8_t> secret_;
	uint32_t uid_;
	// Accepted nonces, kept until their token expires.
	std::map<std::array<uint8_t, 16>, int64_t> spent_;
};

// RFC 4648 §5 base64url without padding. Nullopt on a character outside
// the alphabet or an impossible length.
std::optional<std::vector<uint8_t>> base64url_decode(const std::string &s);

// The relative identifier of this process's user: the "uid" tokens are
// bound to. Nullopt if the token can't be read.
std::optional<uint32_t> current_user_rid();

} // namespace shade
