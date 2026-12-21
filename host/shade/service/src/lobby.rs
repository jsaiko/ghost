// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! The lobby (gdp-spec.md §4): one connection, one stream, a strict
//! exchange. LobbyHello, a password round, SessionList, SessionOpen, and a
//! Redirect to the user's session -- or a LobbyError and the same close code.
//!
//! On a host joined to Veil the same exchange also runs on login streams
//! Veil opens over the host channel (broker.rs, gdp-spec.md §13.4), with
//! Veil in the client's place.

use std::net::IpAddr;
use std::sync::atomic::Ordering;
use std::sync::Arc;
use std::time::Duration;

use preauth::{Offense, Penalties, StartupSlot};
use quinn::{Connection, RecvStream, SendStream, VarInt};
use zeroize::Zeroizing;

use crate::auth::{self, Account};
use crate::framing::{read_frame, write_frame, FrameError, MAX_FRAME, MAX_PRE_AUTH_FRAME};
use crate::proto::broker::LoginStreamOpen;
use crate::proto::lobby::{
    lobby_envelope::Msg, AuthChallenge, AuthMethod, LobbyEnvelope, LobbyError, LobbyErrorCode, Redirect,
    SessionInfo, SessionList, SessionType,
};
use crate::sessions::{now_unix, Credentials, Sessions};
use crate::token;

/// §4.4: authentication must finish this long after the connection arrives.
const AUTH_DEADLINE: Duration = Duration::from_secs(120);
/// A failed password costs the client this long, which slows guessing down.
const FAILURE_DELAY: Duration = Duration::from_secs(2);

/// The one session type this host offers: the Windows desktop.
pub const DESKTOP_TYPE: &str = "desktop";
pub const DESKTOP_NAME: &str = "Windows desktop";

pub struct Lobby {
    pub sessions: Arc<Sessions>,
    /// Under `ghostd serve`, sessions start as this process's own user:
    /// nobody else can be served. The service serves everyone.
    pub only_account: Option<Account>,
    /// sshd's PerSourcePenalties (preauth): what a source address earns by
    /// failing or abandoning a login, and whether it is refused for it.
    pub penalties: Penalties,
}

/// Why the exchange ended early: the code to send and close with.
struct Fail {
    code: LobbyErrorCode,
    message: String,
    /// Before authentication a malformed or oversized frame ends the
    /// connection with no LobbyError (§4.4).
    send_message: bool,
    /// What it earns the source address, if anything (sshd's keywords).
    offense: Option<Offense>,
}

impl Fail {
    fn new(code: LobbyErrorCode, message: impl Into<String>) -> Self {
        Fail { code, message: message.into(), send_message: true, offense: None }
    }
    fn silent(code: LobbyErrorCode) -> Self {
        Fail { code, message: String::new(), send_message: false, offense: None }
    }
    fn offense(mut self, offense: Offense) -> Self {
        self.offense = Some(offense);
        self
    }
}

fn frame_fail(e: FrameError) -> Fail {
    match e {
        FrameError::Closed => Fail::silent(LobbyErrorCode::LobbyErrorUnspecified),
        FrameError::TooLarge => Fail::silent(LobbyErrorCode::LobbyErrorFrameTooLarge),
        FrameError::Malformed => Fail::silent(LobbyErrorCode::LobbyErrorMalformedFrame),
    }
}

async fn send(stream: &mut SendStream, msg: Msg) -> Result<(), Fail> {
    write_frame(stream, &LobbyEnvelope { msg: Some(msg) })
        .await
        .map_err(|_| Fail::silent(LobbyErrorCode::LobbyErrorUnspecified))
}

async fn recv(stream: &mut RecvStream, max: usize) -> Result<Msg, Fail> {
    let env: LobbyEnvelope = read_frame(stream, max).await.map_err(frame_fail)?;
    env.msg.ok_or_else(|| Fail::silent(LobbyErrorCode::LobbyErrorMalformedFrame))
}

impl Lobby {
    /// A direct connection. `slot` is its MaxStartups place, held until
    /// authentication is decided.
    pub async fn serve(self: Arc<Self>, conn: Connection, slot: StartupSlot) {
        let peer = gdpnet::canonical(conn.remote_address());
        let (mut tx, mut rx) = match conn.accept_bi().await {
            Ok(streams) => streams,
            Err(_) => return,
        };
        let result = self.exchange(&mut tx, &mut rx, &peer.to_string(), peer.ip(), Some(slot)).await;
        let code = match result {
            Ok(()) => 0u32,
            Err(fail) => {
                if let Some(offense) = fail.offense {
                    self.penalties.penalise(peer.ip(), offense);
                }
                if fail.send_message {
                    let _ = send(
                        &mut tx,
                        Msg::Error(LobbyError { code: fail.code as i32, message: fail.message.clone() }),
                    )
                    .await;
                }
                if !fail.message.is_empty() {
                    tracing::info!("{peer}: {:?}: {}", fail.code, fail.message);
                }
                fail.code as u32
            }
        };
        // Let the last frame reach the client before the close (§4.2).
        let _ = tx.finish();
        let _ = tokio::time::timeout(Duration::from_secs(2), tx.stopped()).await;
        conn.close(VarInt::from_u32(code), b"");
    }

    /// One login Veil relays (§13.4): a LoginStreamOpen naming the client,
    /// then the exchange above on this stream. Where a direct connection
    /// would close with no LobbyError, the stream is reset with that code
    /// instead, and the host channel stays up.
    pub async fn serve_login_stream(self: Arc<Self>, mut tx: SendStream, mut rx: RecvStream) {
        let opened = tokio::time::timeout(AUTH_DEADLINE, read_frame::<LoginStreamOpen, _>(&mut rx, MAX_PRE_AUTH_FRAME))
            .await
            .map_err(|_| Fail::silent(LobbyErrorCode::LobbyErrorAuthFailed))
            .and_then(|r| r.map_err(frame_fail));
        let open = match opened {
            Ok(open) => open,
            Err(fail) => {
                let _ = tx.reset(VarInt::from_u32(fail.code as u32));
                return;
            }
        };
        // Believed only because it comes over the authenticated host channel.
        let Ok(ip) = open.forwarded_for.parse::<IpAddr>() else {
            tracing::warn!("Veil sent an unparsable client address {:?}", open.forwarded_for);
            let _ = tx.reset(VarInt::from_u32(LobbyErrorCode::LobbyErrorMalformedFrame as u32));
            return;
        };
        let client_ip = ip.to_canonical();
        let peer = format!("{client_ip} via Veil");
        // Penalties go by the client's address as Veil reports it, never
        // Veil's own, which would lock out everyone behind it.
        if self.penalties.refuses(client_ip) {
            tracing::info!("{peer}: refusing a penalised source");
            let _ = send(
                &mut tx,
                Msg::Error(LobbyError {
                    code: LobbyErrorCode::LobbyErrorAuthFailed as i32,
                    message: "too many failed logins from your address; try again later".into(),
                }),
            )
            .await;
            let _ = tx.finish();
            return;
        }
        match self.exchange(&mut tx, &mut rx, &peer, client_ip, None).await {
            Ok(()) => {
                let _ = tx.finish();
            }
            Err(fail) => {
                if let Some(offense) = fail.offense {
                    self.penalties.penalise(client_ip, offense);
                }
                if !fail.message.is_empty() {
                    tracing::info!("{peer}: {:?}: {}", fail.code, fail.message);
                }
                if fail.send_message {
                    let _ = send(&mut tx, Msg::Error(LobbyError { code: fail.code as i32, message: fail.message }))
                        .await;
                    let _ = tx.finish();
                } else {
                    let _ = tx.reset(VarInt::from_u32(fail.code as u32));
                }
            }
        }
        let _ = tokio::time::timeout(Duration::from_secs(2), tx.stopped()).await;
    }

    async fn exchange(
        &self,
        tx: &mut SendStream,
        rx: &mut RecvStream,
        peer: &str,
        client_ip: IpAddr,
        slot: Option<StartupSlot>,
    ) -> Result<(), Fail> {
        let authenticated = tokio::time::timeout(AUTH_DEADLINE, self.authenticate(tx, rx, peer))
            .await
            .map_err(|_| Fail::silent(LobbyErrorCode::LobbyErrorAuthFailed).offense(Offense::GraceExceeded));
        // Decided, either way: no longer an unauthenticated connection.
        drop(slot);
        let (account, password) = authenticated??;

        if let Some(only) = &self.only_account {
            if only.sid != account.sid {
                return Err(Fail::new(
                    LobbyErrorCode::LobbyErrorSessionStartFailed,
                    format!(
                        "this host serves only {} until ghostd is installed as a service",
                        only.name
                    ),
                ));
            }
        }

        // §4.6: the user's session, if running, and what can be started.
        // Their Windows session under another protocol (the console, RDP,
        // Horizon) can only be logged out for a new one, which SessionOpen
        // does if they agree: listed as such, for the client to ask them.
        let sessions = match self.sessions.other_protocol_session(&account) {
            Some(other) => {
                tracing::info!(
                    "{peer}: {}'s Windows session {} is open on {}; offering to log it out",
                    account.name,
                    other.id,
                    other.protocol
                );
                vec![SessionInfo {
                    session_id: format!("windows-{}", other.id),
                    started_at_unix: other.logon_unix,
                    last_active_unix: other.logon_unix,
                    session_type: DESKTOP_TYPE.into(),
                    viewer_attached: false,
                    other_protocol: other.protocol.into(),
                }]
            }
            None => self
                .sessions
                .find(&account.sid)
                .iter()
                .map(|s| SessionInfo {
                    session_id: s.id.clone(),
                    started_at_unix: s.started_at_unix,
                    last_active_unix: s.last_active_unix.load(Ordering::SeqCst),
                    session_type: s.session_type.clone(),
                    viewer_attached: s.viewer_attached.load(Ordering::SeqCst),
                    other_protocol: String::new(),
                })
                .collect(),
        };
        let list = SessionList {
            sessions,
            available_types: vec![SessionType { id: DESKTOP_TYPE.into(), name: DESKTOP_NAME.into() }],
            default_type: DESKTOP_TYPE.into(),
        };
        send(tx, Msg::SessionList(list)).await?;

        let open = match recv(rx, MAX_FRAME).await? {
            Msg::SessionOpen(open) => open,
            _ => return Err(Fail::silent(LobbyErrorCode::LobbyErrorMalformedFrame)),
        };
        let session_type = match open.session_type.as_str() {
            "" | DESKTOP_TYPE => DESKTOP_TYPE.to_string(),
            other => {
                return Err(Fail::new(
                    LobbyErrorCode::LobbyErrorUnknownSessionType,
                    format!("unknown session type {other:?}"),
                ))
            }
        };

        // The password stays only until the session is up: signing the
        // user in to Windows, if they have no session there, takes it.
        let credentials = Credentials { password, client_address: client_ip.to_string() };
        let started = self.sessions.ensure(&account, &session_type, Some(&credentials), open.log_out_other).await;
        drop(credentials);
        let session = started.map_err(|e| {
            let code = match e.code {
                crate::sessions::HOST_FULL => LobbyErrorCode::LobbyErrorHostFull,
                crate::sessions::OTHER_PROTOCOL_SESSION => LobbyErrorCode::LobbyErrorOtherProtocolSession,
                _ => LobbyErrorCode::LobbyErrorSessionStartFailed,
            };
            Fail::new(code, e.message)
        })?;

        // §4.7, §4.8.
        let expiry = now_unix() + token::TOKEN_LIFETIME_SECS;
        let redirect = Redirect {
            host: String::new(),
            port: session.port as u32,
            token: token::mint(&session.secret, account.rid, expiry),
            expiry_unix: expiry,
            cert_sha256: session.cert_sha256.clone(),
        };
        session.last_active_unix.store(now_unix(), Ordering::SeqCst);
        send(tx, Msg::Redirect(redirect)).await?;
        tracing::info!("{peer}: {} redirected to session {} on port {}", account.name, session.id, session.port);
        Ok(())
    }

    /// §4.3-§4.5: LobbyHello, then one password prompt. The account, and
    /// the password that signed it in.
    async fn authenticate(
        &self,
        tx: &mut SendStream,
        rx: &mut RecvStream,
        peer: &str,
    ) -> Result<(Account, Zeroizing<String>), Fail> {
        // Until a password has come, an end is sshd's "noauth"; a wrong one
        // is "authfail". An out-of-date client is no offense.
        let hello = match recv(rx, MAX_PRE_AUTH_FRAME).await.map_err(|f| f.offense(Offense::NoAuth))? {
            Msg::Hello(h) => h,
            _ => return Err(Fail::silent(LobbyErrorCode::LobbyErrorMalformedFrame).offense(Offense::NoAuth)),
        };
        if hello.protocol_version != gdp_wire_version() {
            return Err(Fail::new(
                LobbyErrorCode::LobbyErrorVersionMismatch,
                format!("protocol version {} is not supported", hello.protocol_version),
            ));
        }
        tracing::info!("{peer}: login for {:?} ({})", hello.username, hello.client_id);
        if hello.auth_method != AuthMethod::Password as i32 {
            return Err(Fail::new(LobbyErrorCode::LobbyErrorAuthFailed, "authentication failed").offense(Offense::NoAuth));
        }

        send(tx, Msg::AuthChallenge(AuthChallenge { prompt: "Password: ".into(), echo_input: false }))
            .await
            .map_err(|f| f.offense(Offense::NoAuth))?;
        let password = match recv(rx, MAX_PRE_AUTH_FRAME).await.map_err(|f| f.offense(Offense::NoAuth))? {
            Msg::AuthResponse(r) => Zeroizing::new(r.response),
            _ => return Err(Fail::silent(LobbyErrorCode::LobbyErrorMalformedFrame).offense(Offense::NoAuth)),
        };

        let name = hello.username.clone();
        let checked = password.clone();
        let account = tokio::task::spawn_blocking(move || auth::check_password(&name, &checked))
            .await
            .ok()
            .flatten();
        match account {
            Some(a) => {
                tracing::info!("{peer}: {} signed in ({})", a.name, a.sid);
                Ok((a, password))
            }
            None => {
                tokio::time::sleep(FAILURE_DELAY).await;
                Err(Fail::new(LobbyErrorCode::LobbyErrorAuthFailed, "authentication failed").offense(Offense::AuthFail))
            }
        }
    }
}

/// gdp-spec.md §4.3: LobbyHello.protocol_version.
fn gdp_wire_version() -> u32 {
    1
}
