// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! Which sessions are running, one per account, and starting new ones.
//!
//! A session is a shade process started with -S. This service
//! sends it the session's secret and a port range on its stdin
//! (proto/shade_control.proto), and it answers with the port it bound and
//! its certificate's fingerprint, then reports viewers coming and going.
//! Its stdin stays open for as long as the session runs: closing it (this
//! service stopping) ends the session process.
//!
//! Where it runs is launch.rs's business: as the service, in the user's
//! own Windows session; under `ghostd serve`, beside this process. As the
//! service, it has TermService connect that session to GDP through the RDS
//! protocol provider (wrds.rs) -- a new one, or their disconnected one --
//! and keeps that connection for as long as the session runs. A session of
//! theirs under another protocol (the console, RDP, Horizon), which GDP
//! can't reconnect, is logged out first if they agree, as Horizon does.
//! There is no streaming a session where it's connected.
//!
//! Sessions starting and ending, and viewers coming and going, are
//! broadcast as HostEvents: what a host joined to Veil reports to it
//! (broker.rs, gdp-spec.md §13.3).

use std::collections::HashMap;
use std::fs::OpenOptions;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use rand::RngCore;
use tokio::sync::oneshot;
use zeroize::Zeroizing;

use crate::auth::Account;
use crate::framing::{read_frame, write_frame};
use crate::launch::{self, Killer, Writer};
use crate::proto::control::{
    service_to_session, session_to_service, ServiceToSession, SessionChannel, SessionEnd, SessionInit, SessionInput,
    SessionToService,
};
use crate::wrds;

/// How long a starting session has to say it's ready.
const START_TIMEOUT: Duration = Duration::from_secs(20);

/// gdp-spec.md §12 codes a session start can fail with.
pub const OTHER_PROTOCOL_SESSION: u32 = 25;
pub const HOST_FULL: u32 = 31;
pub const SESSION_START_FAILED: u32 = 32;

/// gdp-spec.md §12 codes a session ends with, as shade reports it
/// (SessionEnding).
const SESSION_ENDED: u32 = 40;
const ENDED_BY_LOCAL_LOGIN: u32 = 41;
const TAKEN_OVER: u32 = 42;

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
    stdin: tokio::sync::Mutex<Option<Writer>>,
    killer: Killer,
    /// The Windows session it runs in (none under `ghostd serve`).
    windows_session: Option<u32>,
    /// When ghost-wrds signed the user in for this session: its connection,
    /// which keeps their Windows session connected. Dropping it disconnects
    /// that (it stays signed in).
    windows_connection: Mutex<Option<wrds::Held>>,
    /// Its process, for handing it handles: its Windows session's input
    /// devices (pass_input_devices).
    handle_target: Option<launch::HandleTarget>,
}

impl Session {
    /// Hands the session process the keyboard and mouse ghost-wrds made for
    /// its Windows session, which it sends the viewer's input through: the
    /// session then has a keyboard and mouse as an RDP one has, and Windows
    /// shows its pointer.
    async fn pass_input_devices(&self, devices: wrds::InputDevices) {
        if !devices.any() {
            return;
        }
        let Some(target) = &self.handle_target else {
            return;
        };
        let adopted = wrds::termservice_pid().and_then(|pid| {
            let copy = |h: u32| if h == 0 { Ok(0) } else { target.adopt(pid, h) };
            Ok(SessionInput { keyboard: copy(devices.keyboard)?, mouse: copy(devices.mouse)? })
        });
        let input = match adopted {
            Ok(input) => input,
            Err(e) => {
                tracing::warn!("session {}: cannot pass it its input devices: {e:#}", self.id);
                return;
            }
        };
        let msg = ServiceToSession { msg: Some(service_to_session::Msg::Input(input)) };
        if let Some(stdin) = self.stdin.lock().await.as_mut() {
            let _ = write_frame(stdin, &msg).await;
        }
    }

    /// Hands the session process each RDPDR channel ghost-wrds reports on
    /// `rdpdr` (wrds::Link::rdpdr), the one open now first: shade plays the
    /// RDP client's part in Windows' drive redirection, which shows the
    /// viewer's shared folders. Until the Link goes.
    fn follow_channels(self: &Arc<Self>, mut rdpdr: tokio::sync::watch::Receiver<Option<Arc<wrds::OwnedHandle>>>) {
        let session = Arc::downgrade(self);
        tokio::spawn(async move {
            loop {
                let handle = rdpdr.borrow_and_update().clone();
                let Some(s) = session.upgrade() else { return };
                if let Some(handle) = handle {
                    s.pass_channel("RDPDR", &handle).await;
                }
                drop(s);
                if rdpdr.changed().await.is_err() {
                    return;
                }
            }
        });
    }

    /// Gives shade a copy of `handle`, one of this process's.
    async fn pass_channel(&self, name: &str, handle: &wrds::OwnedHandle) {
        let Some(target) = &self.handle_target else {
            return;
        };
        let adopted = match target.adopt(std::process::id(), handle.value()) {
            Ok(h) => h,
            Err(e) => {
                tracing::warn!("session {}: cannot pass it channel {name}: {e:#}", self.id);
                return;
            }
        };
        tracing::info!("session {}: passing it channel {name}", self.id);
        let channel = SessionChannel { name: name.to_string(), handle: adopted };
        let msg = ServiceToSession { msg: Some(service_to_session::Msg::Channel(channel)) };
        if let Some(stdin) = self.stdin.lock().await.as_mut() {
            let _ = write_frame(stdin, &msg).await;
        }
    }

    pub fn alive(&self) -> bool {
        self.alive.load(Ordering::SeqCst)
    }

    /// Ends the session: its process closes the viewer with `code` (a
    /// gdp-spec.md §12 code) and exits, as it does when its channel
    /// closes, which this does too.
    async fn end(&self, code: u32, message: String) {
        let Some(mut stdin) = self.stdin.lock().await.take() else {
            return; // ending already
        };
        let end = ServiceToSession { msg: Some(service_to_session::Msg::End(SessionEnd { code, message })) };
        let _ = write_frame(&mut stdin, &end).await;
    }
}

/// What happened to a session, for Veil (gdp-spec.md §13.3). `uid` is the
/// account's RID, as in session tokens.
#[derive(Clone, Debug, PartialEq)]
pub enum HostEvent {
    SessionStarted { uid: u32, username: String, session_type: String, started_at_unix: i64 },
    LocalLoginTakeover { uid: u32, username: String },
    SessionEnded { uid: u32, username: String, reason: String },
    ViewerAttached { uid: u32, username: String },
    ViewerDetached { uid: u32, username: String },
}

/// One running session, for a snapshot of them all.
#[derive(Clone, Debug)]
pub struct RunningSession {
    pub uid: u32,
    pub username: String,
    pub session_type: String,
    pub started_at_unix: i64,
    pub viewer_attached: bool,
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
/// How long a Windows session TermService just created has to take a
/// process.
const SPAWN_TIMEOUT: Duration = Duration::from_secs(15);
/// How long Windows has to log out the user's session under another
/// protocol (log_out_other_protocol).
const LOG_OUT_TIMEOUT: Duration = Duration::from_secs(60);

/// Where sessions start.
pub enum LaunchMode {
    /// Beside this process, as its user (`ghostd serve`).
    Child,
    /// In each user's Windows session, as SYSTEM (the service; launch.rs);
    /// their logs go to `log_dir`.
    InSession { log_dir: PathBuf },
}

pub struct Config {
    pub session_exe: PathBuf,
    pub port_base: u16,
    pub port_count: u16,
    /// Extra arguments for every shade (-v, -g, -b ...).
    pub session_args: Vec<String>,
    pub mode: LaunchMode,
}

pub struct Sessions {
    config: Config,
    by_sid: Mutex<HashMap<String, Arc<Session>>>,
    /// One lock per account: two logins of one user never start two sessions.
    locks: Mutex<HashMap<String, Arc<tokio::sync::Mutex<()>>>>,
    events: tokio::sync::broadcast::Sender<HostEvent>,
}

pub fn now_unix() -> i64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0)
}

/// What ghost-wrds is asked to sign the account in with.
fn sign_in_request(account: &Account, credentials: &Credentials) -> wrds::ConnectRequest {
    let (user, domain) = crate::auth::split_name(&account.name);
    wrds::ConnectRequest {
        user,
        domain: domain.unwrap_or_default(),
        password: credentials.password.clone(),
        width: NEW_SESSION_SIZE.0,
        height: NEW_SESSION_SIZE.1,
        client_name: "ghost".into(),
        client_address: credentials.client_address.clone(),
    }
}

/// Signs the account in to Windows through ghost-wrds -- reconnects their
/// disconnected session, as a rule -- and returns once it has.
async fn sign_in(
    account: &Account,
    request: &wrds::ConnectRequest,
) -> anyhow::Result<(wrds::Link, u32, wrds::InputDevices)> {
    tracing::info!("{} has no connected Windows session here; asking TermService for one", account.name);
    let (link, session_id, devices) = wrds::sign_in(request).await?;
    tracing::info!("{} is signed in to Windows session {session_id}", account.name);
    Ok((link, session_id, devices))
}

/// Logs out the account's Windows session under another protocol -- the
/// console's, or an RDP or Horizon client's -- which GDP can't reconnect
/// (TermService would sign them in to a second session), and returns once
/// it's gone, for a new one to start. Only when `log_out_other`: the client
/// asked its user, the lobby having listed the session with other_protocol
/// (gdp-spec.md §4.6). Without it, OTHER_PROTOCOL_SESSION. The session
/// logged out, if there was one.
async fn log_out_other_protocol(account: &Account, log_out_other: bool) -> Result<Option<u32>, StartError> {
    let fail = |message: String| StartError { code: SESSION_START_FAILED, message };
    let Some(other) = launch::other_protocol_session(account) else {
        return Ok(None);
    };
    if !log_out_other {
        return Err(StartError {
            code: OTHER_PROTOCOL_SESSION,
            message: format!(
                "{}'s Windows session {} is open on {}; it can only be logged out",
                account.name, other.id, other.protocol
            ),
        });
    }
    tracing::info!(
        "{} agreed to log out Windows session {} on {} for a GDP session; logging it out",
        account.name,
        other.id,
        other.protocol
    );
    launch::log_off(other.id).map_err(|e| fail(format!("{e:#}")))?;
    let deadline = tokio::time::Instant::now() + LOG_OUT_TIMEOUT;
    while launch::session_exists(other.id) {
        if tokio::time::Instant::now() >= deadline {
            return Err(fail(format!(
                "Windows did not log out session {} within {}s",
                other.id,
                LOG_OUT_TIMEOUT.as_secs()
            )));
        }
        tokio::time::sleep(Duration::from_millis(100)).await;
    }
    tracing::info!("{}'s Windows session {} is logged out", account.name, other.id);
    Ok(Some(other.id))
}

fn random_hex(bytes: usize) -> String {
    let mut buf = vec![0u8; bytes];
    rand::rng().fill_bytes(&mut buf);
    buf.iter().map(|b| format!("{b:02x}")).collect()
}

impl Sessions {
    pub fn new(config: Config) -> Arc<Self> {
        Arc::new(Sessions {
            config,
            by_sid: Mutex::new(HashMap::new()),
            locks: Mutex::new(HashMap::new()),
            events: tokio::sync::broadcast::channel(256).0,
        })
    }

    /// Sessions starting and ending and viewers coming and going, from now on.
    pub fn subscribe(&self) -> tokio::sync::broadcast::Receiver<HostEvent> {
        self.events.subscribe()
    }

    /// Every session running now.
    pub fn snapshot(&self) -> Vec<RunningSession> {
        let map = self.by_sid.lock().unwrap();
        map.values()
            .filter(|s| s.alive())
            .map(|s| RunningSession {
                uid: s.account.rid,
                username: s.account.name.clone(),
                session_type: s.session_type.clone(),
                started_at_unix: s.started_at_unix,
                viewer_attached: s.viewer_attached.load(Ordering::SeqCst),
            })
            .collect()
    }

    fn emit(&self, event: HostEvent) {
        // No subscriber (no Veil) is no error.
        let _ = self.events.send(event);
    }

    /// Ends every session: closes their channels, which tells each process
    /// to close its viewer and clean up, waits up to `grace` for them, and
    /// kills whatever is still running then.
    pub async fn shutdown(&self, grace: Duration) {
        let all: Vec<Arc<Session>> = self.by_sid.lock().unwrap().values().cloned().collect();
        for s in &all {
            s.stdin.lock().await.take();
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

    /// The account's Windows session under another protocol (the console,
    /// RDP, Horizon), which starting their session logs out. None under
    /// `ghostd serve`, which streams its own Windows session as it is.
    pub fn other_protocol_session(&self, account: &Account) -> Option<launch::OtherProtocolSession> {
        match self.config.mode {
            LaunchMode::InSession { .. } => launch::other_protocol_session(account),
            LaunchMode::Child => None,
        }
    }

    fn lock_for(&self, sid: &str) -> Arc<tokio::sync::Mutex<()>> {
        self.locks.lock().unwrap().entry(sid.to_string()).or_default().clone()
    }

    /// The account's session: the running one whatever type was asked for
    /// (gdp-spec.md §4.6), or a new one -- signing them in to Windows with
    /// `credentials` first, if need be and they're given. Their session
    /// under another protocol, if any, is logged out first when
    /// `log_out_other`, and refused (OTHER_PROTOCOL_SESSION) when not.
    pub async fn ensure(
        self: &Arc<Self>,
        account: &Account,
        session_type: &str,
        credentials: Option<&Credentials>,
        log_out_other: bool,
    ) -> Result<Arc<Session>, StartError> {
        let lock = self.lock_for(&account.sid);
        let _held = lock.lock().await;
        if matches!(self.config.mode, LaunchMode::InSession { .. }) {
            if let Some(gone) = log_out_other_protocol(account, log_out_other).await? {
                // A shade still in it (one whose Windows session the
                // console or another client took, not yet ended) went with
                // it: let it be gone before starting another.
                let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
                while self.find(&account.sid).is_some_and(|s| s.windows_session == Some(gone))
                    && tokio::time::Instant::now() < deadline
                {
                    tokio::time::sleep(Duration::from_millis(100)).await;
                }
            }
        }
        if let Some(s) = self.find(&account.sid) {
            if s.session_type != session_type {
                tracing::info!(
                    "{} asked for {session_type:?}; reattaching to their {:?} session",
                    account.name,
                    s.session_type
                );
            }
            // Its Windows session disconnected (TermService restarted): reconnect
            // it, which has no display to capture otherwise.
            if let (Some(windows_session), Some(credentials)) = (s.windows_session, credentials) {
                if !launch::session_active(windows_session) {
                    let (link, reconnected, devices) =
                        sign_in(account, &sign_in_request(account, credentials)).await.map_err(|e| StartError {
                            code: SESSION_START_FAILED,
                            message: format!("{e:#}"),
                        })?;
                    let rdpdr = link.rdpdr();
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
                    launch::gdp_sessions::remember(windows_session);
                    // The new connection's devices: the old ones went with
                    // the old connection.
                    s.pass_input_devices(devices).await;
                    s.follow_channels(rdpdr);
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
        // While Windows is still signing the user in to the session this
        // starts in: how that ends.
        let mut signing_in = None;
        // Its keyboard and mouse, when ghost-wrds made them.
        let mut devices = wrds::InputDevices::default();
        // Its RDPDR channel, when ghost-wrds opens one.
        let mut rdpdr = None;
        let spawned = match &self.config.mode {
            LaunchMode::Child => launch::spawn_child(exe, args).map_err(|e| fail(e.to_string()))?,
            LaunchMode::InSession { log_dir } => {
                let log_path = log_dir.join(format!("session-{id}.log"));
                let open_log = || {
                    OpenOptions::new()
                        .create(true)
                        .append(true)
                        .open(&log_path)
                        .map_err(|e| fail(format!("cannot open {}: {e}", log_path.display())))
                };
                let label = |windows_session: u32| format!("Windows session {windows_session} for {}", account.name);
                // Sessions are ghost-wrds's: a disconnected one reconnected,
                // or a new one created, with the password the user signed in
                // with (one under another protocol is logged out by now).
                let Some(credentials) = credentials else {
                    return Err(fail(format!("signing {} in to Windows needs their password", account.name)));
                };
                let request = sign_in_request(account, credentials);
                let windows_session = if launch::has_session(account) {
                    // Their disconnected session, which TermService
                    // reconnects by way of a session it creates only
                    // to move the connection out of: only the one
                    // they're signed in to is worth starting in.
                    let (link, windows_session, made) =
                        sign_in(account, &request).await.map_err(|e| fail(format!("{e:#}")))?;
                    rdpdr = Some(link.rdpdr());
                    windows_connection = Some(link.hold(label(windows_session)));
                    devices = made;
                    windows_session
                } else {
                    // A new session: started in at once, so the
                    // viewer sees Windows's sign-in screens, as an
                    // RDP client would, and sized to it from the
                    // start.
                    tracing::info!("{} has no Windows session here; asking TermService for one", account.name);
                    let begun = wrds::begin_sign_in(&request).await.map_err(|e| fail(format!("{e:#}")))?;
                    let windows_session = begun.session_id;
                    devices = begun.devices;
                    rdpdr = Some(begun.link.rdpdr());
                    windows_connection = Some(if begun.signed_in {
                        begun.link.hold(label(windows_session))
                    } else {
                        let (tx, rx) = oneshot::channel();
                        signing_in = Some(rx);
                        begun.link.hold_signing_in(label(windows_session), Some(tx))
                    });
                    windows_session
                };
                // A session TermService just created may not take
                // a process for a moment.
                let deadline = tokio::time::Instant::now() + SPAWN_TIMEOUT;
                loop {
                    match launch::spawn_in_session(exe, args, windows_session, open_log()?) {
                        Ok(s) => break s,
                        Err(e) if tokio::time::Instant::now() < deadline => {
                            tracing::debug!("{e:#}; trying again");
                            tokio::time::sleep(Duration::from_millis(250)).await;
                        }
                        Err(e) => return Err(fail(e.to_string())),
                    }
                }
            }
        };
        let mut stdin = spawned.stdin;
        let mut stdout = spawned.stdout;
        let process = spawned.process;
        let killer = process.killer();
        let handle_target = process.handle_target();
        let pid = process.pid();

        let init = ServiceToSession {
            msg: Some(service_to_session::Msg::Init(SessionInit {
                session_secret: secret.to_vec(),
                port_base: self.config.port_base as u32,
                port_count: self.config.port_count as u32,
                session_type: session_type.to_string(),
                user_rid: account.rid,
                user_name: account.name.clone(),
            })),
        };
        let handshake = async {
            write_frame(&mut stdin, &init).await.map_err(|e| fail(format!("cannot reach shade: {e}")))?;
            tokio::time::timeout(START_TIMEOUT, read_frame::<SessionToService, _>(&mut stdout, 64 * 1024))
                .await
                .map_err(|_| fail("shade did not start in time".into()))?
                .map_err(|e| fail(format!("shade ended while starting ({e:?})")))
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
                return Err(fail("shade answered with something other than ready".into()));
            }
        };
        let Ok(port) = u16::try_from(ready.port) else {
            killer.kill();
            return Err(fail("shade reported a bad port".into()));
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
            stdin: tokio::sync::Mutex::new(Some(stdin)),
            killer,
            windows_session: matches!(self.config.mode, LaunchMode::InSession { .. }).then_some(spawned.windows_session),
            windows_connection: Mutex::new(windows_connection),
            handle_target,
        });
        self.by_sid.lock().unwrap().insert(account.sid.clone(), session.clone());
        self.emit(HostEvent::SessionStarted {
            uid: account.rid,
            username: account.name.clone(),
            session_type: session.session_type.clone(),
            started_at_unix: now,
        });
        tracing::info!(
            "started session {} for {} on port {} (pid {:?}, Windows session {})",
            session.id,
            account.name,
            port,
            pid,
            spawned.windows_session
        );

        session.pass_input_devices(devices).await;
        if let Some(rdpdr) = rdpdr {
            session.follow_channels(rdpdr);
        }
        // Remembered as GDP's, for after a restart of this service; one
        // still at Windows's sign-in screen once the user is signed in (it
        // has no logon time before).
        if session.windows_connection.lock().unwrap().is_some() && signing_in.is_none() {
            launch::gdp_sessions::remember(spawned.windows_session);
        }

        // Started at Windows's sign-in screen: end the session if Windows
        // doesn't sign the user in to it after all.
        if let Some(signing_in) = signing_in {
            let s = session.clone();
            let windows_session = spawned.windows_session;
            tokio::spawn(async move {
                let why = match tokio::time::timeout(wrds::SIGN_IN_TIMEOUT, signing_in).await {
                    Ok(Ok(Ok(id))) if id == windows_session => {
                        tracing::info!("session {}: {} is signed in to Windows session {id}", s.id, s.account.name);
                        launch::gdp_sessions::remember(id);
                        return;
                    }
                    Ok(Ok(Ok(id))) => format!(
                        "Windows signed {} in to session {id}, not session {windows_session}",
                        s.account.name
                    ),
                    Ok(Ok(Err(e))) => format!("{e:#}"),
                    // The connection was dropped: the session ended first.
                    Ok(Err(_)) => return,
                    Err(_) => format!(
                        "Windows did not sign {} in within {}s",
                        s.account.name,
                        wrds::SIGN_IN_TIMEOUT.as_secs()
                    ),
                };
                tracing::info!("session {}: {why}; ending it", s.id);
                s.end(SESSION_START_FAILED, why).await;
            });
        }

        // Follow the session until its process ends.
        let this = self.clone();
        let s = session.clone();
        tokio::spawn(async move {
            let mut logout = false;
            let mut ending = None;
            loop {
                match read_frame::<SessionToService, _>(&mut stdout, 64 * 1024).await {
                    Ok(SessionToService { msg: Some(session_to_service::Msg::Viewer(v)) }) => {
                        s.viewer_attached.store(v.attached, Ordering::SeqCst);
                        let (uid, username) = (s.account.rid, s.account.name.clone());
                        this.emit(if v.attached {
                            HostEvent::ViewerAttached { uid, username }
                        } else {
                            HostEvent::ViewerDetached { uid, username }
                        });
                        s.last_active_unix.store(now_unix(), Ordering::SeqCst);
                        tracing::info!(
                            "session {}: viewer {}",
                            s.id,
                            if v.attached { "attached" } else { "detached" }
                        );
                    }
                    Ok(SessionToService { msg: Some(session_to_service::Msg::Resize(r)) }) => {
                        // Only a Windows session ghost-wrds connected can be
                        // resized: `ghostd serve`'s own is its own size.
                        match s.windows_connection.lock().unwrap().as_ref() {
                            Some(held) => {
                                tracing::info!(
                                    "session {}: resizing to {}x{} at {}",
                                    s.id,
                                    r.width,
                                    r.height,
                                    match r.scale_percent {
                                        0 => "its scale".to_string(),
                                        p => format!("{p}%"),
                                    }
                                );
                                held.set_size(r.width, r.height, r.refresh_mhz / 1000, r.scale_percent);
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
                    Ok(SessionToService { msg: Some(session_to_service::Msg::Ending(e)) }) => ending = Some(e.code),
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
                    // Under `ghostd serve` it runs in this process's own
                    // Windows session, which isn't the viewer's to end.
                    None => tracing::info!("session {}: not logging off under ghostd serve", s.id),
                }
            }
            // Logged out, or under another protocol now: no longer GDP's.
            // Kept otherwise (this service stopping, shade failing): the
            // session is disconnected, for GDP to reconnect.
            if logout || matches!(ending, Some(ENDED_BY_LOCAL_LOGIN | TAKEN_OVER)) {
                if let Some(id) = s.windows_session {
                    launch::gdp_sessions::forget(id);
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
            for event in end_events(s.account.rid, &s.account.name, logout, ending, &format!("exit code {code:?}")) {
                this.emit(event);
            }
        });
        Ok(session)
    }
}

/// What Veil is told when a session ends: `logout` if the viewer asked
/// for it, `ending` the code shade said it closed its viewer with, if it
/// got to say, and `exited` how its process ended otherwise. A console
/// login is a LocalLoginTakeover and then the SessionEnded, as the Linux
/// ghostd reports it.
fn end_events(uid: u32, username: &str, logout: bool, ending: Option<u32>, exited: &str) -> Vec<HostEvent> {
    let mut events = Vec::new();
    if ending == Some(ENDED_BY_LOCAL_LOGIN) {
        events.push(HostEvent::LocalLoginTakeover { uid, username: username.to_string() });
    }
    let reason = match ending {
        _ if logout => "logged out".to_string(),
        Some(ENDED_BY_LOCAL_LOGIN) => "console login".to_string(),
        Some(TAKEN_OVER) => "taken over by another client".to_string(),
        Some(SESSION_ENDED) => "ended".to_string(),
        Some(c) => format!("ended with code {c}"),
        None => exited.to_string(),
    };
    events.push(HostEvent::SessionEnded { uid, username: username.to_string(), reason });
    events
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ended(reason: &str) -> HostEvent {
        HostEvent::SessionEnded { uid: 1001, username: "ann".into(), reason: reason.into() }
    }

    #[test]
    fn a_console_login_is_a_takeover_then_the_end() {
        assert_eq!(
            end_events(1001, "ann", false, Some(ENDED_BY_LOCAL_LOGIN), "exit code 0"),
            vec![HostEvent::LocalLoginTakeover { uid: 1001, username: "ann".into() }, ended("console login")]
        );
    }

    #[test]
    fn other_ends_are_only_the_end() {
        assert_eq!(end_events(1001, "ann", true, Some(SESSION_ENDED), "exit code 0"), vec![ended("logged out")]);
        assert_eq!(end_events(1001, "ann", false, Some(TAKEN_OVER), "x"), vec![ended("taken over by another client")]);
        assert_eq!(end_events(1001, "ann", false, Some(SESSION_ENDED), "x"), vec![ended("ended")]);
        assert_eq!(end_events(1001, "ann", false, Some(32), "x"), vec![ended("ended with code 32")]);
        // Killed before it could say.
        assert_eq!(end_events(1001, "ann", false, None, "exit code 1"), vec![ended("exit code 1")]);
    }
}
