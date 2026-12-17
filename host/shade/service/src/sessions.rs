// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! Which sessions are running, one per account, and starting new ones.
//!
//! A session is a shade-session process started with -S. This service
//! sends it the session's secret and a port range on its stdin
//! (proto/shade_control.proto), and it answers with the port it bound and
//! its certificate's fingerprint, then reports viewers coming and going.
//! Its stdin stays open for as long as the session runs: closing it (this
//! service stopping) ends the session process.
//!
//! Where it runs is launch.rs's business: as the service, in the user's
//! own interactive Windows session; under `shade serve`, beside this
//! process. When the user has no connected Windows session, the service
//! has TermService sign them in to one -- new, or their disconnected one --
//! through the RDS protocol provider (wrds.rs), and keeps that connection
//! for as long as the session runs.

use std::collections::HashMap;
use std::fs::OpenOptions;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use rand::RngCore;
use zeroize::Zeroizing;

use crate::auth::Account;
use crate::framing::{read_frame, write_frame};
use crate::launch::{self, Killer, Writer};
use crate::proto::control::{service_to_session, session_to_service, ServiceToSession, SessionInit, SessionToService};
use crate::wrds;

/// How long a starting session has to say it's ready.
const START_TIMEOUT: Duration = Duration::from_secs(20);

/// gdp-spec.md §12 codes a session start can fail with.
pub const HOST_FULL: u32 = 31;
pub const SESSION_START_FAILED: u32 = 32;

pub struct Session {
    pub id: String,
    pub account: Account,
    pub session_type: String,
    pub secret: Zeroizing<[u8; 32]>,
    pub port: u16,
    pub cert_sha256: String,
    pub started_at_unix: i64,
    pub last_active_unix: AtomicI64,
    pub viewer_attached: AtomicBool,
    alive: AtomicBool,
    /// Held open for the session's life; closing it asks the process to end.
    stdin: Mutex<Option<Writer>>,
    killer: Killer,
    /// The Windows session it runs in (none under `shade serve`).
    windows_session: Option<u32>,
    /// When ghost-wrds signed the user in for this session: its connection,
    /// which keeps their Windows session connected. Dropping it disconnects
    /// that (it stays signed in).
    windows_connection: Mutex<Option<wrds::Held>>,
}

impl Session {
    pub fn alive(&self) -> bool {
        self.alive.load(Ordering::SeqCst)
    }
}

pub struct StartError {
    pub code: u32,
    pub message: String,
}

/// What the user signed in with, for signing them in to Windows when they
/// have no session there.
pub struct Credentials {
    pub password: Zeroizing<String>,
    /// The client's address, which Windows shows as the session's.
    pub client_address: String,
}

/// The size of a Windows session ghost-wrds creates, until the client says.
const NEW_SESSION_SIZE: (u32, u32) = (1920, 1080);
/// How long after sign-in Windows has to give a new session its user's
/// token.
const TOKEN_TIMEOUT: Duration = Duration::from_secs(15);

/// Where sessions start.
pub enum LaunchMode {
    /// Beside this process, as its user (`shade serve`).
    Child,
    /// In each user's interactive Windows session, as them (the service);
    /// their logs go to `log_dir`.
    AsUser { log_dir: PathBuf },
}

pub struct Config {
    pub session_exe: PathBuf,
    pub port_base: u16,
    pub port_count: u16,
    /// Extra arguments for every shade-session (-v, -g, -b ...).
    pub session_args: Vec<String>,
    pub mode: LaunchMode,
}

pub struct Sessions {
    config: Config,
    by_sid: Mutex<HashMap<String, Arc<Session>>>,
    /// One lock per account: two logins of one user never start two sessions.
    locks: Mutex<HashMap<String, Arc<tokio::sync::Mutex<()>>>>,
}

pub fn now_unix() -> i64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0)
}

/// Signs the account in to Windows through ghost-wrds.
async fn sign_in(account: &Account, credentials: &Credentials) -> anyhow::Result<(wrds::Link, u32)> {
    let (user, domain) = crate::auth::split_name(&account.name);
    let request = wrds::ConnectRequest {
        user,
        domain: domain.unwrap_or_default(),
        password: credentials.password.clone(),
        width: NEW_SESSION_SIZE.0,
        height: NEW_SESSION_SIZE.1,
        client_name: "ghost".into(),
        client_address: credentials.client_address.clone(),
    };
    tracing::info!("{} has no connected Windows session here; asking TermService for one", account.name);
    let (link, session_id) = wrds::sign_in(&request).await?;
    tracing::info!("{} is signed in to Windows session {session_id}", account.name);
    Ok((link, session_id))
}

fn random_hex(bytes: usize) -> String {
    let mut buf = vec![0u8; bytes];
    rand::rng().fill_bytes(&mut buf);
    buf.iter().map(|b| format!("{b:02x}")).collect()
}

impl Sessions {
    pub fn new(config: Config) -> Arc<Self> {
        Arc::new(Sessions { config, by_sid: Mutex::new(HashMap::new()), locks: Mutex::new(HashMap::new()) })
    }

    /// Ends every session: closes their channels, which tells each process
    /// to close its viewer and clean up, waits up to `grace` for them, and
    /// kills whatever is still running then.
    pub async fn shutdown(&self, grace: Duration) {
        let all: Vec<Arc<Session>> = self.by_sid.lock().unwrap().values().cloned().collect();
        for s in &all {
            s.stdin.lock().unwrap().take();
        }
        let deadline = tokio::time::Instant::now() + grace;
        while all.iter().any(|s| s.alive()) && tokio::time::Instant::now() < deadline {
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
        for s in all.iter().filter(|s| s.alive()) {
            tracing::info!("session {} did not end in time; killing it", s.id);
            s.killer.kill();
        }
        for s in &all {
            s.windows_connection.lock().unwrap().take();
        }
    }

    /// The account's running session, if any.
    pub fn find(&self, sid: &str) -> Option<Arc<Session>> {
        let map = self.by_sid.lock().unwrap();
        map.get(sid).filter(|s| s.alive()).cloned()
    }

    fn lock_for(&self, sid: &str) -> Arc<tokio::sync::Mutex<()>> {
        self.locks.lock().unwrap().entry(sid.to_string()).or_default().clone()
    }

    /// The account's session: the running one whatever type was asked for
    /// (gdp-spec.md §4.6), or a new one -- signing them in to Windows with
    /// `credentials` first, if need be and they're given.
    pub async fn ensure(
        self: &Arc<Self>,
        account: &Account,
        session_type: &str,
        credentials: Option<&Credentials>,
    ) -> Result<Arc<Session>, StartError> {
        let lock = self.lock_for(&account.sid);
        let _held = lock.lock().await;
        if let Some(s) = self.find(&account.sid) {
            if s.session_type != session_type {
                tracing::info!(
                    "{} asked for {session_type:?}; reattaching to their {:?} session",
                    account.name,
                    s.session_type
                );
            }
            // Its Windows session disconnected (TermService restarted, or
            // another client took it): reconnect it, which has no display
            // to capture otherwise.
            if let (Some(windows_session), Some(credentials)) = (s.windows_session, credentials) {
                if !launch::session_active(windows_session) {
                    let (link, reconnected) =
                        sign_in(account, credentials).await.map_err(|e| StartError {
                            code: SESSION_START_FAILED,
                            message: format!("{e:#}"),
                        })?;
                    let held = link.hold(format!("Windows session {reconnected} for {}", account.name));
                    if reconnected != windows_session {
                        // Signed in somewhere else: this session's process
                        // isn't there. Unexpected, with one session a user.
                        return Err(StartError {
                            code: SESSION_START_FAILED,
                            message: format!(
                                "Windows signed {} in to session {reconnected}, not their session {windows_session}",
                                account.name
                            ),
                        });
                    }
                    *s.windows_connection.lock().unwrap() = Some(held);
                }
            }
            return Ok(s);
        }
        self.start(account, session_type, credentials).await
    }

    async fn start(
        self: &Arc<Self>,
        account: &Account,
        session_type: &str,
        credentials: Option<&Credentials>,
    ) -> Result<Arc<Session>, StartError> {
        let fail = |message: String| StartError { code: SESSION_START_FAILED, message };
        let id = random_hex(8);
        let mut secret = Zeroizing::new([0u8; 32]);
        rand::rng().fill_bytes(secret.as_mut());

        let exe = &self.config.session_exe;
        let args = &self.config.session_args;
        let mut windows_connection = None;
        let spawned = match &self.config.mode {
            LaunchMode::Child => launch::spawn_child(exe, args).map_err(|e| fail(e.to_string()))?,
            LaunchMode::AsUser { log_dir } => {
                let log_path = log_dir.join(format!("session-{id}.log"));
                let open_log = || {
                    OpenOptions::new()
                        .create(true)
                        .append(true)
                        .open(&log_path)
                        .map_err(|e| fail(format!("cannot open {}: {e}", log_path.display())))
                };
                match credentials {
                    Some(credentials) if !launch::has_active_session(account) => {
                        let (link, windows_session) = sign_in(account, credentials).await.map_err(|e| fail(format!("{e:#}")))?;
                        windows_connection =
                            Some(link.hold(format!("Windows session {windows_session} for {}", account.name)));
                        // Signed in, the session may not have the user's
                        // token for a moment yet.
                        let deadline = tokio::time::Instant::now() + TOKEN_TIMEOUT;
                        loop {
                            match launch::spawn_in_session(exe, args, account, windows_session, open_log()?) {
                                Ok(s) => break s,
                                Err(e) if tokio::time::Instant::now() < deadline => {
                                    tracing::debug!("{e:#}; trying again");
                                    tokio::time::sleep(Duration::from_millis(250)).await;
                                }
                                Err(e) => return Err(fail(e.to_string())),
                            }
                        }
                    }
                    _ => launch::spawn_as_user(exe, args, account, open_log()?).map_err(|e| fail(e.to_string()))?,
                }
            }
        };
        let mut stdin = spawned.stdin;
        let mut stdout = spawned.stdout;
        let process = spawned.process;
        let killer = process.killer();
        let pid = process.pid();

        let init = ServiceToSession {
            msg: Some(service_to_session::Msg::Init(SessionInit {
                session_secret: secret.to_vec(),
                port_base: self.config.port_base as u32,
                port_count: self.config.port_count as u32,
                session_type: session_type.to_string(),
            })),
        };
        let handshake = async {
            write_frame(&mut stdin, &init).await.map_err(|e| fail(format!("cannot reach shade-session: {e}")))?;
            tokio::time::timeout(START_TIMEOUT, read_frame::<SessionToService, _>(&mut stdout, 64 * 1024))
                .await
                .map_err(|_| fail("shade-session did not start in time".into()))?
                .map_err(|e| fail(format!("shade-session ended while starting ({e:?})")))
        };
        let first = match handshake.await {
            Ok(f) => f,
            Err(e) => {
                killer.kill();
                return Err(e);
            }
        };
        let ready = match first.msg {
            Some(session_to_service::Msg::Ready(r)) => r,
            Some(session_to_service::Msg::Failed(f)) => {
                let code = if f.code == HOST_FULL { HOST_FULL } else { SESSION_START_FAILED };
                return Err(StartError { code, message: f.message });
            }
            _ => {
                killer.kill();
                return Err(fail("shade-session answered with something other than ready".into()));
            }
        };
        let Ok(port) = u16::try_from(ready.port) else {
            killer.kill();
            return Err(fail("shade-session reported a bad port".into()));
        };

        let now = now_unix();
        let session = Arc::new(Session {
            id,
            account: account.clone(),
            session_type: session_type.to_string(),
            secret,
            port,
            cert_sha256: ready.cert_sha256,
            started_at_unix: now,
            last_active_unix: AtomicI64::new(now),
            viewer_attached: AtomicBool::new(false),
            alive: AtomicBool::new(true),
            stdin: Mutex::new(Some(stdin)),
            killer,
            windows_session: matches!(self.config.mode, LaunchMode::AsUser { .. }).then_some(spawned.windows_session),
            windows_connection: Mutex::new(windows_connection),
        });
        self.by_sid.lock().unwrap().insert(account.sid.clone(), session.clone());
        tracing::info!(
            "started session {} for {} on port {} (pid {:?}, Windows session {})",
            session.id,
            account.name,
            port,
            pid,
            spawned.windows_session
        );

        // Follow the session until its process ends.
        let this = self.clone();
        let s = session.clone();
        tokio::spawn(async move {
            let mut logout = false;
            loop {
                match read_frame::<SessionToService, _>(&mut stdout, 64 * 1024).await {
                    Ok(SessionToService { msg: Some(session_to_service::Msg::Viewer(v)) }) => {
                        s.viewer_attached.store(v.attached, Ordering::SeqCst);
                        s.last_active_unix.store(now_unix(), Ordering::SeqCst);
                        tracing::info!(
                            "session {}: viewer {}",
                            s.id,
                            if v.attached { "attached" } else { "detached" }
                        );
                    }
                    Ok(SessionToService { msg: Some(session_to_service::Msg::Resize(r)) }) => {
                        // Only a Windows session ghost-wrds signed in can be
                        // resized: a console or RDP one is its own size.
                        match s.windows_connection.lock().unwrap().as_ref() {
                            Some(held) => {
                                tracing::info!("session {}: resizing to {}x{}", s.id, r.width, r.height);
                                held.set_size(r.width, r.height, r.refresh_mhz / 1000);
                            }
                            None => tracing::debug!(
                                "session {}: {}x{} asked for; its Windows session can't be resized",
                                s.id,
                                r.width,
                                r.height
                            ),
                        }
                    }
                    Ok(SessionToService { msg: Some(session_to_service::Msg::Logout(_)) }) => {
                        tracing::info!("session {}: the viewer asked to end it", s.id);
                        logout = true;
                    }
                    Ok(_) => {}
                    Err(_) => break,
                }
            }
            let code = process.wait().await;
            // A logoff happens under the account's lock, held until the
            // session is gone from the map: a sign-in that comes in
            // meanwhile waits for it, rather than reattaching to this
            // session or starting one in the Windows session being logged off.
            let lock = this.lock_for(&s.account.sid);
            let _held = if logout { Some(lock.lock().await) } else { None };
            if logout {
                match s.windows_session {
                    Some(id) => match launch::log_off(id) {
                        Ok(()) => tracing::info!("session {}: logged off Windows session {id}", s.id),
                        Err(e) => tracing::warn!("session {}: {e:#}", s.id),
                    },
                    // Under `shade serve` it runs in this process's own
                    // Windows session, which isn't the viewer's to end.
                    None => tracing::info!("session {}: not logging off under shade serve", s.id),
                }
            }
            s.alive.store(false, Ordering::SeqCst);
            s.windows_connection.lock().unwrap().take();
            {
                let mut map = this.by_sid.lock().unwrap();
                if map.get(&s.account.sid).is_some_and(|cur| Arc::ptr_eq(cur, &s)) {
                    map.remove(&s.account.sid);
                }
            }
            tracing::info!("session {} for {} ended (exit code {code:?})", s.id, s.account.name);
        });
        Ok(session)
    }
}
