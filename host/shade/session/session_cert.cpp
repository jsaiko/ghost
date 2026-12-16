// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/session_cert.hpp"

#include "common/win_util.hpp"
#include "gdp/cert_fingerprint.hpp"

#include <windows.h>

#include <sddl.h>

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>

#include <memory>
#include <vector>

namespace shade {

namespace {

template <typename T, void (*F)(T *)> struct Deleter {
	void operator()(T *p) const { F(p); }
};
using PkeyPtr = std::unique_ptr<EVP_PKEY, Deleter<EVP_PKEY, EVP_PKEY_free>>;
using X509Ptr = std::unique_ptr<X509, Deleter<X509, X509_free>>;
using BioPtr = std::unique_ptr<BIO, Deleter<BIO, BIO_free_all>>;

std::string bio_contents(BIO *bio) {
	char *data = nullptr;
	long len = BIO_get_mem_data(bio, &data);
	return std::string(data, data + (len > 0 ? len : 0));
}

// Writes `contents` to `path`, replacing it. With `owner_only`, the file
// gets a protected DACL granting only its owner and SYSTEM: the key must
// not be readable by other users of a shared host.
bool write_file(const std::wstring &path, const std::string &contents, bool owner_only, std::string *error) {
	SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, FALSE};
	PSECURITY_DESCRIPTOR sd = nullptr;
	if (owner_only) {
		if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;OW)(A;;FA;;;SY)",
				SDDL_REVISION_1, &sd, nullptr)) {
			*error = "cannot build the key file's ACL: " + win_error_text(GetLastError());
			return false;
		}
		sa.lpSecurityDescriptor = sd;
	}
	HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, owner_only ? &sa : nullptr, CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	DWORD create_error = GetLastError();
	if (sd) {
		LocalFree(sd);
	}
	if (file == INVALID_HANDLE_VALUE) {
		*error = "cannot create " + to_utf8(path) + ": " + win_error_text(create_error);
		return false;
	}
	DWORD written = 0;
	BOOL ok = WriteFile(file, contents.data(), (DWORD)contents.size(), &written, nullptr);
	DWORD write_error = GetLastError();
	CloseHandle(file);
	if (!ok || written != contents.size()) {
		*error = "cannot write " + to_utf8(path) + ": " + win_error_text(write_error);
		return false;
	}
	return true;
}

std::string der_fingerprint(X509 *cert) {
	int len = i2d_X509(cert, nullptr);
	if (len <= 0) {
		return {};
	}
	std::vector<uint8_t> der((size_t)len);
	uint8_t *p = der.data();
	i2d_X509(cert, &p);
	return gdp::sha256_hex(der.data(), der.size());
}

} // namespace

void SessionCert::remove_files() {
	if (!owned) {
		return;
	}
	DeleteFileW(from_utf8(key_file).c_str());
	DeleteFileW(from_utf8(cert_file).c_str());
	if (!dir.empty()) {
		RemoveDirectoryW(dir.c_str());
	}
	owned = false;
}

bool generate_session_cert(const std::wstring &dir, SessionCert *out, std::string *error) {
	if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
		*error = "cannot create " + to_utf8(dir) + ": " + win_error_text(GetLastError());
		return false;
	}

	PkeyPtr key(EVP_EC_gen("P-256"));
	X509Ptr cert(X509_new());
	if (!key || !cert) {
		*error = "OpenSSL could not generate a key";
		return false;
	}
	X509_set_version(cert.get(), 2);
	uint8_t serial_bytes[16];
	RAND_bytes(serial_bytes, sizeof serial_bytes);
	serial_bytes[0] &= 0x7f; // a positive serial
	BIGNUM *serial = BN_bin2bn(serial_bytes, sizeof serial_bytes, nullptr);
	BN_to_ASN1_INTEGER(serial, X509_get_serialNumber(cert.get()));
	BN_free(serial);
	// An hour of slack before now, for a client whose clock runs behind.
	X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
	X509_gmtime_adj(X509_getm_notAfter(cert.get()), 30L * 24 * 3600);
	X509_set_pubkey(cert.get(), key.get());
	X509_NAME *name = X509_get_subject_name(cert.get());
	X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)"shade-session", -1, -1, 0);
	X509_set_issuer_name(cert.get(), name);
	if (X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0) {
		*error = "OpenSSL could not sign the certificate";
		return false;
	}

	BioPtr cert_pem(BIO_new(BIO_s_mem()));
	BioPtr key_pem(BIO_new(BIO_s_mem()));
	if (!PEM_write_bio_X509(cert_pem.get(), cert.get()) ||
		!PEM_write_bio_PrivateKey(key_pem.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr)) {
		*error = "OpenSSL could not encode the certificate";
		return false;
	}

	std::wstring cert_path = dir + L"\\session-cert.pem";
	std::wstring key_path = dir + L"\\session-key.pem";
	if (!write_file(key_path, bio_contents(key_pem.get()), true, error) ||
		!write_file(cert_path, bio_contents(cert_pem.get()), false, error)) {
		DeleteFileW(key_path.c_str());
		return false;
	}

	out->cert_file = to_utf8(cert_path);
	out->key_file = to_utf8(key_path);
	out->sha256 = der_fingerprint(cert.get());
	out->owned = true;
	out->dir = dir;
	return true;
}

bool load_session_cert(const std::string &cert_file, const std::string &key_file, SessionCert *out,
	std::string *error) {
	BioPtr bio(BIO_new_file(cert_file.c_str(), "r"));
	if (!bio) {
		*error = "cannot read " + cert_file;
		return false;
	}
	X509Ptr cert(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
	if (!cert) {
		*error = cert_file + " is not a PEM certificate";
		return false;
	}
	out->cert_file = cert_file;
	out->key_file = key_file;
	out->sha256 = der_fingerprint(cert.get());
	out->owned = false;
	return true;
}

} // namespace shade
