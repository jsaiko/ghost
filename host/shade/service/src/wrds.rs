// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! ghost-wrds, the RDS protocol provider (../wrds): registering it with
//! TermService, and asking it for Windows sessions over its control pipe.
//!
//! Registered, it is the protocol behind a WinStation of its own, GDP-Tcp,
//! as Horizon's provider is behind VMware-RDS: TermService loads it at start
//! and hands it a listener. A connection on its pipe becomes a connection
//! to TermService, which signs the user in to a new session -- or
//! reconnects their disconnected one -- with no RDP client or console. The
//! pipe's format is in wrds/pipe_link.hpp.

use std::os::windows::io::AsRawHandle;
use std::path::PathBuf;
use std::ptr;
use std::time::Duration;

use anyhow::{anyhow, bail, Context, Result};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::windows::named_pipe::{ClientOptions, NamedPipeClient};
use tokio::sync::oneshot;
use windows_service::service::ServiceAccess;
use windows_service::service_manager::{ServiceManager, ServiceManagerAccess};
use windows_sys::Win32::Foundation::{ERROR_FILE_NOT_FOUND, ERROR_PIPE_BUSY, ERROR_SUCCESS};
use windows_sys::Win32::System::Pipes::GetNamedPipeServerProcessId;
use windows_sys::Win32::System::Registry::{
    RegCloseKey, RegCopyTreeW, RegCreateKeyExW, RegDeleteTreeW, RegOpenKeyExW, RegSetValueExW, HKEY,
    HKEY_LOCAL_MACHINE, KEY_ALL_ACCESS, KEY_READ, REG_DWORD, REG_OPTION_NON_VOLATILE, REG_SZ,
};
use zeroize::Zeroizing;

use crate::service;

/// The provider's class (wrds/protocol_manager.hpp has the same).
pub const CLSID: &str = "{6F32DA9C-4DDC-4811-8B39-3AEE4FF21341}";
pub const WINSTATION: &str = "GDP-Tcp";
const PIPE: &str = r"\\.\pipe\ghost-wrds";
const DLL: &str = "ghost-wrds.dll";

const WINSTATIONS_KEY: &str = r"SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations";
const SETTINGS_KEY: &str = r"SOFTWARE\ghost\wrds";

/// The provider's log directory: TermService runs as NetworkService, which
/// may write there; SYSTEM and Administrators have it all.
const LOG_DIR_SDDL: &str = "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1301bf;;;NS)";

/// The sessions' audio devices (../audio), installed beside the provider.
const AUDIO_DLL: &str = "ghost-audio.dll";
/// Its log directory: it loads into the session's programs (any user), the
/// audio engine (LocalService) and audiosrv, all of which write there.
const AUDIO_LOG_DIR_SDDL: &str =
    "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1301bf;;;BU)(A;OICI;0x1301bf;;;LS)(A;OICI;0x1301bf;;;NS)";

const MAX_FRAME: u32 = 64 * 1024;

// --- Registration ---

fn wide(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(std::iter::once(0)).collect()
}

struct Key(HKEY);

impl Drop for Key {
    fn drop(&mut self) {
        unsafe { RegCloseKey(self.0) };
    }
}

impl Key {
    fn open(path: &str, access: u32) -> Option<Key> {
        let mut key = ptr::null_mut();
        let path = wide(path);
        let err = unsafe { RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.as_ptr(), 0, access, &mut key) };
        (err == ERROR_SUCCESS).then_some(Key(key))
    }

    fn create(path: &str) -> Result<Key> {
        let mut key = ptr::null_mut();
        let path_w = wide(path);
        let err = unsafe {
            RegCreateKeyExW(
                HKEY_LOCAL_MACHINE,
                path_w.as_ptr(),
                0,
                ptr::null(),
                REG_OPTION_NON_VOLATILE,
                KEY_ALL_ACCESS,
                ptr::null(),
                &mut key,
                ptr::null_mut(),
            )
        };
        if err != ERROR_SUCCESS {
            bail!("cannot create HKLM\\{path} (error {err}); run this from an elevated prompt");
        }
        Ok(Key(key))
    }

    fn set_str(&self, name: &str, value: &str) -> Result<()> {
        let data = wide(value);
        let name_w = wide(name);
        let err = unsafe {
            RegSetValueExW(self.0, name_w.as_ptr(), 0, REG_SZ, data.as_ptr().cast(), (data.len() * 2) as u32)
        };
        if err != ERROR_SUCCESS {
            bail!("cannot set {name} (error {err})");
        }
        Ok(())
    }

    fn set_dword(&self, name: &str, value: u32) -> Result<()> {
        let name_w = wide(name);
        let err = unsafe { RegSetValueExW(self.0, name_w.as_ptr(), 0, REG_DWORD, (&value as *const u32).cast(), 4) };
        if err != ERROR_SUCCESS {
            bail!("cannot set {name} (error {err})");
        }
        Ok(())
    }
}

fn delete_tree(path: &str) -> Result<bool> {
    let path_w = wide(path);
    match unsafe { RegDeleteTreeW(HKEY_LOCAL_MACHINE, path_w.as_ptr()) } {
        ERROR_SUCCESS => Ok(true),
        ERROR_FILE_NOT_FOUND => Ok(false),
        err => bail!("cannot delete HKLM\\{path} (error {err})"),
    }
}

/// %ProgramData%\ghost\wrds: where the provider logs (wrds/wrds_log.cpp).
pub fn log_dir() -> PathBuf {
    service::state_dir().parent().map(|p| p.join("wrds")).unwrap_or_else(|| PathBuf::from(r"C:\ProgramData\ghost\wrds"))
}

/// %ProgramData%\ghost\audio: where ghost-audio.dll logs (audio/audio_log.cpp).
fn audio_log_dir() -> PathBuf {
    log_dir().with_file_name("audio")
}

pub fn is_registered() -> bool {
    Key::open(&format!(r"{WINSTATIONS_KEY}\{WINSTATION}"), KEY_READ).is_some()
}

/// Installs ghost-wrds.dll beside the service and registers it: its COM
/// class, and the GDP-Tcp WinStation, a copy of RDP-Tcp's settings with
/// the provider as its protocol. TermService loads it when it next starts.
/// `dll` names the DLL to install; by default it's the one beside this
/// program, or the one `ghostd install` already put in place.
pub fn install(dll_src: Option<PathBuf>) -> Result<()> {
    let dir = service::install_dir();
    let dll = dir.join(DLL);
    let src = match dll_src {
        Some(p) => p,
        None => [std::env::current_exe()?.with_file_name(DLL), dll.clone()]
            .into_iter()
            .find(|p| p.exists())
            .ok_or_else(|| anyhow!("{DLL} not found beside ghostd.exe or in {}: name it with --dll", dir.display()))?,
    };
    if !src.exists() {
        bail!("{} not found", src.display());
    }
    std::fs::create_dir_all(&dir).with_context(|| format!("creating {}", dir.display()))?;
    if src.canonicalize().ok() != dll.canonicalize().ok() {
        service::replace_file(&src, &dll)?;
    }
    println!("installed {}", dll.display());

    service::create_dir_with_acl(&log_dir(), LOG_DIR_SDDL)?;

    let server = Key::create(&format!(r"SOFTWARE\Classes\CLSID\{CLSID}\InprocServer32"))?;
    server.set_str("", &dll.to_string_lossy())?;
    server.set_str("ThreadingModel", "Free")?;
    Key::create(&format!(r"SOFTWARE\Classes\CLSID\{CLSID}"))?.set_str("", "ghost GDP protocol manager")?;

    // A fresh copy of RDP-Tcp each time, so the WinStation follows this
    // host's RDP settings (security, limits, policy) as Horizon's does.
    let target = format!(r"{WINSTATIONS_KEY}\{WINSTATION}");
    delete_tree(&target)?;
    let rdp = Key::open(&format!(r"{WINSTATIONS_KEY}\RDP-Tcp"), KEY_READ)
        .ok_or_else(|| anyhow!("this host has no RDP-Tcp WinStation to copy; is Remote Desktop enabled?"))?;
    let station = Key::create(&target)?;
    let err = unsafe { RegCopyTreeW(rdp.0, ptr::null(), station.0) };
    if err != ERROR_SUCCESS {
        bail!("cannot copy RDP-Tcp's settings (error {err})");
    }
    station.set_str("LoadableProtocol_Object", CLSID)?;
    station.set_str("Comment", "ghost GDP sessions (ghostd)")?;
    station.set_str("WdName", "GDP")?;
    station.set_str("WdPrefix", "GDP")?;
    // Never bound: TermService leaves the network to a loadable protocol
    // (Horizon's VMware-RDS names a port nothing listens on, too). Not
    // RDP's, so nothing could mistake the two.
    station.set_dword("PortNumber", 20491)?;
    station.set_dword("fEnableWinStation", 1)?;
    station.set_dword("fLogonDisabled", 0)?;
    // The provider passes credentials ghostd.exe has checked: sign in with
    // them rather than asking again.
    station.set_dword("fInheritAutoLogon", 1)?;
    station.set_dword("fPromptForPassword", 0)?;
    station.set_dword("MaxInstanceCount", u32::MAX)?;
    // The sessions' audio devices: ghost-audio.dll, as ghost-wrds answers
    // WTS_QUERY_AUDIOENUM_DLL; this is what the audio engine falls back on.
    station.set_str("AudioEnumeratorDll", &dir.join(AUDIO_DLL).to_string_lossy())?;
    println!("registered the {WINSTATION} WinStation (protocol {CLSID})");
    service::create_dir_with_acl(&audio_log_dir(), AUDIO_LOG_DIR_SDDL)?;

    // The provider's settings (wrds/config.hpp): kept across installs.
    Key::create(SETTINGS_KEY)?;

    println!();
    println!("TermService loads ghost-wrds when it next starts. Restarting it");
    println!("disconnects every RDP and Horizon session on this host (they stay");
    println!("signed in, and can reconnect), and stops the services that depend on it:");
    println!("    Restart-Service TermService -Force");
    println!("    Get-Service TermService -DependentServices | Where-Object StartType -eq Automatic | Start-Service");
    Ok(())
}

/// Unregisters the provider. TermService keeps it loaded until it restarts.
pub fn uninstall() -> Result<()> {
    let station = delete_tree(&format!(r"{WINSTATIONS_KEY}\{WINSTATION}"))?;
    let class = delete_tree(&format!(r"SOFTWARE\Classes\CLSID\{CLSID}"))?;
    if station || class {
        println!("unregistered the {WINSTATION} WinStation; TermService drops it when it next restarts");
    } else {
        println!("ghost-wrds is not registered");
    }
    Ok(())
}

// --- The control pipe ---

/// A session to ask TermService for.
pub struct ConnectRequest {
    pub user: String,
    /// Empty when `user` is a UPN.
    pub domain: String,
    pub password: Zeroizing<String>,
    pub width: u32,
    pub height: u32,
    pub client_name: String,
    pub client_address: String,
}

/// What the provider reports.
#[derive(Debug)]
pub enum Event {
    Trace(String),
    /// TermService created this session for the connection.
    SessionId(u32),
    /// The user is signed in, in this session: the new one, or an old
    /// disconnected one TermService reconnected instead.
    LoggedOn { session_id: u32, user: String, domain: String },
    Failed { hresult: u32, text: String },
    Disconnected,
    Closed,
    /// The session's keyboard and mouse (INPUT_DEVICES), right after
    /// SessionId.
    InputDevices(InputDevices),
    /// A static virtual channel TermService opened (VIRTUAL_CHANNEL): its
    /// name, and shade's end of it, a handle in TermService's process.
    VirtualChannel { name: String, handle: u32 },
}

/// The control handles of a session's keyboard and mouse, in TermService's
/// process (wrds/input_devices.hpp): input goes through them. 0 for none.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct InputDevices {
    pub keyboard: u32,
    pub mouse: u32,
}

impl InputDevices {
    pub fn any(&self) -> bool {
        self.keyboard != 0 || self.mouse != 0
    }
}

/// One connection to TermService through the provider, for as long as it's
/// open: dropping it disconnects the session (which stays signed in).
pub struct Link {
    pipe: NamedPipeClient,
    /// shade's end of the connection's latest RDPDR channel, as
    /// next_event sees it, whoever is reading.
    rdpdr: tokio::sync::watch::Sender<Option<u32>>,
}

fn put_str(body: &mut Vec<u8>, s: &str) {
    body.extend_from_slice(&(s.len() as u32).to_le_bytes());
    body.extend_from_slice(s.as_bytes());
}

/// TermService's process, which must be the pipe's server.
pub fn termservice_pid() -> Result<u32> {
    let manager = ServiceManager::local_computer(None::<&str>, ServiceManagerAccess::CONNECT)?;
    let service = manager.open_service("TermService", ServiceAccess::QUERY_STATUS)?;
    service.query_status()?.process_id.ok_or_else(|| anyhow!("TermService is not running"))
}

struct Fields<'a> {
    body: &'a [u8],
    pos: usize,
}

impl Fields<'_> {
    fn u32(&mut self) -> Result<u32> {
        let b = self.body.get(self.pos..self.pos + 4).ok_or_else(|| anyhow!("short frame from ghost-wrds"))?;
        self.pos += 4;
        Ok(u32::from_le_bytes(b.try_into().unwrap()))
    }

    fn str(&mut self) -> Result<String> {
        let len = self.u32()? as usize;
        let b = self.body.get(self.pos..self.pos + len).ok_or_else(|| anyhow!("short frame from ghost-wrds"))?;
        self.pos += len;
        Ok(String::from_utf8_lossy(b).into_owned())
    }
}

impl Link {
    /// Opens the pipe, makes sure TermService is at the other end, and asks
    /// for the session.
    pub async fn connect(request: &ConnectRequest) -> Result<Link> {
        let deadline = tokio::time::Instant::now() + Duration::from_secs(5);
        let pipe = loop {
            match ClientOptions::new().open(PIPE) {
                Ok(p) => break p,
                Err(e) if e.raw_os_error() == Some(ERROR_PIPE_BUSY as i32) && tokio::time::Instant::now() < deadline => {
                    tokio::time::sleep(Duration::from_millis(50)).await;
                }
                Err(e) if e.raw_os_error() == Some(ERROR_FILE_NOT_FOUND as i32) => {
                    bail!(
                        "ghost-wrds is not listening: `ghostd wrds install`, then restart TermService (see {})",
                        log_dir().join("wrds.log").display()
                    )
                }
                Err(e) => return Err(e).context("opening ghost-wrds's pipe"),
            }
        };

        // Anyone may create a pipe of this name before TermService does;
        // the password goes only to TermService's own.
        let mut server = 0u32;
        if unsafe { GetNamedPipeServerProcessId(pipe.as_raw_handle(), &mut server) } == 0 {
            bail!("cannot tell which process serves {PIPE}");
        }
        let expected = termservice_pid()?;
        if server != expected {
            bail!("{PIPE} is served by process {server}, not TermService ({expected}); refusing to use it");
        }

        let mut body = Zeroizing::new(vec![1u8]);
        put_str(&mut body, &request.user);
        put_str(&mut body, &request.domain);
        put_str(&mut body, &request.password);
        body.extend_from_slice(&request.width.to_le_bytes());
        body.extend_from_slice(&request.height.to_le_bytes());
        put_str(&mut body, &request.client_name);
        put_str(&mut body, &request.client_address);
        let mut link = Link { pipe, rdpdr: tokio::sync::watch::channel(None).0 };
        link.send(&body).await?;
        Ok(link)
    }

    async fn send(&mut self, body: &[u8]) -> Result<()> {
        let mut frame = Zeroizing::new(Vec::with_capacity(4 + body.len()));
        frame.extend_from_slice(&(body.len() as u32).to_le_bytes());
        frame.extend_from_slice(body);
        self.pipe.write_all(&frame).await.context("writing to ghost-wrds")?;
        Ok(())
    }

    /// The next event, or None when the provider has closed the pipe.
    pub async fn next_event(&mut self) -> Result<Option<Event>> {
        let mut len = [0u8; 4];
        match self.pipe.read_exact(&mut len).await {
            Ok(_) => {}
            Err(e) if e.kind() == std::io::ErrorKind::UnexpectedEof || e.kind() == std::io::ErrorKind::BrokenPipe => {
                return Ok(None)
            }
            Err(e) => return Err(e).context("reading from ghost-wrds"),
        }
        let len = u32::from_le_bytes(len);
        if len == 0 || len > MAX_FRAME {
            bail!("bad frame length {len} from ghost-wrds");
        }
        let mut body = vec![0u8; len as usize];
        self.pipe.read_exact(&mut body).await.context("reading from ghost-wrds")?;
        let mut f = Fields { body: &body, pos: 1 };
        Ok(Some(match body[0] {
            101 => Event::Trace(f.str()?),
            102 => Event::SessionId(f.u32()?),
            103 => Event::LoggedOn { session_id: f.u32()?, user: f.str()?, domain: f.str()? },
            104 => Event::Failed { hresult: f.u32()?, text: f.str()? },
            105 => Event::Disconnected,
            106 => Event::Closed,
            107 => Event::InputDevices(InputDevices { keyboard: f.u32()?, mouse: f.u32()? }),
            108 => {
                let (name, handle) = (f.str()?, f.u32()?);
                if name.eq_ignore_ascii_case("RDPDR") {
                    self.rdpdr.send_replace(Some(handle));
                }
                Event::VirtualChannel { name, handle }
            }
            t => Event::Trace(format!("(unknown event type {t})")),
        }))
    }

    /// shade's end of the connection's RDPDR channel (a handle in
    /// TermService's process, valid while the connection is open), now and
    /// as it changes; closed when the Link goes.
    pub fn rdpdr(&self) -> tokio::sync::watch::Receiver<Option<u32>> {
        self.rdpdr.subscribe()
    }

    /// Asks TermService to disconnect the session; Closed follows.
    pub async fn disconnect(&mut self) -> Result<()> {
        self.send(&[2u8]).await
    }

    /// The size and DPI scale (percent; 0 keeps it) the session should be:
    /// ghost-idd takes them now, or when it loads; another display driver
    /// ignores them.
    pub async fn set_size(&mut self, width: u32, height: u32, refresh_hz: u32, scale_percent: u32) -> Result<()> {
        let mut body = vec![3u8];
        body.extend_from_slice(&width.to_le_bytes());
        body.extend_from_slice(&height.to_le_bytes());
        body.extend_from_slice(&refresh_hz.to_le_bytes());
        body.extend_from_slice(&scale_percent.to_le_bytes());
        self.send(&body).await
    }

    /// Keeps the connection open, following it, until the Held is dropped
    /// (which disconnects the session) or TermService closes it.
    pub fn hold(self, label: String) -> Held {
        self.hold_signing_in(label, None)
    }

    /// As hold, for a connection whose user Windows is still signing in
    /// (begin_sign_in): `signed_in` gets the session they're signed in to,
    /// or why they won't be.
    pub fn hold_signing_in(mut self, label: String, signed_in: Option<oneshot::Sender<Result<u32>>>) -> Held {
        let (commands, mut received) = tokio::sync::mpsc::unbounded_channel::<Command>();
        tokio::spawn(async move {
            let mut signed_in = signed_in;
            let mut report = |outcome: Result<u32>| {
                if let Some(tx) = signed_in.take() {
                    let _ = tx.send(outcome);
                }
            };
            loop {
                tokio::select! {
                    event = self.next_event() => match event {
                        Ok(Some(Event::Trace(text))) => tracing::debug!("{label}: {text}"),
                        Ok(Some(Event::LoggedOn { session_id, .. })) => report(Ok(session_id)),
                        // Reconnecting someone after all, TermService moves
                        // the connection to their old session: only Closed
                        // is the end (as in sign_in).
                        Ok(Some(Event::Disconnected)) => tracing::info!("{label}: TermService disconnected the session"),
                        Ok(Some(Event::Failed { hresult, text })) => {
                            tracing::info!("{label}: failed: 0x{hresult:08x} {text}");
                            report(Err(anyhow!("Windows refused the session: {text} (0x{hresult:08x})")));
                        }
                        Ok(Some(Event::Closed)) | Ok(None) => {
                            tracing::info!("{label}: TermService closed the connection");
                            report(Err(anyhow!("Windows closed the connection before signing the user in")));
                            break;
                        }
                        Ok(Some(Event::SessionId(_) | Event::InputDevices(_) | Event::VirtualChannel { .. })) => {}
                        Err(e) => {
                            tracing::info!("{label}: {e:#}");
                            report(Err(e));
                            break;
                        }
                    },
                    command = received.recv() => match command {
                        Some(Command::Size { width, height, refresh_hz, scale_percent }) => {
                            if let Err(e) = self.set_size(width, height, refresh_hz, scale_percent).await {
                                tracing::info!("{label}: {e:#}");
                                break;
                            }
                        }
                        // The Held is gone. Closing the pipe would do too;
                        // this says so.
                        None => {
                            let _ = self.disconnect().await;
                            break;
                        }
                    }
                }
            }
        });
        Held { commands }
    }
}

enum Command {
    Size { width: u32, height: u32, refresh_hz: u32, scale_percent: u32 },
}

/// A connection Link::hold follows; dropping it disconnects the session.
pub struct Held {
    commands: tokio::sync::mpsc::UnboundedSender<Command>,
}

impl Held {
    /// Asks for the session at this size and scale (Link::set_size).
    pub fn set_size(&self, width: u32, height: u32, refresh_hz: u32, scale_percent: u32) {
        let _ = self.commands.send(Command::Size { width, height, refresh_hz, scale_percent });
    }
}

/// How long TermService has to sign a user in: a first sign-in creates
/// their profile, which takes a while.
pub const SIGN_IN_TIMEOUT: Duration = Duration::from_secs(180);

/// Asks TermService, through the provider, to sign the user in: to a new
/// Windows session, or their disconnected one. The connection, which keeps
/// the session connected for as long as it's open, the session's id, and
/// its input devices.
pub async fn sign_in(request: &ConnectRequest) -> Result<(Link, u32, InputDevices)> {
    let mut link = Link::connect(request).await?;
    let mut devices = InputDevices::default();
    let wait = async {
        loop {
            match link.next_event().await? {
                Some(Event::LoggedOn { session_id, .. }) => return Ok(session_id),
                Some(Event::Trace(text)) => tracing::debug!("signing in {}: {text}", request.user),
                Some(Event::SessionId(id)) => tracing::info!("signing in {}: TermService created session {id}", request.user),
                Some(Event::InputDevices(d)) => devices = d,
                Some(Event::VirtualChannel { .. }) => {}
                // Before sign-in, a failure is the end: Windows refused (a
                // logon error ghost-wrds passed on, "access is denied" and
                // the like). Dropping the link disconnects what's left.
                Some(Event::Failed { hresult, text }) => {
                    bail!("Windows refused the session: {text} (0x{hresult:08x})")
                }
                // Reconnecting someone, TermService signs them in to a new
                // session, disconnects the connection from it and moves it
                // to their old one: only Closed is the end.
                Some(Event::Disconnected) => {}
                Some(Event::Closed) | None => {
                    bail!("Windows closed the connection before signing {} in", request.user)
                }
            }
        }
    };
    let session_id = tokio::time::timeout(SIGN_IN_TIMEOUT, wait)
        .await
        .map_err(|_| anyhow!("Windows did not sign {} in within {}s", request.user, SIGN_IN_TIMEOUT.as_secs()))??;
    Ok((link, session_id, devices))
}

/// How long TermService has to create the session a sign-in starts with.
const SESSION_TIMEOUT: Duration = Duration::from_secs(30);
/// How long after that ghost-wrds has to make its keyboard and mouse.
const DEVICES_TIMEOUT: Duration = Duration::from_secs(15);

/// Where begin_sign_in got to.
pub struct Begun {
    pub link: Link,
    /// The session TermService created for the connection.
    pub session_id: u32,
    /// Whether the user is signed in to it already.
    pub signed_in: bool,
    /// Its keyboard and mouse.
    pub devices: InputDevices,
}

/// Asks TermService, through the provider, to sign the user in, as sign_in
/// does, but returns as soon as it has created a session for them, and
/// ghost-wrds its keyboard and mouse: while Windows shows its sign-in
/// screen there, before the user is signed in. hold_signing_in follows the
/// rest. For a user with no disconnected session: reconnecting one,
/// TermService creates a session only to move the connection out of it.
pub async fn begin_sign_in(request: &ConnectRequest) -> Result<Begun> {
    let mut link = Link::connect(request).await?;
    let mut created = None;
    let mut devices = InputDevices::default();
    let wait = async {
        loop {
            match link.next_event().await? {
                Some(Event::SessionId(id)) => {
                    tracing::info!("signing in {}: TermService created session {id}", request.user);
                    created = Some(id);
                }
                // GetInputHandles, right after NotifySessionId.
                Some(Event::InputDevices(d)) => {
                    devices = d;
                    if let Some(id) = created {
                        return Ok((id, false));
                    }
                }
                Some(Event::VirtualChannel { .. }) => {}
                Some(Event::LoggedOn { session_id, .. }) => return Ok((session_id, true)),
                Some(Event::Trace(text)) => tracing::debug!("signing in {}: {text}", request.user),
                Some(Event::Failed { hresult, text }) => {
                    bail!("Windows refused the session: {text} (0x{hresult:08x})")
                }
                Some(Event::Disconnected) => {}
                Some(Event::Closed) | None => {
                    bail!("Windows closed the connection before creating a session for {}", request.user)
                }
            }
        }
    };
    let deadline = SESSION_TIMEOUT + DEVICES_TIMEOUT;
    let outcome = tokio::time::timeout(deadline, wait).await;
    let (session_id, signed_in) = match outcome {
        Ok(result) => result?,
        // A session, but no word of its devices: an older ghost-wrds.
        Err(_) if created.is_some() => (created.unwrap(), false),
        Err(_) => bail!("Windows did not create a session for {} within {}s", request.user, deadline.as_secs()),
    };
    Ok(Begun { link, session_id, signed_in, devices })
}

// --- ghostd wrds test ---

/// Reads a password from the console without echoing it.
fn prompt_password(prompt: &str) -> Result<Zeroizing<String>> {
    use windows_sys::Win32::System::Console::{
        GetConsoleMode, GetStdHandle, SetConsoleMode, ENABLE_ECHO_INPUT, STD_INPUT_HANDLE,
    };
    eprint!("{prompt}");
    let input = unsafe { GetStdHandle(STD_INPUT_HANDLE) };
    let mut mode = 0;
    let console = unsafe { GetConsoleMode(input, &mut mode) } != 0;
    if console {
        unsafe { SetConsoleMode(input, mode & !ENABLE_ECHO_INPUT) };
    }
    let mut line = Zeroizing::new(String::new());
    let read = std::io::stdin().read_line(&mut line);
    if console {
        unsafe { SetConsoleMode(input, mode) };
        eprintln!();
    }
    read.context("reading the password")?;
    let trimmed = Zeroizing::new(line.trim_end_matches(['\r', '\n']).to_string());
    Ok(trimmed)
}

/// Asks TermService, through the provider, for `name`'s session, and
/// reports what happens until Ctrl+C (which disconnects it) or TermService
/// closes the connection. The password comes from SHADE_WRDS_PASSWORD, or
/// the console.
pub async fn test(name: &str, width: u32, height: u32) -> Result<()> {
    let password = match std::env::var("SHADE_WRDS_PASSWORD") {
        Ok(p) => Zeroizing::new(p),
        Err(_) => prompt_password(&format!("password for {name}: "))?,
    };
    let checked = {
        let name = name.to_string();
        let password = password.clone();
        tokio::task::spawn_blocking(move || crate::auth::check_password(&name, &password)).await?
    };
    let Some(account) = checked else {
        bail!("Windows refused that name and password");
    };
    let (user, domain) = crate::auth::split_name(name);
    println!("signed in as {} ({}); asking TermService for a session...", account.name, account.sid);

    let request = ConnectRequest {
        user,
        domain: domain.unwrap_or_default(),
        password,
        width,
        height,
        client_name: "ghostd-wrds-test".into(),
        client_address: "127.0.0.1".into(),
    };
    let mut link = Link::connect(&request).await?;
    drop(request);

    let mut disconnecting = false;
    loop {
        tokio::select! {
            event = link.next_event() => match event? {
                None => {
                    println!("ghost-wrds closed the pipe");
                    break;
                }
                Some(Event::Trace(text)) => println!("  {text}"),
                Some(Event::SessionId(id)) => println!("TermService created session {id}"),
                Some(Event::LoggedOn { session_id, user, domain }) => {
                    println!("{domain}\\{user} is signed in, in session {session_id} (see `qwinsta`); Ctrl+C disconnects it");
                }
                Some(Event::Failed { hresult, text }) => println!("failed: 0x{hresult:08x} {text}"),
                Some(Event::Disconnected) => println!("TermService disconnected the session"),
                Some(Event::InputDevices(d)) => println!("the session's keyboard and mouse: {d:?}"),
                Some(Event::VirtualChannel { name, handle }) => println!("TermService opened channel {name} (handle {handle:#x})"),
                Some(Event::Closed) => {
                    println!("TermService closed the connection");
                    break;
                }
            },
            _ = tokio::signal::ctrl_c(), if !disconnecting => {
                println!("disconnecting...");
                disconnecting = true;
                link.disconnect().await?;
            }
        }
    }
    Ok(())
}
