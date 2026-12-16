// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// TokenVerifier against gdp-spec.md §4.8's test vector, and the rules
// around it: single use, expiry, the uid binding, tampering.

#include "session/token.hpp"

#include <cstdio>
#include <cstdlib>

namespace {

int failures = 0;

void check(bool ok, const char *what) {
	if (!ok) {
		fprintf(stderr, "FAIL: %s\n", what);
		failures++;
	}
}

// From gdp-spec.md §4.8.
const char *kToken = "AAECAwQFBgcICQoLDA0ODwDxU2UAAAAAHY7kB4TExZ85hTOXTtXACSjrhGKISi6aE3-_pISD_XI";
constexpr int64_t kExpiry = 1700000000;

std::vector<uint8_t> secret() {
	std::vector<uint8_t> s(32);
	for (int i = 0; i < 32; ++i) {
		s[(size_t)i] = (uint8_t)i;
	}
	return s;
}

} // namespace

int main() {
	{
		shade::TokenVerifier v(secret(), 1000);
		check(v.verify(kToken, kExpiry - 10), "the spec's test vector verifies");
		check(!v.verify(kToken, kExpiry - 10), "a token is single-use");
	}
	{
		shade::TokenVerifier v(secret(), 1000);
		check(v.verify(kToken, kExpiry), "valid at its expiry second");
	}
	{
		shade::TokenVerifier v(secret(), 1000);
		check(!v.verify(kToken, kExpiry + 1), "refused once expired");
	}
	{
		shade::TokenVerifier v(secret(), 1001);
		check(!v.verify(kToken, kExpiry - 10), "bound to the uid");
	}
	{
		std::vector<uint8_t> other = secret();
		other[0] ^= 1;
		shade::TokenVerifier v(other, 1000);
		check(!v.verify(kToken, kExpiry - 10), "bound to the secret");
	}
	{
		shade::TokenVerifier v(secret(), 1000);
		std::string tampered = kToken;
		tampered[30] = tampered[30] == 'A' ? 'B' : 'A';
		check(!v.verify(tampered, kExpiry - 10), "a changed byte fails");
		check(!v.verify(std::string(kToken) + "AA", kExpiry - 10), "a longer token fails");
		check(!v.verify("", kExpiry - 10), "an empty token fails");
		check(!v.verify("!!!!", kExpiry - 10), "non-base64url fails");
	}
	{
		// The last character carries two bits the decoder ignores (§4.8):
		// another spelling of the same token is the same nonce, so spent.
		shade::TokenVerifier v(secret(), 1000);
		check(v.verify(kToken, kExpiry - 10), "first use");
		std::string same_bits = kToken;
		same_bits.back() = 'J'; // 'I' is 0b001000, 'J' 0b001001: only the ignored low bits differ
		check(!v.verify(same_bits, kExpiry - 10), "another spelling of a spent token is spent");
	}
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	printf("token_test: all passed\n");
	return 0;
}
