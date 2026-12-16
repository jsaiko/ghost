// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The session certificate (gdp-spec.md §2.3): a throwaway self-signed
// certificate generated at startup, so a session agent never holds the
// host's key. Its fingerprint is what the client pins, from the lobby's
// Redirect.cert_sha256 or, without a lobby, from the operator.
#pragma once

#include <string>

namespace shade {

struct SessionCert {
	std::string cert_file; // PEM paths, as gdp::Transport::listen() takes them
	std::string key_file;
	std::string sha256;    // 64 lowercase hex digits
	bool owned = false;    // generated here: removed by remove_files()
	std::wstring dir;      // where generate_session_cert() put them

	void remove_files();
};

// Generates an ECDSA P-256 key and a self-signed certificate valid for 30
// days, written as PEM into `dir` (created if missing). The key file is
// created with an owner-only ACL.
bool generate_session_cert(const std::wstring &dir, SessionCert *out, std::string *error);

// Takes an existing PEM certificate and key and computes the fingerprint.
bool load_session_cert(const std::string &cert_file, const std::string &key_file, SessionCert *out,
	std::string *error);

} // namespace shade
