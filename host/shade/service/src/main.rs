// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! shade.exe: the service of shade, ghost's Windows host. Serves the GDP
//! lobby (gdp-spec.md §4): signs users in against Windows' accounts,
//! starts or finds their session's shade-session, and redirects their
//! client to it with a single-use token.
//!
//! `shade serve` runs it in the foreground. Installing it as a Windows
//! service, and starting sessions through TermService for any user, are
//! the next steps (host/shade/README.md).

mod auth;
mod cert;
mod framing;
mod lobby;
mod sessions;
mod token;

pub mod proto {
    pub mod lobby {
        include!(concat!(env!("OUT_DIR"), "/gdp.lobby.rs"));
    }
    pub mod control {
        include!(concat!(env!("OUT_DIR"), "/shade.control.rs"));
    }
}

use std::net::{Ipv6Addr, SocketAddr};
use std::path::PathBuf;
use std::sync::Arc;
use std::time::Duration;

use anyhow::{bail, Context, Result};
use clap::{Parser, Subcommand};
use quinn::crypto::rustls::QuicServerConfig;

#[derive(Parser)]
#[command(name = "shade", about = "ghost's Windows host: the GDP lobby and session starter")]
struct Cli {
    #[command(subcommand)]
    command: Command,
}

#[derive(Subcommand)]
enum Command {
    /// Serve the lobby in the foreground.
    Serve {
        /// UDP port of the lobby.
        #[arg(long, default_value_t = 4442)]
        port: u16,
        /// First UDP port for sessions, and how many there are.
        #[arg(long, default_value_t = 47100)]
        session_port_base: u16,
        #[arg(long, default_value_t = 64)]
        session_ports: u16,
        /// shade-session.exe; default: next to this executable.
        #[arg(long)]
        session_exe: Option<PathBuf>,
        /// Where the host certificate lives; default: %LOCALAPPDATA%\ghost\shade.
        #[arg(long)]
        state_dir: Option<PathBuf>,
        /// Extra arguments for each shade-session, e.g. "-v" or "-b 30".
        #[arg(long, allow_hyphen_values = true, num_args = 1..)]
        session_args: Vec<String>,
    },
    /// Print the host certificate's fingerprint, for clients to pin.
    Fingerprint {
        #[arg(long)]
        state_dir: Option<PathBuf>,
    },
    /// Start a session for the account this runs as, as the lobby does
    /// after a sign-in, print a token for it, and keep it up for a while.
    /// For testing the session start and tokens without a password: it
    /// can do nothing running shade-session by hand couldn't.
    SessionTest {
        /// How long to keep the session up.
        #[arg(long, default_value_t = 30)]
        seconds: u64,
        #[arg(long, default_value_t = 47100)]
        session_port_base: u16,
        #[arg(long, default_value_t = 64)]
        session_ports: u16,
        #[arg(long)]
        session_exe: Option<PathBuf>,
        #[arg(long, allow_hyphen_values = true, num_args = 1..)]
        session_args: Vec<String>,
    },
}

async fn session_test(
    seconds: u64,
    session_port_base: u16,
    session_ports: u16,
    session_exe: Option<PathBuf>,
    session_args: Vec<String>,
) -> Result<()> {
    let session_exe = match session_exe {
        Some(p) => p,
        None => std::env::current_exe()?.with_file_name("shade-session.exe"),
    };
    let account = auth::current_account().context("reading this process's account")?;
    let sessions = sessions::Sessions::new(sessions::Config {
        session_exe,
        port_base: session_port_base,
        port_count: session_ports,
        session_args,
    });
    let session = sessions
        .ensure(&account, "desktop")
        .await
        .map_err(|e| anyhow::anyhow!("session start failed ({}): {}", e.code, e.message))?;
    let expiry = sessions::now_unix() + token::TOKEN_LIFETIME_SECS;
    let token = token::mint(&session.secret, account.rid, expiry);
    println!("-p {} -P {} -t {}", session.port, session.cert_sha256, token);
    tokio::time::sleep(Duration::from_secs(seconds)).await;
    sessions.shutdown(Duration::from_secs(5)).await;
    Ok(())
}

fn default_state_dir() -> PathBuf {
    let base = std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_else(|| PathBuf::from("."));
    base.join("ghost").join("shade")
}

fn host_name() -> String {
    std::env::var("COMPUTERNAME").unwrap_or_else(|_| "localhost".into())
}

/// A dual-stack UDP socket: IPv6 and, mapped, IPv4 (Windows defaults to
/// IPv6-only).
fn bind_dual_stack(port: u16) -> Result<std::net::UdpSocket> {
    use socket2::{Domain, Protocol, Socket, Type};
    let socket = Socket::new(Domain::IPV6, Type::DGRAM, Some(Protocol::UDP))?;
    socket.set_only_v6(false)?;
    socket.bind(&SocketAddr::from((Ipv6Addr::UNSPECIFIED, port)).into())?;
    Ok(socket.into())
}

fn server_config(cert: &cert::HostCert) -> Result<quinn::ServerConfig> {
    // ring, as the rest of ghost uses; its lack of post-quantum key
    // exchange is what the deprecation is about.
    #[allow(deprecated)]
    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let mut tls = rustls::ServerConfig::builder_with_provider(provider)
        .with_protocol_versions(&[&rustls::version::TLS13])?
        .with_no_client_auth()
        .with_single_cert(vec![cert.cert.clone()], cert.key.clone_key())?;
    tls.alpn_protocols = vec![b"gdp/1".to_vec()];
    let mut config = quinn::ServerConfig::with_crypto(Arc::new(QuicServerConfig::try_from(tls)?));
    // §2.2: the lobby is one client-opened bidirectional stream.
    let mut transport = quinn::TransportConfig::default();
    transport.max_concurrent_bidi_streams(1u32.into());
    transport.max_concurrent_uni_streams(0u32.into());
    transport.datagram_receive_buffer_size(None);
    transport.max_idle_timeout(Some(Duration::from_secs(30).try_into()?));
    config.transport_config(Arc::new(transport));
    Ok(config)
}

async fn serve(
    port: u16,
    session_port_base: u16,
    session_ports: u16,
    session_exe: Option<PathBuf>,
    state_dir: Option<PathBuf>,
    session_args: Vec<String>,
) -> Result<()> {
    if session_ports == 0 || session_port_base as u32 + session_ports as u32 > 65536 {
        bail!("the session port range runs past 65535");
    }
    if (session_port_base..session_port_base.saturating_add(session_ports)).contains(&port) {
        bail!("the session port range contains the lobby port");
    }
    let session_exe = match session_exe {
        Some(p) => p,
        None => std::env::current_exe()?.with_file_name("shade-session.exe"),
    };
    if !session_exe.exists() {
        bail!("{} not found (--session-exe)", session_exe.display());
    }

    let cert = cert::load_or_create(&state_dir.unwrap_or_else(default_state_dir), &host_name())?;
    let socket = bind_dual_stack(port).with_context(|| format!("binding UDP port {port}"))?;
    let endpoint = quinn::Endpoint::new(
        quinn::EndpointConfig::default(),
        Some(server_config(&cert)?),
        socket,
        Arc::new(quinn::TokioRuntime),
    )?;

    let account = auth::current_account().context("reading this process's account")?;
    tracing::info!(
        "lobby on UDP port {port}, certificate {}; serving {} ({}) only, in this Windows session",
        cert.sha256,
        account.name,
        account.sid
    );
    let lobby = Arc::new(lobby::Lobby {
        sessions: sessions::Sessions::new(sessions::Config {
            session_exe,
            port_base: session_port_base,
            port_count: session_ports,
            session_args,
        }),
        only_account: Some(account),
    });

    loop {
        tokio::select! {
            incoming = endpoint.accept() => {
                let Some(incoming) = incoming else { break };
                let lobby = lobby.clone();
                tokio::spawn(async move {
                    match incoming.await {
                        Ok(conn) => lobby.serve(conn).await,
                        Err(e) => tracing::debug!("handshake failed: {e}"),
                    }
                });
            }
            _ = tokio::signal::ctrl_c() => {
                tracing::info!("stopping");
                break;
            }
        }
    }
    lobby.sessions.shutdown(Duration::from_secs(5)).await;
    endpoint.close(0u32.into(), b"");
    Ok(())
}

/// Whether stderr can show colour: a console that takes ANSI sequences
/// once asked to (a plain conhost window needs the asking), or nothing
/// that is a file or pipe.
fn stderr_takes_ansi() -> bool {
    use std::io::IsTerminal;
    use windows_sys::Win32::System::Console::{
        GetConsoleMode, GetStdHandle, SetConsoleMode, ENABLE_VIRTUAL_TERMINAL_PROCESSING, STD_ERROR_HANDLE,
    };
    if !std::io::stderr().is_terminal() {
        return false;
    }
    unsafe {
        let handle = GetStdHandle(STD_ERROR_HANDLE);
        let mut mode = 0;
        GetConsoleMode(handle, &mut mode) != 0
            && SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0
    }
}

#[tokio::main]
async fn main() -> Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_env("SHADE_LOG").unwrap_or_else(|_| "info".into()),
        )
        .with_ansi(stderr_takes_ansi())
        .with_writer(std::io::stderr)
        .init();
    match Cli::parse().command {
        Command::Serve { port, session_port_base, session_ports, session_exe, state_dir, session_args } => {
            serve(port, session_port_base, session_ports, session_exe, state_dir, session_args).await
        }
        Command::SessionTest { seconds, session_port_base, session_ports, session_exe, session_args } => {
            session_test(seconds, session_port_base, session_ports, session_exe, session_args).await
        }
        Command::Fingerprint { state_dir } => {
            let cert = cert::load_or_create(&state_dir.unwrap_or_else(default_state_dir), &host_name())?;
            println!("{}", cert.sha256);
            Ok(())
        }
    }
}
