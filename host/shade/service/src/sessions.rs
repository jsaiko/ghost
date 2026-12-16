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
//! process. Creating that Windows session when the user has none is what
//! the RDS protocol provider (ghost-wrds) is for.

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
    /// (gdp-spec.md §4.6), or a new one.
    pub async fn ensure(self: &Arc<Self>, account: &Account, session_type: &str) -> Result<Arc<Session>, StartError> {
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
            return Ok(s);
        }
        self.start(account, session_type).await
    }

    async fn start(self: &Arc<Self>, account: &Account, session_type: &str) -> Result<Arc<Session>, StartError> {
        let fail = |message: String| StartError { code: SESSION_START_FAILED, message };
        let id = random_hex(8);
        let mut secret = Zeroizing::new([0u8; 32]);
        rand::rng().fill_bytes(secret.as_mut());

        let exe = &self.config.session_exe;
        let args = &self.config.session_args;
        let spawned = match &self.config.mode {
            LaunchMode::Child => launch::spawn_child(exe, args),
            LaunchMode::AsUser { log_dir } => {
                let log_path = log_dir.join(format!("session-{id}.log"));
                let log = OpenOptions::new()
                    .create(true)
                    .append(true)
                    .open(&log_path)
                    .map_err(|e| fail(format!("cannot open {}: {e}", log_path.display())))?;
                launch::spawn_as_user(exe, args, account, log)
            }
        }
        .map_err(|e| fail(e.to_string()))?;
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
                    Ok(_) => {}
                    Err(_) => break,
                }
            }
            let code = process.wait().await;
            s.alive.store(false, Ordering::SeqCst);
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
