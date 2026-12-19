// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! The host certificate (gdp-spec.md §2.3): ghostd's long-lived lobby
//! identity, which clients pin on first use. Generated once into the state
//! directory and kept: a new one would make every client warn that the
//! host's certificate changed.

use std::fs;
use std::path::Path;

use anyhow::{Context, Result};
use rustls::pki_types::pem::PemObject;
use rustls::pki_types::{CertificateDer, PrivateKeyDer};
use sha2::{Digest, Sha256};

pub struct HostCert {
    pub cert: CertificateDer<'static>,
    pub key: PrivateKeyDer<'static>,
    /// SHA-256 of the DER certificate, lowercase hex.
    pub sha256: String,
}

/// The fingerprint of the certificate in `dir`, once something has written
/// it there; waits up to `timeout` (the installer, for the service's).
pub fn fingerprint_when_ready(dir: &Path, timeout: std::time::Duration) -> Option<String> {
    let deadline = std::time::Instant::now() + timeout;
    loop {
        if let Ok(cert) = CertificateDer::from_pem_file(dir.join("host-cert.pem")) {
            return Some(Sha256::digest(cert.as_ref()).iter().map(|b| format!("{b:02x}")).collect());
        }
        if std::time::Instant::now() > deadline {
            return None;
        }
        std::thread::sleep(std::time::Duration::from_millis(250));
    }
}

pub fn load_or_create(dir: &Path, host_name: &str) -> Result<HostCert> {
    let cert_path = dir.join("host-cert.pem");
    let key_path = dir.join("host-key.pem");
    if !cert_path.exists() || !key_path.exists() {
        fs::create_dir_all(dir).with_context(|| format!("creating {}", dir.display()))?;
        let key = rcgen::KeyPair::generate()?;
        let params = rcgen::CertificateParams::new(vec![host_name.to_lowercase()])?;
        let cert = params.self_signed(&key)?;
        fs::write(&key_path, key.serialize_pem())
            .with_context(|| format!("writing {}", key_path.display()))?;
        fs::write(&cert_path, cert.pem()).with_context(|| format!("writing {}", cert_path.display()))?;
        tracing::info!("generated a host certificate in {}", dir.display());
    }
    let cert = CertificateDer::from_pem_file(&cert_path)
        .with_context(|| format!("reading {}", cert_path.display()))?;
    let key = PrivateKeyDer::from_pem_file(&key_path)
        .with_context(|| format!("reading {}", key_path.display()))?;
    let sha256 = Sha256::digest(cert.as_ref()).iter().map(|b| format!("{b:02x}")).collect();
    Ok(HostCert { cert, key, sha256 })
}
