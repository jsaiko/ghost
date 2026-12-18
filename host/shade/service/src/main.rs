// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! shade.exe: the service of shade, ghost's Windows host. Serves the GDP
//! lobby (gdp-spec.md §4): signs users in against Windows' accounts,
//! starts or finds their session's shade-session, and redirects their
//! client to it with a single-use token.
//!
//! `shade install` sets it up as the ghost-shade Windows service, which
//! starts each user's session agent in their own Windows session.
//! `shade serve` runs it in a console instead, for development, serving
//! only the account it runs as. `shade join` joins it to a Veil broker,
//! which it then keeps a channel to (broker.rs).

mod auth;
mod broker;
mod cert;
mod framing;
mod launch;
mod lobby;
mod service;
mod sessions;
mod token;
mod wrds;

pub mod proto {
    pub mod broker {
        include!(concat!(env!("OUT_DIR"), "/ghost.broker.rs"));
    }
    pub mod lobby {
        include!(concat!(env!("OUT_DIR"), "/gdp.lobby.rs"));
    }
    pub mod control {
        include!(concat!(env!("OUT_DIR"), "/shade.control.rs"));
    }
}

use std::future::Future;
use std::net::{Ipv6Addr, SocketAddr};
use std::path::PathBuf;
use std::sync::Arc;
use std::time::Duration;

use anyhow::{bail, Context, Result};
use clap::{Args, Parser, Subcommand};
use quinn::crypto::rustls::QuicServerConfig;

#[derive(Parser)]
#[command(name = "shade", about = "ghost's Windows host: the GDP lobby and session starter")]
struct Cli {
    #[command(subcommand)]
    command: Command,
}

/// How the lobby and its sessions are set up; `serve`, `install` and the
/// service share them.
#[derive(Args, Clone, Debug)]
pub struct ServeArgs {
    /// UDP port of the lobby.
    #[arg(long, default_value_t = 4442)]
    pub port: u16,
    /// First UDP port for sessions, and how many there are.
    #[arg(long, default_value_t = 47100)]
    pub session_port_base: u16,
    #[arg(long, default_value_t = 64)]
    pub session_ports: u16,
    /// shade-session.exe; default: next to this executable.
    #[arg(long)]
    pub session_exe: Option<PathBuf>,
    /// Where the host certificate lives; default: %LOCALAPPDATA%\ghost\shade
    /// for `serve`, %ProgramData%\ghost\shade for the service.
    #[arg(long)]
    pub state_dir: Option<PathBuf>,
    /// Extra arguments for each shade-session, e.g. "-v" or "-b 30".
    #[arg(long, allow_hyphen_values = true, num_args = 1..)]
    pub session_args: Vec<String>,
}

impl ServeArgs {
    pub fn check_ports(&self) -> Result<()> {
        if self.session_ports == 0 || self.session_port_base as u32 + self.session_ports as u32 > 65536 {
            bail!("the session port range runs past 65535");
        }
        let (first, last) = self.session_port_range();
        if (first..=last).contains(&self.port) {
            bail!("the session port range contains the lobby port");
        }
        Ok(())
    }

    pub fn session_port_range(&self) -> (u16, u16) {
        (self.session_port_base, self.session_port_base + (self.session_ports - 1))
    }

    /// The arguments the installed service runs with: these settings, with
    /// the installed paths left to their defaults.
    pub fn service_cli(&self) -> Vec<String> {
        let mut out = vec![
            "--port".into(),
            self.port.to_string(),
            "--session-port-base".into(),
            self.session_port_base.to_string(),
            "--session-ports".into(),
            self.session_ports.to_string(),
        ];
        if !self.session_args.is_empty() {
            out.push("--session-args".into());
            out.extend(self.session_args.iter().cloned());
        }
        out
    }
}

#[derive(Subcommand)]
enum Command {
    /// Serve the lobby in this console, for the account it runs as only.
    Serve(ServeArgs),
    /// Install (or update) the ghost-shade service and start it. Needs an
    /// elevated prompt.
    Install(ServeArgs),
    /// Stop and remove the service, its programs and firewall rules; the
    /// host certificate stays.
    Uninstall,
    /// Run as the service (the Service Control Manager starts this).
    #[command(hide = true)]
    Service(ServeArgs),
    /// Print the host certificate's fingerprint, for clients to pin.
    Fingerprint {
        /// The service's certificate (needs an elevated prompt) rather
        /// than `serve`'s.
        #[arg(long)]
        service: bool,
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
        #[command(flatten)]
        serve: ServeArgs,
    },
    /// Join this host to a Veil broker (gdp-spec.md §13.2), with a token
    /// from Veil's admin UI. Needs an elevated prompt (the service's
    /// certificate); restart the service afterwards.
    Join {
        /// Veil's lobby: host or host:port (default port 4442).
        veil: String,
        /// The join token: <id>.<secret>:sha256:<fingerprint>.
        #[arg(long)]
        token: String,
        /// Where clients reach this host's sessions directly (default: its
        /// DNS name).
        #[arg(long)]
        address: Option<String>,
        /// Accept logins only through Veil: no lobby listener of its own.
        #[arg(long)]
        broker_only: bool,
        /// Join even though this host already is.
        #[arg(long)]
        force: bool,
        /// The state directory (default: the service's).
        #[arg(long)]
        state_dir: Option<PathBuf>,
    },
    /// Tell Veil to forget this host, and stop joining it.
    Leave {
        #[arg(long)]
        state_dir: Option<PathBuf>,
    },
    /// The RDS protocol provider, ghost-wrds: GDP sessions TermService
    /// creates, with no RDP or console session to start from.
    Wrds {
        #[command(subcommand)]
        action: WrdsCommand,
    },
}

#[derive(Subcommand)]
enum WrdsCommand {
    /// Install ghost-wrds.dll and register it with TermService (which
    /// loads it when it next starts). Needs an elevated prompt.
    Install {
        /// The DLL to install (default: beside shade.exe, or the installed one).
        #[arg(long)]
        dll: Option<PathBuf>,
    },
    /// Unregister it.
    Uninstall,
    /// Ask TermService for a user's session through it, and report what
    /// happens. Needs an elevated prompt; the password comes from
    /// SHADE_WRDS_PASSWORD or is asked for.
    Test {
        /// The account: DOMAIN\user, user@domain, or user.
        user: String,
        #[arg(long, default_value_t = 1920)]
        width: u32,
        #[arg(long, default_value_t = 1080)]
        height: u32,
    },
}

/// Where this process runs.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Mode {
    /// In a console, as the developer's account: serves that account only,
    /// starting its session beside this process.
    Console,
    /// As the ghost-shade service, LocalSystem: serves every account that
    /// has a Windows session here, starting the agent in it.
    Service,
}

fn user_state_dir() -> PathBuf {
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
    // Nothing crosses the lobby while Windows signs a user in, which can
    // take a minute or more (a first sign-in makes their profile): ping, so
    // neither end calls the connection idle meanwhile.
    transport.keep_alive_interval(Some(Duration::from_secs(10)));
    config.transport_config(Arc::new(transport));
    Ok(config)
}

fn session_exe(args: &ServeArgs) -> Result<PathBuf> {
    let exe = match &args.session_exe {
        Some(p) => p.clone(),
        None => std::env::current_exe()?.with_file_name("shade-session.exe"),
    };
    if !exe.exists() {
        bail!("{} not found (--session-exe)", exe.display());
    }
    Ok(exe)
}

/// Serves the lobby until `stop` completes, then ends every session.
pub async fn serve(args: ServeArgs, mode: Mode, stop: impl Future<Output = ()>) -> Result<()> {
    args.check_ports()?;
    let session_exe = session_exe(&args)?;
    let state_dir = args.state_dir.clone().unwrap_or_else(|| match mode {
        Mode::Console => user_state_dir(),
        Mode::Service => service::state_dir(),
    });
    if mode == Mode::Service {
        service::create_private_dir(&state_dir)?;
    }
    let cert = Arc::new(cert::load_or_create(&state_dir, &host_name())?);
    let broker = broker::BrokerConfig::load(&state_dir)?;
    // broker_only: no lobby listener at all, so every login comes through Veil.
    let endpoint = match &broker {
        Some(b) if b.broker_only => {
            tracing::info!("broker_only: no lobby listener; logins come through Veil");
            None
        }
        _ => {
            let socket = bind_dual_stack(args.port).with_context(|| format!("binding UDP port {}", args.port))?;
            Some(quinn::Endpoint::new(
                quinn::EndpointConfig::default(),
                Some(server_config(&cert)?),
                socket,
                Arc::new(quinn::TokioRuntime),
            )?)
        }
    };

    let (launch_mode, only_account) = match mode {
        Mode::Console => {
            let account = auth::current_account().context("reading this process's account")?;
            tracing::info!(
                "lobby on UDP port {}, certificate {}; serving {} ({}) only, in this Windows session",
                args.port,
                cert.sha256,
                account.name,
                account.sid
            );
            (sessions::LaunchMode::Child, Some(account))
        }
        Mode::Service => {
            let log_dir = state_dir.join("logs");
            service::create_private_dir(&log_dir)?;
            tracing::info!(
                "lobby on UDP port {}, certificate {}; sessions on UDP {}-{}",
                args.port,
                cert.sha256,
                args.session_port_range().0,
                args.session_port_range().1
            );
            (sessions::LaunchMode::InSession { log_dir }, None)
        }
    };
    let lobby = Arc::new(lobby::Lobby {
        sessions: sessions::Sessions::new(sessions::Config {
            session_exe,
            port_base: args.session_port_base,
            port_count: args.session_ports,
            session_args: args.session_args.clone(),
            mode: launch_mode,
        }),
        only_account,
    });
    if let Some(b) = broker {
        tracing::info!("joined to Veil at {} as device {}", b.address, b.device_id);
        tokio::spawn(broker::run(b, cert.clone(), lobby.clone()));
    }

    tokio::pin!(stop);
    loop {
        tokio::select! {
            incoming = async { match &endpoint { Some(e) => e.accept().await, None => std::future::pending().await } } => {
                let Some(incoming) = incoming else { break };
                let lobby = lobby.clone();
                tokio::spawn(async move {
                    match incoming.await {
                        Ok(conn) => lobby.serve(conn).await,
                        Err(e) => tracing::debug!("handshake failed: {e}"),
                    }
                });
            }
            _ = &mut stop => break,
        }
    }
    tracing::info!("stopping");
    lobby.sessions.shutdown(Duration::from_secs(5)).await;
    if let Some(endpoint) = endpoint {
        endpoint.close(0u32.into(), b"");
    }
    Ok(())
}

async fn session_test(seconds: u64, args: ServeArgs) -> Result<()> {
    let account = auth::current_account().context("reading this process's account")?;
    let sessions = sessions::Sessions::new(sessions::Config {
        session_exe: session_exe(&args)?,
        port_base: args.session_port_base,
        port_count: args.session_ports,
        session_args: args.session_args.clone(),
        mode: sessions::LaunchMode::Child,
    });
    let session = sessions
        .ensure(&account, "desktop", None, false)
        .await
        .map_err(|e| anyhow::anyhow!("session start failed ({}): {}", e.code, e.message))?;
    let expiry = sessions::now_unix() + token::TOKEN_LIFETIME_SECS;
    let token = token::mint(&session.secret, account.rid, expiry);
    println!("-p {} -P {} -t {}", session.port, session.cert_sha256, token);
    tokio::time::sleep(Duration::from_secs(seconds)).await;
    sessions.shutdown(Duration::from_secs(5)).await;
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

fn log_filter() -> tracing_subscriber::EnvFilter {
    tracing_subscriber::EnvFilter::try_from_env("SHADE_LOG").unwrap_or_else(|_| "info".into())
}

fn init_console_logging() {
    tracing_subscriber::fmt()
        .with_env_filter(log_filter())
        .with_ansi(stderr_takes_ansi())
        .with_writer(std::io::stderr)
        .init();
}

/// The service logs to %ProgramData%\ghost\shade\shade.log.
fn init_service_logging() -> Result<()> {
    let dir = service::state_dir();
    service::create_private_dir(&dir)?;
    let file = std::fs::OpenOptions::new().create(true).append(true).open(dir.join("shade.log"))?;
    tracing_subscriber::fmt()
        .with_env_filter(log_filter())
        .with_ansi(false)
        .with_writer(std::sync::Mutex::new(file))
        .init();
    Ok(())
}

fn main() -> Result<()> {
    match Cli::parse().command {
        Command::Service(args) => {
            init_service_logging()?;
            service::run(args)
        }
        command => {
            init_console_logging();
            let runtime = tokio::runtime::Runtime::new()?;
            runtime.block_on(async move {
                match command {
                    Command::Serve(args) => {
                        serve(args, Mode::Console, async {
                            let _ = tokio::signal::ctrl_c().await;
                        })
                        .await
                    }
                    Command::Install(args) => service::install(&args),
                    Command::Uninstall => service::uninstall(),
                    Command::SessionTest { seconds, serve } => session_test(seconds, serve).await,
                    Command::Join { veil, token, address, broker_only, force, state_dir } => {
                        let dir = state_dir.unwrap_or_else(service::state_dir);
                        service::create_private_dir(&dir)?;
                        let cert = cert::load_or_create(&dir, &host_name())
                            .with_context(|| format!("the host certificate in {} (elevated prompt?)", dir.display()))?;
                        broker::join(&dir, &cert, &veil, &token, address, broker_only, force).await
                    }
                    Command::Leave { state_dir } => {
                        let dir = state_dir.unwrap_or_else(service::state_dir);
                        let cert = cert::load_or_create(&dir, &host_name())
                            .with_context(|| format!("the host certificate in {} (elevated prompt?)", dir.display()))?;
                        broker::leave(&dir, &cert).await
                    }
                    Command::Wrds { action } => match action {
                        WrdsCommand::Install { dll } => wrds::install(dll),
                        WrdsCommand::Uninstall => wrds::uninstall(),
                        WrdsCommand::Test { user, width, height } => wrds::test(&user, width, height).await,
                    },
                    Command::Fingerprint { service: for_service, state_dir } => {
                        let dir = state_dir.unwrap_or_else(|| {
                            if for_service {
                                service::state_dir()
                            } else {
                                user_state_dir()
                            }
                        });
                        if for_service {
                            match cert::fingerprint_when_ready(&dir, Duration::ZERO) {
                                Some(sha256) => println!("{sha256}"),
                                None => bail!("no readable certificate in {} (elevated prompt?)", dir.display()),
                            }
                        } else {
                            println!("{}", cert::load_or_create(&dir, &host_name())?.sha256);
                        }
                        Ok(())
                    }
                    Command::Service(_) => unreachable!(),
                }
            })
        }
    }
}
