// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! Session tokens (gdp-spec.md §4.8), the minting side. shade-session
//! verifies them (session/token.cpp) with the same secret and the session
//! user's "uid", which on Windows is the relative identifier of their SID.

use base64::engine::general_purpose::URL_SAFE_NO_PAD;
use base64::Engine;
use hmac::{Hmac, Mac};
use rand::RngCore;
use sha2::Sha256;

/// How long a token stays valid: the client opens the session connection
/// right after the redirect.
pub const TOKEN_LIFETIME_SECS: i64 = 30;

/// `base64url_nopad(nonce || expiry || HMAC-SHA256(secret, uid || nonce || expiry))`.
pub fn mint(secret: &[u8; 32], uid: u32, expiry_unix: i64) -> String {
    let mut nonce = [0u8; 16];
    rand::rng().fill_bytes(&mut nonce);
    mint_with_nonce(secret, uid, &nonce, expiry_unix)
}

fn mint_with_nonce(secret: &[u8; 32], uid: u32, nonce: &[u8; 16], expiry_unix: i64) -> String {
    let expiry = expiry_unix.to_le_bytes();
    let mut mac = Hmac::<Sha256>::new_from_slice(secret).expect("HMAC takes any key length");
    mac.update(&uid.to_le_bytes());
    mac.update(nonce);
    mac.update(&expiry);
    let tag = mac.finalize().into_bytes();
    let mut raw = Vec::with_capacity(56);
    raw.extend_from_slice(nonce);
    raw.extend_from_slice(&expiry);
    raw.extend_from_slice(&tag);
    URL_SAFE_NO_PAD.encode(raw)
}

#[cfg(test)]
mod tests {
    use super::*;

    // gdp-spec.md §4.8's test vector.
    #[test]
    fn spec_test_vector() {
        let mut secret = [0u8; 32];
        for (i, b) in secret.iter_mut().enumerate() {
            *b = i as u8;
        }
        let mut nonce = [0u8; 16];
        for (i, b) in nonce.iter_mut().enumerate() {
            *b = i as u8;
        }
        assert_eq!(
            mint_with_nonce(&secret, 1000, &nonce, 1_700_000_000),
            "AAECAwQFBgcICQoLDA0ODwDxU2UAAAAAHY7kB4TExZ85hTOXTtXACSjrhGKISi6aE3-_pISD_XI"
        );
    }

    #[test]
    fn tokens_are_75_characters_and_differ() {
        let secret = [7u8; 32];
        let a = mint(&secret, 1, 1);
        let b = mint(&secret, 1, 1);
        assert_eq!(a.len(), 75);
        assert_ne!(a, b);
    }
}
