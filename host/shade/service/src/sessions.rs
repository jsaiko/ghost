// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! Which sessions are running, one per account, and starting new ones.
//!
//! A session is a shade-session process started with -S. This service
//! sends it the session's secret and a port range on its stdin
//! (proto/shade_control.proto), and it answers with the port it bound and
//! its certificate's fingerprint, then reports viewers coming and going.
//! Its stdin stays open for as long as the session runs: closing it (this
//! service exiting) ends the session process.
//!
//! For now the process starts in this service's own Windows session, as
//! its own user, so only that user can be served. Starting it in a session
//! of the signed-in user's own, created by TermService, is what the RDS
//! protocol provider (ghost-wrds) is for.

use std::collections::HashMap;
use std::path::PathBuf;
use std::process::Stdio;
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use rand::RngCore;
use tokio::process::{ChildStdin, Command};
use zeroize::Zeroizing;

use crate::auth::Account;
use crate::framing::{read_frame, write_frame};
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
    stdin: Mutex<Option<ChildStdin>>,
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

pub struct Config {
    pub session_exe: PathBuf,
    pub port_base: u16,
    pub port_count: u16,
    /// Extra arguments for every shade-session (-v, -g, -b ...).
    pub session_args: Vec<String>,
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

impl Sessions {
    pub fn new(config: Config) -> Arc<Self> {
        Arc::new(Sessions { config, by_sid: Mutex::new(HashMap::new()), locks: Mutex::new(HashMap::new()) })
    }

    /// Ends every session: closes their channels, which tells each process
    /// to close its viewer and clean up, and waits up to `grace` for them.
    /// Whatever is still running then is killed when its task is dropped.
    pub async fn shutdown(&self, grace: Duration) {
        let all: Vec<Arc<Session>> = self.by_sid.lock().unwrap().values().cloned().collect();
        for s in &all {
            s.stdin.lock().unwrap().take();
        }
        let deadline = tokio::time::Instant::now() + grace;
        while all.iter().any(|s| s.alive()) && tokio::time::Instant::now() < deadline {
            tokio::time::sleep(Duration::from_millis(50)).await;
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
        let mut secret = Zeroizing::new([0u8; 32]);
        rand::rng().fill_bytes(secret.as_mut());

        let mut child = Command::new(&self.config.session_exe)
            .arg("-S")
            .args(&self.config.session_args)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::inherit())
            .kill_on_drop(true)
            .spawn()
            .map_err(|e| fail(format!("cannot start {}: {e}", self.config.session_exe.display())))?;
        let mut stdin = child.stdin.take().expect("piped");
        let mut stdout = child.stdout.take().expect("piped");

        let init = ServiceToSession {
            msg: Some(service_to_session::Msg::Init(SessionInit {
                session_secret: secret.to_vec(),
                port_base: self.config.port_base as u32,
                port_count: self.config.port_count as u32,
                session_type: session_type.to_string(),
            })),
        };
        write_frame(&mut stdin, &init).await.map_err(|e| fail(format!("cannot reach shade-session: {e}")))?;

        let first = tokio::time::timeout(START_TIMEOUT, read_frame::<SessionToService, _>(&mut stdout, 64 * 1024))
            .await
            .map_err(|_| fail("shade-session did not start in time".into()))?
            .map_err(|e| fail(format!("shade-session ended while starting ({e:?})")))?;
        let ready = match first.msg {
            Some(session_to_service::Msg::Ready(r)) => r,
            Some(session_to_service::Msg::Failed(f)) => {
                let code = if f.code == HOST_FULL { HOST_FULL } else { SESSION_START_FAILED };
                return Err(StartError { code, message: f.message });
            }
            _ => return Err(fail("shade-session answered with something other than ready".into())),
        };
        let port = u16::try_from(ready.port).map_err(|_| fail("shade-session reported a bad port".into()))?;

        let mut id = [0u8; 8];
        rand::rng().fill_bytes(&mut id);
        let now = now_unix();
        let session = Arc::new(Session {
            id: id.iter().map(|b| format!("{b:02x}")).collect(),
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
        });
        self.by_sid.lock().unwrap().insert(account.sid.clone(), session.clone());
        tracing::info!(
            "started session {} for {} on port {} (pid {:?})",
            session.id,
            account.name,
            port,
            child.id()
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
            let status = child.wait().await;
            s.alive.store(false, Ordering::SeqCst);
            let mut map = this.by_sid.lock().unwrap();
            if map.get(&s.account.sid).is_some_and(|cur| Arc::ptr_eq(cur, &s)) {
                map.remove(&s.account.sid);
            }
            tracing::info!("session {} for {} ended ({status:?})", s.id, s.account.name);
        });
        Ok(session)
    }
}
