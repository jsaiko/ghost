// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! The host channel, ghostd's side (gdp-spec.md §13, host/proto/broker.proto):
//! `ghostd join` and `ghostd leave`, and the connection a joined ghostd keeps to
//! Veil for as long as it runs. ghostd dials out, so a host behind NAT needs
//! no inbound port for Veil's logins. Over it ghostd reports its sessions
//! (sessions.rs's HostEvents) and runs every login Veil relays on a stream
//! of its own (lobby.rs's serve_login_stream).
//!
//! The connection is mutually authenticated: ghostd presents its host
//! certificate, which Veil pinned when the host joined, and pins Veil's,
//! from the join token. What joining recorded lives in broker.conf in the
//! state directory, beside the host certificate.

use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::Duration;

use anyhow::{anyhow, bail, Context, Result};
use quinn::crypto::rustls::QuicClientConfig;
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::crypto::{verify_tls12_signature, verify_tls13_signature, CryptoProvider};
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::{CertificateError, DigitallySignedStruct, SignatureScheme};
use sha2::{Digest, Sha256};
use tokio::sync::broadcast::error::RecvError;
use tokio::time::timeout;

use crate::cert::HostCert;
use crate::framing::{read_frame, write_frame, MAX_FRAME};
use crate::lobby::{self, Lobby};
use crate::proto::broker::{
    host_envelope::Msg, HostEnvelope, HostErrorCode, HostHello, HostSessionType, Join, Leave, Snapshot,
};
use crate::proto::broker::{RunningSession, SessionEnded, SessionStarted, ViewerAttached, ViewerDetached};
use crate::sessions::{HostEvent, Sessions};

const ALPN: &[u8] = b"gdp-host/1";
const DEFAULT_PORT: u16 = 4442;
const VERSION: &str = env!("CARGO_PKG_VERSION");
/// §13.1: pings keep NAT mappings open; 30 s of silence is the channel lost.
const KEEP_ALIVE: Duration = Duration::from_secs(10);
const IDLE_TIMEOUT: Duration = Duration::from_secs(30);
const BACKOFF_MIN: Duration = Duration::from_secs(1);
const BACKOFF_MAX: Duration = Duration::from_secs(60);
/// §13.4: logins Veil may run on this host at once.
const MAX_LOGIN_STREAMS: u32 = 64;
const REPLY_TIMEOUT: Duration = Duration::from_secs(15);
const CONFIG_FILE: &str = "broker.conf";

/// What joining recorded: where Veil is, its certificate, and this host's
/// device id there.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct BrokerConfig {
    /// Veil's lobby, "host" or "host:port" (default port 4442).
    pub address: String,
    /// Veil's lobby certificate fingerprint, pinned.
    pub cert_sha256: String,
    pub device_id: String,
    /// Refuse direct logins: no lobby listener, so every login comes
    /// through Veil and its entitlements can't be bypassed.
    pub broker_only: bool,
}

impl BrokerConfig {
    pub fn path(state_dir: &Path) -> PathBuf {
        state_dir.join(CONFIG_FILE)
    }

    /// The state directory's broker.conf; None if this host isn't joined.
    pub fn load(state_dir: &Path) -> Result<Option<BrokerConfig>> {
        let path = Self::path(state_dir);
        let text = match std::fs::read_to_string(&path) {
            Ok(text) => text,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(None),
            Err(e) => return Err(e).with_context(|| format!("reading {}", path.display())),
        };
        Self::parse(&text).map(Some).with_context(|| format!("in {}", path.display()))
    }

    fn parse(text: &str) -> Result<BrokerConfig> {
        let mut cfg = BrokerConfig::default();
        for (n, line) in text.lines().enumerate() {
            let line = line.trim();
            if line.is_empty() || line.starts_with('#') {
                continue;
            }
            let (key, value) = line.split_once('=').with_context(|| format!("line {}: no '='", n + 1))?;
            let value = value.trim().trim_matches('"').to_string();
            match key.trim() {
                "address" => cfg.address = value,
                "cert_sha256" => cfg.cert_sha256 = value.to_ascii_lowercase(),
                "device_id" => cfg.device_id = value,
                "broker_only" => cfg.broker_only = value == "true",
                other => bail!("line {}: unknown setting {other:?}", n + 1),
            }
        }
        if cfg.address.is_empty() || !is_sha256_hex(&cfg.cert_sha256) || cfg.device_id.is_empty() {
            bail!("address, cert_sha256 and device_id go together (`ghostd join` writes all three)");
        }
        Ok(cfg)
    }

    fn to_text(&self) -> String {
        format!(
            "# Written by `ghostd join`; `ghostd leave` removes it. Restart the service after editing.\n\
             address = \"{}\"\n\
             cert_sha256 = \"{}\"\n\
             device_id = \"{}\"\n\
             # true: no lobby listener; logins come only through Veil.\n\
             broker_only = {}\n",
            self.address, self.cert_sha256, self.device_id, self.broker_only
        )
    }
}

fn sha256_hex(data: &[u8]) -> String {
    Sha256::digest(data).iter().map(|b| format!("{b:02x}")).collect()
}

fn is_sha256_hex(s: &str) -> bool {
    s.len() == 64 && s.bytes().all(|c| c.is_ascii_digit() || (b'a'..=b'f').contains(&c))
}

/// §13.2: a join token as Veil's admin UI prints it,
/// `<id>.<secret>:sha256:<fingerprint>`. The part before ":sha256:" goes to
/// Veil; the fingerprint is Veil's certificate, pinned before anything is
/// sent.
fn parse_token(token: &str) -> Result<(&str, String)> {
    let (secret, pin) = token.rsplit_once(":sha256:").context("the token has no \":sha256:<fingerprint>\" part")?;
    let pin = pin.to_ascii_lowercase();
    if !is_sha256_hex(&pin) || !secret.contains('.') {
        bail!("malformed token: copy the whole of it from Veil's admin UI");
    }
    Ok((secret, pin))
}

/// "host", "host:port", "[v6]:port" or a bare IPv6 address -> (host, port).
fn split_address(address: &str) -> Result<(String, u16)> {
    if let Some(rest) = address.strip_prefix('[') {
        let (host, tail) = rest.split_once(']').context("unclosed [ in the address")?;
        let port = match tail.strip_prefix(':') {
            Some(p) => p.parse().context("invalid port")?,
            None if tail.is_empty() => DEFAULT_PORT,
            None => bail!("invalid address {address:?}"),
        };
        return Ok((host.to_string(), port));
    }
    match address.rsplit_once(':') {
        Some((host, port)) if !host.contains(':') => Ok((host.to_string(), port.parse().context("invalid port")?)),
        _ => Ok((address.to_string(), DEFAULT_PORT)),
    }
}

fn provider() -> Arc<CryptoProvider> {
    // ring, as the lobby uses.
    #[allow(deprecated)]
    Arc::new(rustls::crypto::ring::default_provider())
}

/// Accepts exactly the certificate whose SHA-256 is the pin. The handshake
/// signature is still checked, so the peer must hold its key.
#[derive(Debug)]
struct PinnedServer {
    pin: String,
    provider: Arc<CryptoProvider>,
}

impl ServerCertVerifier for PinnedServer {
    fn verify_server_cert(
        &self,
        end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        if sha256_hex(end_entity) == self.pin {
            Ok(ServerCertVerified::assertion())
        } else {
            Err(rustls::Error::InvalidCertificate(CertificateError::ApplicationVerificationFailure))
        }
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        verify_tls12_signature(message, cert, dss, &self.provider.signature_verification_algorithms)
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        verify_tls13_signature(message, cert, dss, &self.provider.signature_verification_algorithms)
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.provider.signature_verification_algorithms.supported_schemes()
    }
}

/// A client endpoint presenting the host certificate and pinning Veil's.
fn endpoint(cert: &HostCert, pin: &str) -> Result<quinn::Endpoint> {
    let provider = provider();
    let mut crypto = rustls::ClientConfig::builder_with_provider(provider.clone())
        .with_protocol_versions(&[&rustls::version::TLS13])?
        .dangerous()
        .with_custom_certificate_verifier(Arc::new(PinnedServer { pin: pin.to_ascii_lowercase(), provider }))
        .with_client_auth_cert(vec![cert.cert.clone()], cert.key.clone_key())
        .context("building the host channel's TLS config")?;
    crypto.alpn_protocols = vec![ALPN.to_vec()];
    let mut client = quinn::ClientConfig::new(Arc::new(QuicClientConfig::try_from(crypto)?));
    let mut transport = quinn::TransportConfig::default();
    transport.keep_alive_interval(Some(KEEP_ALIVE));
    transport.max_idle_timeout(Some(IDLE_TIMEOUT.try_into()?));
    transport.max_concurrent_bidi_streams(MAX_LOGIN_STREAMS.into());
    transport.max_concurrent_uni_streams(0u32.into());
    client.transport_config(Arc::new(transport));
    let socket = crate::bind_dual_stack(0).context("binding the host channel's UDP socket")?;
    let mut endpoint =
        quinn::Endpoint::new(quinn::EndpointConfig::default(), None, socket, Arc::new(quinn::TokioRuntime))?;
    endpoint.set_default_client_config(client);
    Ok(endpoint)
}

async fn connect(endpoint: &quinn::Endpoint, address: &str) -> Result<quinn::Connection> {
    let (host, port) = split_address(address)?;
    let addr = tokio::net::lookup_host((host.as_str(), port))
        .await
        .with_context(|| format!("resolving {host}"))?
        .next()
        .with_context(|| format!("{host} has no address"))?;
    // The endpoint is dual-stack IPv6: an IPv4 peer goes as a mapped address.
    let addr = match addr {
        std::net::SocketAddr::V4(v4) => std::net::SocketAddr::new(v4.ip().to_ipv6_mapped().into(), v4.port()),
        v6 => v6,
    };
    let connecting = endpoint.connect(addr, &host).with_context(|| format!("connecting to {address}"))?;
    timeout(REPLY_TIMEOUT, connecting)
        .await
        .with_context(|| format!("{address} did not answer"))?
        .map_err(|e| match e {
            quinn::ConnectionError::TransportError(t) if t.to_string().contains("certificate") => {
                anyhow!("{address} did not present the certificate in the token: {t}")
            }
            e => anyhow!("connecting to {address}: {e}"),
        })
}

#[derive(Debug)]
struct HostRefused {
    code: HostErrorCode,
    message: String,
}

impl std::fmt::Display for HostRefused {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "Veil refused this host ({}): {}", self.code.as_str_name(), self.message)
    }
}

impl std::error::Error for HostRefused {}

/// One reply on the control stream; a HostError is an Err.
async fn reply(recv: &mut quinn::RecvStream) -> Result<Msg> {
    let env: HostEnvelope = timeout(REPLY_TIMEOUT, read_frame(recv, MAX_FRAME))
        .await
        .context("Veil did not reply")?
        .map_err(|e| anyhow!("reading Veil's reply: {e:?}"))?;
    match env.msg {
        Some(Msg::Error(e)) => {
            let code = HostErrorCode::try_from(e.code).unwrap_or(HostErrorCode::HostErrorUnspecified);
            Err(anyhow!(HostRefused { code, message: e.message }))
        }
        Some(msg) => Ok(msg),
        None => bail!("an empty reply from Veil"),
    }
}

async fn send(send: &mut quinn::SendStream, msg: Msg) -> Result<()> {
    write_frame(send, &HostEnvelope { msg: Some(msg) }).await.context("writing to Veil")
}

/// This machine's DNS name, for Veil's device name and, by default, where
/// clients reach its sessions.
fn fqdn() -> String {
    use windows_sys::Win32::System::SystemInformation::{ComputerNameDnsFullyQualified, GetComputerNameExW};
    let mut buf = [0u16; 256];
    let mut len = buf.len() as u32;
    if unsafe { GetComputerNameExW(ComputerNameDnsFullyQualified, buf.as_mut_ptr(), &mut len) } != 0 && len > 0 {
        return String::from_utf16_lossy(&buf[..len as usize]);
    }
    crate::host_name()
}

/// `ghostd join <veil> --token <token>`: introduces this host to Veil and
/// writes broker.conf in `state_dir`. The service picks it up when it next
/// starts.
pub async fn join(
    state_dir: &Path,
    cert: &HostCert,
    address: &str,
    token: &str,
    client_address: Option<String>,
    broker_only: bool,
    force: bool,
) -> Result<()> {
    if let Some(current) = BrokerConfig::load(state_dir)? {
        if !force {
            bail!(
                "this host is already joined to {} (device {}); run `ghostd leave` first, or pass --force",
                current.address,
                current.device_id
            );
        }
    }
    let (secret, pin) = parse_token(token)?;
    let hostname = fqdn();
    let client_address = client_address.unwrap_or_else(|| hostname.clone());

    let endpoint = endpoint(cert, &pin)?;
    let conn = connect(&endpoint, address).await?;
    let (mut tx, mut rx) = conn.open_bi().await?;
    let join = Join {
        token: secret.to_string(),
        hostname: hostname.clone(),
        client_address: client_address.clone(),
        version: VERSION.to_string(),
    };
    send(&mut tx, Msg::Join(join)).await?;
    let device_id = match reply(&mut rx).await? {
        Msg::JoinAccepted(a) => a.device_id,
        other => bail!("an unexpected reply from Veil: {other:?}"),
    };
    conn.close(0u32.into(), b"");
    endpoint.wait_idle().await;

    let canonical = match split_address(address)? {
        (host, DEFAULT_PORT) => host,
        (host, port) if host.contains(':') => format!("[{host}]:{port}"),
        (host, port) => format!("{host}:{port}"),
    };
    let cfg = BrokerConfig { address: canonical.clone(), cert_sha256: pin, device_id: device_id.clone(), broker_only };
    let path = BrokerConfig::path(state_dir);
    let tmp = path.with_extension("conf.tmp");
    std::fs::write(&tmp, cfg.to_text()).with_context(|| format!("writing {}", tmp.display()))?;
    std::fs::rename(&tmp, &path).with_context(|| format!("writing {}", path.display()))?;
    println!("Joined Veil at {canonical} as device {device_id} ({hostname}; clients reach it at {client_address}).");
    println!("Wrote {}.", path.display());
    println!("Restart the service to connect: Restart-Service ghostd");
    if !broker_only {
        println!("To accept logins only through Veil, join with --broker-only, or set broker_only = true there.");
    }
    Ok(())
}

/// `ghostd leave`: tells Veil to forget this host, if it can be reached,
/// and removes broker.conf either way.
pub async fn leave(state_dir: &Path, cert: &HostCert) -> Result<()> {
    let Some(cfg) = BrokerConfig::load(state_dir)? else {
        bail!("this host isn't joined to a Veil ({} doesn't exist)", BrokerConfig::path(state_dir).display());
    };
    match tell_veil_leave(&cfg, cert).await {
        Ok(()) => println!("Veil at {} forgot device {}.", cfg.address, cfg.device_id),
        Err(e) => println!("Couldn't reach Veil to say so ({e:#}); remove device {} in its admin UI.", cfg.device_id),
    }
    let path = BrokerConfig::path(state_dir);
    std::fs::remove_file(&path).with_context(|| format!("removing {}", path.display()))?;
    println!("Removed {}.", path.display());
    println!("Restart the service to drop the connection: Restart-Service ghostd");
    Ok(())
}

async fn tell_veil_leave(cfg: &BrokerConfig, cert: &HostCert) -> Result<()> {
    let endpoint = endpoint(cert, &cfg.cert_sha256)?;
    let conn = connect(&endpoint, &cfg.address).await?;
    let (mut tx, mut rx) = conn.open_bi().await?;
    send(&mut tx, Msg::Hello(HostHello { device_id: cfg.device_id.clone(), version: VERSION.to_string() })).await?;
    match reply(&mut rx).await? {
        Msg::Welcome(_) => {}
        other => bail!("an unexpected reply from Veil: {other:?}"),
    }
    send(&mut tx, Msg::Leave(Leave {})).await?;
    match reply(&mut rx).await? {
        Msg::Left(_) => {}
        other => bail!("an unexpected reply from Veil: {other:?}"),
    }
    conn.close(0u32.into(), b"");
    endpoint.wait_idle().await;
    Ok(())
}

/// The joined host's channel to Veil, for as long as ghostd runs: connect,
/// HostHello, Snapshot, then events out and login streams in, reconnecting
/// with exponential backoff and jitter whenever it drops (§13.1).
pub async fn run(cfg: BrokerConfig, cert: Arc<HostCert>, lobby: Arc<Lobby>) {
    let endpoint = match endpoint(&cert, &cfg.cert_sha256) {
        Ok(e) => e,
        Err(e) => {
            tracing::error!("broker: can't set up the channel to Veil ({e:#}); staying unconnected");
            return;
        }
    };
    let mut backoff = BACKOFF_MIN;
    loop {
        match serve(&endpoint, &cfg, &lobby).await {
            // It was up: start the backoff over.
            Ok(()) => {
                tracing::info!("broker: the channel to Veil at {} closed", cfg.address);
                backoff = BACKOFF_MIN;
            }
            Err(e) => match e.downcast_ref::<HostRefused>() {
                Some(r)
                    if matches!(r.code, HostErrorCode::HostErrorUnknownDevice | HostErrorCode::HostErrorCertMismatch) =>
                {
                    tracing::error!("broker: {e}; `ghostd leave` and join again");
                    backoff = BACKOFF_MAX;
                }
                _ => tracing::warn!("broker: the channel to Veil at {} failed: {e:#}", cfg.address),
            },
        }
        // Up to half again on top, so a Veil restart doesn't bring every
        // host back in the same instant.
        let jitter = backoff.mul_f64(rand::random_range(0.0..0.5));
        tokio::time::sleep(backoff + jitter).await;
        backoff = (backoff * 2).min(BACKOFF_MAX);
    }
}

/// Everything Veil rebuilds the host from: the running sessions and the
/// desktops on offer.
fn snapshot(sessions: &Sessions) -> Snapshot {
    Snapshot {
        sessions: sessions
            .snapshot()
            .into_iter()
            .map(|s| RunningSession {
                uid: s.uid,
                username: s.username,
                session_type: s.session_type,
                started_at_unix: s.started_at_unix,
                viewer_attached: s.viewer_attached,
            })
            .collect(),
        available_types: vec![HostSessionType { id: lobby::DESKTOP_TYPE.into(), name: lobby::DESKTOP_NAME.into() }],
        default_type: lobby::DESKTOP_TYPE.into(),
    }
}

fn event_msg(event: HostEvent) -> Msg {
    match event {
        HostEvent::SessionStarted { uid, username, session_type, started_at_unix } => {
            Msg::SessionStarted(SessionStarted { uid, username, session_type, started_at_unix })
        }
        HostEvent::SessionEnded { uid, username, reason } => Msg::SessionEnded(SessionEnded { uid, username, reason }),
        HostEvent::ViewerAttached { uid, username } => Msg::ViewerAttached(ViewerAttached { uid, username }),
        HostEvent::ViewerDetached { uid, username } => Msg::ViewerDetached(ViewerDetached { uid, username }),
    }
}

async fn serve(endpoint: &quinn::Endpoint, cfg: &BrokerConfig, lobby: &Arc<Lobby>) -> Result<()> {
    let conn = connect(endpoint, &cfg.address).await?;
    let (mut tx, mut rx) = conn.open_bi().await?;
    send(&mut tx, Msg::Hello(HostHello { device_id: cfg.device_id.clone(), version: VERSION.to_string() })).await?;
    match reply(&mut rx).await? {
        Msg::Welcome(_) => {}
        other => bail!("an unexpected reply from Veil: {other:?}"),
    }
    tracing::info!("broker: connected to Veil at {} as device {}", cfg.address, cfg.device_id);

    // Subscribed before the snapshot is taken, so nothing falls between the
    // two; a session in both is harmless.
    let mut events = lobby.sessions.subscribe();
    send(&mut tx, Msg::Snapshot(snapshot(&lobby.sessions))).await?;

    let forward = async {
        loop {
            let msg = match events.recv().await {
                Ok(event) => event_msg(event),
                // Fell behind: start Veil over from a fresh snapshot.
                Err(RecvError::Lagged(_)) => Msg::Snapshot(snapshot(&lobby.sessions)),
                Err(RecvError::Closed) => return Ok::<(), anyhow::Error>(()),
            };
            send(&mut tx, msg).await?;
        }
    };
    let logins = async {
        loop {
            match conn.accept_bi().await {
                Ok((stream_tx, stream_rx)) => {
                    tokio::spawn(lobby.clone().serve_login_stream(stream_tx, stream_rx));
                }
                Err(quinn::ConnectionError::ApplicationClosed(c)) if c.error_code == 0u32.into() => return Ok(()),
                Err(e) => return Err::<(), anyhow::Error>(e.into()),
            }
        }
    };
    // Anything Veil says on the control stream after the welcome is a
    // HostError (the device was removed or disabled) before it closes.
    let control = async {
        match read_frame::<HostEnvelope, _>(&mut rx, MAX_FRAME).await {
            Ok(HostEnvelope { msg: Some(Msg::Error(e)) }) => {
                let code = HostErrorCode::try_from(e.code).unwrap_or(HostErrorCode::HostErrorUnspecified);
                Err(anyhow!(HostRefused { code, message: e.message }))
            }
            _ => Ok(()),
        }
    };
    tokio::select! {
        r = forward => r,
        r = logins => r,
        r = control => r,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn tokens_split_into_secret_and_pin() {
        let pin = "ab".repeat(32);
        let token = format!("0a1b2c.s3cr3t:sha256:{}", pin.to_uppercase());
        let (secret, p) = parse_token(&token).unwrap();
        assert_eq!(secret, "0a1b2c.s3cr3t");
        assert_eq!(p, pin);
        assert!(parse_token("0a1b2c.s3cr3t").is_err());
        assert!(parse_token("nodot:sha256:abcd").is_err());
        assert!(parse_token(&format!("nodot:sha256:{pin}")).is_err());
    }

    #[test]
    fn addresses_default_to_the_lobby_port() {
        assert_eq!(split_address("veil.example").unwrap(), ("veil.example".to_string(), 4442));
        assert_eq!(split_address("veil.example:5000").unwrap(), ("veil.example".to_string(), 5000));
        assert_eq!(split_address("192.0.2.1").unwrap(), ("192.0.2.1".to_string(), 4442));
        assert_eq!(split_address("[2001:db8::1]:5000").unwrap(), ("2001:db8::1".to_string(), 5000));
        assert_eq!(split_address("[2001:db8::1]").unwrap(), ("2001:db8::1".to_string(), 4442));
        assert_eq!(split_address("2001:db8::1").unwrap(), ("2001:db8::1".to_string(), 4442));
        assert!(split_address("veil:notaport").is_err());
    }

    /// Veil's side of the handshake, for the stand-in below: any client
    /// certificate, checked against the pin afterwards as Veil does.
    #[derive(Debug)]
    struct AnyClientCert(Arc<CryptoProvider>);

    impl rustls::server::danger::ClientCertVerifier for AnyClientCert {
        fn root_hint_subjects(&self) -> &[rustls::DistinguishedName] {
            &[]
        }
        fn verify_client_cert(
            &self,
            _end_entity: &CertificateDer<'_>,
            _intermediates: &[CertificateDer<'_>],
            _now: UnixTime,
        ) -> Result<rustls::server::danger::ClientCertVerified, rustls::Error> {
            Ok(rustls::server::danger::ClientCertVerified::assertion())
        }
        fn verify_tls12_signature(
            &self,
            message: &[u8],
            cert: &CertificateDer<'_>,
            dss: &DigitallySignedStruct,
        ) -> Result<HandshakeSignatureValid, rustls::Error> {
            verify_tls12_signature(message, cert, dss, &self.0.signature_verification_algorithms)
        }
        fn verify_tls13_signature(
            &self,
            message: &[u8],
            cert: &CertificateDer<'_>,
            dss: &DigitallySignedStruct,
        ) -> Result<HandshakeSignatureValid, rustls::Error> {
            verify_tls13_signature(message, cert, dss, &self.0.signature_verification_algorithms)
        }
        fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
            self.0.signature_verification_algorithms.supported_schemes()
        }
    }

    /// A stand-in for Veil's lobby port on gdp-host/1: its certificate's
    /// fingerprint and the endpoint.
    fn fake_veil(dir: &Path) -> (String, quinn::Endpoint) {
        let veil_cert = crate::cert::load_or_create(&dir.join("veil"), "veil.test").unwrap();
        let provider = provider();
        let mut tls = rustls::ServerConfig::builder_with_provider(provider.clone())
            .with_protocol_versions(&[&rustls::version::TLS13])
            .unwrap()
            .with_client_cert_verifier(Arc::new(AnyClientCert(provider)))
            .with_single_cert(vec![veil_cert.cert.clone()], veil_cert.key.clone_key())
            .unwrap();
        tls.alpn_protocols = vec![ALPN.to_vec()];
        let server = quinn::ServerConfig::with_crypto(Arc::new(
            quinn::crypto::rustls::QuicServerConfig::try_from(tls).unwrap(),
        ));
        let socket = crate::bind_dual_stack(0).unwrap();
        let endpoint =
            quinn::Endpoint::new(quinn::EndpointConfig::default(), Some(server), socket, Arc::new(quinn::TokioRuntime))
                .unwrap();
        (veil_cert.sha256, endpoint)
    }

    async fn accept(veil: &quinn::Endpoint, host_pin: &str) -> (quinn::Connection, quinn::SendStream, quinn::RecvStream) {
        let conn = veil.accept().await.unwrap().await.unwrap();
        let identity = conn.peer_identity().unwrap().downcast::<Vec<CertificateDer<'static>>>().unwrap();
        assert_eq!(sha256_hex(&identity[0]), host_pin, "the host presents its host certificate");
        let (tx, rx) = conn.accept_bi().await.unwrap();
        (conn, tx, rx)
    }

    async fn next(rx: &mut quinn::RecvStream) -> Msg {
        read_frame::<HostEnvelope, _>(rx, MAX_FRAME).await.unwrap().msg.unwrap()
    }

    async fn lobby_next(rx: &mut quinn::RecvStream) -> crate::proto::lobby::lobby_envelope::Msg {
        read_frame::<crate::proto::lobby::LobbyEnvelope, _>(rx, MAX_FRAME).await.unwrap().msg.unwrap()
    }

    /// Join, connect (hello, welcome, snapshot), a login Veil relays, and
    /// leave, against the stand-in. The login is refused: its account
    /// doesn't exist here.
    #[tokio::test]
    async fn joins_connects_relays_a_login_and_leaves() {
        use crate::proto::broker::{HostWelcome, JoinAccepted, Left, LoginStreamOpen};
        use crate::proto::lobby::{lobby_envelope, AuthMethod, AuthResponse, LobbyEnvelope, LobbyErrorCode, LobbyHello};

        let dir = std::env::temp_dir().join(format!("ghostd-broker-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let cert = Arc::new(crate::cert::load_or_create(&dir, "host.test").unwrap());
        let (veil_pin, veil) = fake_veil(&dir);
        let address = format!("127.0.0.1:{}", veil.local_addr().unwrap().port());
        let token = format!("abc.s3cret:sha256:{veil_pin}");

        // §13.2: Join, on a connection of its own.
        let (joined, ()) = tokio::join!(
            join(&dir, &cert, &address, &token, Some("host.test".into()), false, false),
            async {
                let (conn, mut tx, mut rx) = accept(&veil, &cert.sha256).await;
                match next(&mut rx).await {
                    Msg::Join(j) => {
                        assert_eq!(j.token, "abc.s3cret");
                        assert_eq!(j.client_address, "host.test");
                    }
                    other => panic!("expected Join, got {other:?}"),
                }
                send(&mut tx, Msg::JoinAccepted(JoinAccepted { device_id: "dev-7".into() })).await.unwrap();
                conn.closed().await; // the host closes once it has the answer
            }
        );
        joined.unwrap();
        let cfg = BrokerConfig::load(&dir).unwrap().expect("join writes broker.conf");
        assert_eq!((cfg.device_id.as_str(), cfg.cert_sha256.as_str()), ("dev-7", veil_pin.as_str()));

        // §13.3: the channel, then a login stream (§13.4).
        let lobby = Arc::new(Lobby {
            sessions: Sessions::new(crate::sessions::Config {
                session_exe: PathBuf::from("none.exe"),
                port_base: 47100,
                port_count: 1,
                session_args: vec![],
                mode: crate::sessions::LaunchMode::Child,
            }),
            only_account: None,
        });
        let channel = tokio::spawn(run(cfg.clone(), cert.clone(), lobby));
        let (conn, mut tx, mut rx) = accept(&veil, &cert.sha256).await;
        match next(&mut rx).await {
            Msg::Hello(h) => assert_eq!(h.device_id, "dev-7"),
            other => panic!("expected HostHello, got {other:?}"),
        }
        send(&mut tx, Msg::Welcome(HostWelcome {})).await.unwrap();
        match next(&mut rx).await {
            Msg::Snapshot(s) => {
                assert!(s.sessions.is_empty());
                assert_eq!(s.default_type, lobby::DESKTOP_TYPE);
            }
            other => panic!("expected Snapshot, got {other:?}"),
        }
        let (mut ltx, mut lrx) = conn.open_bi().await.unwrap();
        write_frame(&mut ltx, &LoginStreamOpen { forwarded_for: "192.0.2.9".into(), client_id: "test".into() })
            .await
            .unwrap();
        let hello = LobbyHello {
            protocol_version: 1,
            client_id: "test".into(),
            auth_method: AuthMethod::Password as i32,
            username: "ghostd-broker-test-nobody".into(),
        };
        write_frame(&mut ltx, &LobbyEnvelope { msg: Some(lobby_envelope::Msg::Hello(hello)) }).await.unwrap();
        assert!(matches!(lobby_next(&mut lrx).await, lobby_envelope::Msg::AuthChallenge(_)));
        let answer = AuthResponse { response: "wrong".into() };
        write_frame(&mut ltx, &LobbyEnvelope { msg: Some(lobby_envelope::Msg::AuthResponse(answer)) }).await.unwrap();
        match lobby_next(&mut lrx).await {
            lobby_envelope::Msg::Error(e) => assert_eq!(e.code, LobbyErrorCode::LobbyErrorAuthFailed as i32),
            other => panic!("expected LobbyError, got {other:?}"),
        }
        channel.abort();
        conn.close(0u32.into(), b"");

        // Leave: HostHello, Welcome, Leave, Left.
        let (left, ()) = tokio::join!(leave(&dir, &cert), async {
            let (conn, mut tx, mut rx) = accept(&veil, &cert.sha256).await;
            assert!(matches!(next(&mut rx).await, Msg::Hello(_)));
            send(&mut tx, Msg::Welcome(HostWelcome {})).await.unwrap();
            assert!(matches!(next(&mut rx).await, Msg::Leave(_)));
            send(&mut tx, Msg::Left(Left {})).await.unwrap();
            conn.closed().await;
        });
        left.unwrap();
        assert!(BrokerConfig::load(&dir).unwrap().is_none(), "leave removes broker.conf");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn config_round_trips() {
        let cfg = BrokerConfig {
            address: "veil.example:5000".into(),
            cert_sha256: "cd".repeat(32),
            device_id: "dev-1".into(),
            broker_only: true,
        };
        assert_eq!(BrokerConfig::parse(&cfg.to_text()).unwrap(), cfg);
        assert!(BrokerConfig::parse("address = \"x\"\n").is_err());
        assert!(BrokerConfig::parse(&format!("{}colour = blue\n", cfg.to_text())).is_err());
    }
}
