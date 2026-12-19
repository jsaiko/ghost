// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! Starting shade. As a plain child of this process (`ghostd
//! serve`, for development), or -- as the service, running as LocalSystem
//! -- inside the user's Windows session, as SYSTEM, the way Horizon's
//! Blast worker runs: this service's own token moved to that session. So
//! it can follow the session's input desktop -- Winlogon's while the user
//! signs in, the lock screen or UAC is up, which is SYSTEM's alone -- and
//! show and drive all of it, from before the user is signed in. Which
//! user the session is for, shade is told (SessionInit).
//!
//! Either way the session's channel is its stdin and stdout, and its
//! stderr goes where its logs should.

use std::ffi::c_void;
use std::fs::File;
use std::os::windows::io::{FromRawHandle, IntoRawHandle};
use std::path::Path;
use std::process::Stdio;
use std::ptr;

use anyhow::{anyhow, bail, Result};
use tokio::io::{AsyncRead, AsyncWrite};
use windows_sys::Win32::Foundation::{
    CloseHandle, DuplicateHandle, GetLastError, SetHandleInformation, DUPLICATE_SAME_ACCESS, HANDLE,
    HANDLE_FLAG_INHERIT, WAIT_OBJECT_0,
};
use windows_sys::Win32::Security::{
    DuplicateTokenEx, EqualSid, GetTokenInformation, SecurityImpersonation, SetTokenInformation, TokenPrimary,
    TokenSessionId, TokenUser, SECURITY_ATTRIBUTES, TOKEN_ALL_ACCESS, TOKEN_DUPLICATE, TOKEN_QUERY, TOKEN_USER,
};
use windows_sys::Win32::Security::Authorization::ConvertStringSidToSidW;
use windows_sys::Win32::Foundation::LocalFree;
use windows_sys::Win32::System::Environment::{CreateEnvironmentBlock, DestroyEnvironmentBlock};
use windows_sys::Win32::System::Pipes::CreatePipe;
use windows_sys::Win32::System::RemoteDesktop::{
    WTSActive, WTSClientProductId, WTSEnumerateSessionsW, WTSFreeMemory, WTSLogoffSession,
    WTSQuerySessionInformationW, WTSQueryUserToken, WTSSessionInfo, WTSINFOW, WTS_INFO_CLASS,
    WTS_CURRENT_SERVER_HANDLE, WTS_SESSION_INFOW,
};
use windows_sys::Win32::System::Threading::{
    CreateProcessAsUserW, DeleteProcThreadAttributeList, GetCurrentProcess, GetExitCodeProcess,
    InitializeProcThreadAttributeList, OpenProcess, OpenProcessToken, PROCESS_DUP_HANDLE,
    TerminateProcess, UpdateProcThreadAttribute, WaitForSingleObject, CREATE_NO_WINDOW,
    CREATE_UNICODE_ENVIRONMENT, EXTENDED_STARTUPINFO_PRESENT, INFINITE, PROCESS_INFORMATION,
    PROC_THREAD_ATTRIBUTE_HANDLE_LIST, STARTF_USESTDHANDLES, STARTUPINFOEXW,
};

use crate::auth::Account;

pub type Reader = Box<dyn AsyncRead + Unpin + Send>;
pub type Writer = Box<dyn AsyncWrite + Unpin + Send>;

/// A started session process.
pub struct Spawned {
    pub stdin: Writer,
    pub stdout: Reader,
    pub process: Process,
    /// The Windows session it runs in.
    pub windows_session: u32,
}

pub enum Process {
    Child(tokio::process::Child),
    Handle(OwnedProcess),
}

/// A process handle from CreateProcessAsUserW.
pub struct OwnedProcess(HANDLE);
unsafe impl Send for OwnedProcess {}
unsafe impl Sync for OwnedProcess {}

impl Drop for OwnedProcess {
    fn drop(&mut self) {
        unsafe { CloseHandle(self.0) };
    }
}

/// What ending the process takes: kept by the session so shutdown can
/// force a process that didn't end by itself.
#[derive(Clone)]
pub struct Killer(std::sync::Arc<std::sync::Mutex<Option<KillTarget>>>);

enum KillTarget {
    Pid(u32),
    Handle(isize),
}

impl Killer {
    pub fn kill(&self) {
        match self.0.lock().unwrap().take() {
            Some(KillTarget::Handle(h)) => unsafe {
                TerminateProcess(h as HANDLE, 1);
                CloseHandle(h as HANDLE);
            },
            Some(KillTarget::Pid(pid)) => {
                let _ = std::process::Command::new("taskkill").args(["/F", "/PID", &pid.to_string()]).output();
            }
            None => {}
        }
    }
}

/// A session process that handles can be put into (Process::handle_target),
/// valid independently of the Process.
pub struct HandleTarget(OwnedProcess);

impl HandleTarget {
    /// Copies `handle`, a handle in process `source_pid`, into the session
    /// process; its value there. LocalSystem only, for TermService's.
    pub fn adopt(&self, source_pid: u32, handle: u32) -> Result<u64> {
        let source = unsafe { OpenProcess(PROCESS_DUP_HANDLE, 0, source_pid) };
        if source.is_null() {
            bail!("cannot open process {source_pid} (error {})", unsafe { GetLastError() });
        }
        let mut copy: HANDLE = ptr::null_mut();
        let ok = unsafe {
            DuplicateHandle(source, handle as usize as HANDLE, self.0 .0, &mut copy, 0, 0, DUPLICATE_SAME_ACCESS)
        };
        let error = unsafe { GetLastError() };
        unsafe { CloseHandle(source) };
        if ok == 0 {
            bail!("cannot copy handle {handle:#x} from process {source_pid} (error {error})");
        }
        Ok(copy as usize as u64)
    }
}

impl Process {
    /// What handles can be put into this process through, later.
    pub fn handle_target(&self) -> Option<HandleTarget> {
        let own = match self {
            Process::Child(c) => c.raw_handle()? as HANDLE,
            Process::Handle(h) => h.0,
        };
        let mut dup: HANDLE = ptr::null_mut();
        let ok = unsafe {
            DuplicateHandle(GetCurrentProcess(), own, GetCurrentProcess(), &mut dup, PROCESS_DUP_HANDLE, 0, 0)
        };
        (ok != 0).then(|| HandleTarget(OwnedProcess(dup)))
    }

    pub fn pid(&self) -> Option<u32> {
        match self {
            Process::Child(c) => c.id(),
            Process::Handle(h) => Some(unsafe { windows_sys::Win32::System::Threading::GetProcessId(h.0) }),
        }
    }

    pub fn killer(&self) -> Killer {
        let target = match self {
            Process::Child(c) => c.id().map(KillTarget::Pid),
            Process::Handle(h) => {
                // A second handle, so the killer stays valid independently.
                let mut dup: HANDLE = ptr::null_mut();
                unsafe {
                    use windows_sys::Win32::Foundation::{DuplicateHandle, DUPLICATE_SAME_ACCESS};
                    use windows_sys::Win32::System::Threading::GetCurrentProcess;
                    DuplicateHandle(
                        GetCurrentProcess(),
                        h.0,
                        GetCurrentProcess(),
                        &mut dup,
                        0,
                        0,
                        DUPLICATE_SAME_ACCESS,
                    );
                }
                (!dup.is_null()).then_some(KillTarget::Handle(dup as isize))
            }
        };
        Killer(std::sync::Arc::new(std::sync::Mutex::new(target)))
    }

    /// Waits for the process to end; its exit code.
    pub async fn wait(self) -> Option<u32> {
        match self {
            Process::Child(mut c) => c.wait().await.ok().and_then(|s| s.code()).map(|c| c as u32),
            Process::Handle(h) => tokio::task::spawn_blocking(move || unsafe {
                let h = h; // the whole handle, not its field: OwnedProcess is Send
                if WaitForSingleObject(h.0, INFINITE) != WAIT_OBJECT_0 {
                    return None;
                }
                let mut code = 0u32;
                (GetExitCodeProcess(h.0, &mut code) != 0).then_some(code)
            })
            .await
            .ok()
            .flatten(),
        }
    }
}

/// Starts `exe -S args...` as a child of this process, in this session.
pub fn spawn_child(exe: &Path, args: &[String]) -> Result<Spawned> {
    let mut child = tokio::process::Command::new(exe)
        .arg("-S")
        .args(args)
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::inherit())
        .kill_on_drop(true)
        .spawn()
        .map_err(|e| anyhow!("cannot start {}: {e}", exe.display()))?;
    let stdin = child.stdin.take().expect("piped");
    let stdout = child.stdout.take().expect("piped");
    let windows_session = current_session_id();
    Ok(Spawned { stdin: Box::new(stdin), stdout: Box::new(stdout), process: Process::Child(child), windows_session })
}

fn current_session_id() -> u32 {
    let mut id = 0u32;
    unsafe {
        windows_sys::Win32::System::RemoteDesktop::ProcessIdToSessionId(
            windows_sys::Win32::System::Threading::GetCurrentProcessId(),
            &mut id,
        )
    };
    id
}

/// Whether the primary token `token` belongs to the account whose SID is
/// `sid` (string form).
fn token_is(token: HANDLE, sid: &str) -> bool {
    unsafe {
        let mut len = 0u32;
        GetTokenInformation(token, TokenUser, ptr::null_mut(), 0, &mut len);
        if len == 0 {
            return false;
        }
        let mut buf = vec![0u64; (len as usize).div_ceil(8)];
        if GetTokenInformation(token, TokenUser, buf.as_mut_ptr().cast(), len, &mut len) == 0 {
            return false;
        }
        let token_sid = (*(buf.as_ptr() as *const TOKEN_USER)).User.Sid;
        let sid_w: Vec<u16> = sid.encode_utf16().chain(std::iter::once(0)).collect();
        let mut want = ptr::null_mut();
        if ConvertStringSidToSidW(sid_w.as_ptr(), &mut want) == 0 {
            return false;
        }
        let same = EqualSid(token_sid, want) != 0;
        LocalFree(want);
        same
    }
}

/// The client product id ghost-wrds gives its sessions (wrds/pipe_link.hpp's
/// kGdpClientProductId): "GD".
const GDP_CLIENT_PRODUCT_ID: u16 = 0x4744;

/// One of the account's Windows sessions.
struct AccountSession {
    id: u32,
    /// The WinStation it's connected through: `Console`, `RDP-Tcp#3`,
    /// ghost-wrds's `GDP-Tcp#5` ...; empty while it's disconnected.
    winstation: String,
    /// The last client's product id (WTSClientProductId): ghost-wrds's
    /// GDP_CLIENT_PRODUCT_ID, an RDP client's 1, the console's 0.
    product_id: u16,
    /// Whether this service remembers connecting it (gdp_sessions).
    remembered: bool,
}

impl AccountSession {
    /// Whether GDP connected it last, which is what lets ghost-wrds
    /// reconnect it: TermService reconnects only a session of the protocol
    /// asking. A session disconnected by its connection breaking (this
    /// service stopping) reads product id 0, as the console's does: then
    /// only this service's memory of it tells.
    fn is_gdp(&self) -> bool {
        is_gdp_winstation(&self.winstation)
            || (self.winstation.is_empty()
                && (self.product_id == GDP_CLIENT_PRODUCT_ID || (self.product_id == 0 && self.remembered)))
    }

    /// The protocol it's under, for the user.
    fn protocol(&self) -> &'static str {
        let w = self.winstation.to_ascii_lowercase();
        if w == "console" || (w.is_empty() && self.product_id == 0) {
            "the console"
        } else if w.starts_with("vmware-rds") {
            "VMware Horizon"
        } else {
            "Remote Desktop"
        }
    }
}

/// The account's Windows sessions.
fn account_sessions(account: &Account) -> Result<Vec<AccountSession>> {
    let mut infos: *mut WTS_SESSION_INFOW = ptr::null_mut();
    let mut count = 0u32;
    if unsafe { WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &mut infos, &mut count) } == 0 {
        bail!("cannot list Windows sessions (error {})", unsafe { GetLastError() });
    }
    let sessions = unsafe { std::slice::from_raw_parts(infos, count as usize) };
    let remembered = gdp_sessions::read();
    let mut found = Vec::new();
    for s in sessions {
        let mut token: HANDLE = ptr::null_mut();
        if unsafe { WTSQueryUserToken(s.SessionId, &mut token) } == 0 {
            continue; // no user signed in there
        }
        if token_is(token, &account.sid) {
            let mut session = AccountSession {
                id: s.SessionId,
                winstation: unsafe { wide_to_string(s.pWinStationName) },
                product_id: query_u16(s.SessionId, WTSClientProductId).unwrap_or(0),
                remembered: false,
            };
            let logon = logon_unix(s.SessionId).unwrap_or(0);
            if remembered.contains(&(s.SessionId, logon)) {
                if session.winstation.is_empty() || is_gdp_winstation(&session.winstation) {
                    session.remembered = true;
                } else {
                    // Connected under another protocol now (the console or
                    // a client took it while this service wasn't running).
                    gdp_sessions::forget(s.SessionId);
                }
            }
            found.push(session);
        }
        unsafe { CloseHandle(token) };
    }
    unsafe { WTSFreeMemory(infos.cast()) };
    Ok(found)
}

/// The Windows sessions this service connected through ghost-wrds, kept in
/// its state directory so they're still known as GDP's after it restarts:
/// stopping it breaks their connections, and a session disconnected that
/// way reads as the console's (AccountSession::is_gdp). One line each, the
/// session's id and logon time (ids are reused); lines for sessions that
/// are gone are dropped as the file is next written.
pub mod gdp_sessions {
    use std::path::PathBuf;
    use std::sync::Mutex;

    static LOCK: Mutex<()> = Mutex::new(());

    fn path() -> PathBuf {
        crate::service::state_dir().join("gdp-sessions")
    }

    pub(super) fn read() -> Vec<(u32, i64)> {
        let text = std::fs::read_to_string(path()).unwrap_or_default();
        text.lines()
            .filter_map(|line| {
                let (id, logon) = line.split_once(' ')?;
                Some((id.parse().ok()?, logon.parse().ok()?))
            })
            .collect()
    }

    fn update(change: impl FnOnce(&mut Vec<(u32, i64)>)) {
        let _held = LOCK.lock().unwrap();
        let mut entries: Vec<(u32, i64)> =
            read().into_iter().filter(|&(id, logon)| super::logon_unix(id) == Some(logon)).collect();
        change(&mut entries);
        let text: String = entries.iter().map(|(id, logon)| format!("{id} {logon}\n")).collect();
        if let Err(e) = std::fs::write(path(), text) {
            tracing::warn!("cannot write {}: {e}", path().display());
        }
    }

    /// Windows session `id` is connected through ghost-wrds.
    pub fn remember(id: u32) {
        let Some(logon) = super::logon_unix(id) else {
            return;
        };
        update(|entries| {
            if !entries.contains(&(id, logon)) {
                entries.push((id, logon));
            }
        });
    }

    /// Windows session `id` is logged out, or under another protocol now.
    pub fn forget(id: u32) {
        update(|entries| entries.retain(|&(e, _)| e != id));
    }
}

/// Windows session `id`'s connect state (WTS_CONNECTSTATE_CLASS), if it exists.
fn session_state(id: u32) -> Option<i32> {
    let mut infos: *mut WTS_SESSION_INFOW = ptr::null_mut();
    let mut count = 0u32;
    if unsafe { WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &mut infos, &mut count) } == 0 {
        return None;
    }
    let sessions = unsafe { std::slice::from_raw_parts(infos, count as usize) };
    let state = sessions.iter().find(|s| s.SessionId == id).map(|s| s.State);
    unsafe { WTSFreeMemory(infos.cast()) };
    state
}

/// Whether Windows session `id` is connected (WTSActive).
pub fn session_active(id: u32) -> bool {
    session_state(id) == Some(WTSActive)
}

/// Whether Windows session `id` still exists.
pub fn session_exists(id: u32) -> bool {
    session_state(id).is_some()
}

/// Logs Windows session `id` off, as its user signing out would; returns
/// once Windows has started to.
pub fn log_off(id: u32) -> Result<()> {
    if unsafe { WTSLogoffSession(WTS_CURRENT_SERVER_HANDLE, id, 0) } == 0 {
        bail!("cannot log off Windows session {id}: {}", std::io::Error::last_os_error());
    }
    Ok(())
}

/// Whether the account has a Windows session here, connected or not.
pub fn has_session(account: &Account) -> bool {
    account_sessions(account).is_ok_and(|s| !s.is_empty())
}

/// A Windows session of the account's under another protocol: the
/// console's, or one an RDP or Horizon client connected last. GDP can't
/// reconnect it (TermService would sign the user in to a second session),
/// only log it out for a new one (gdp-spec.md §4.6).
pub struct OtherProtocolSession {
    pub id: u32,
    /// "Remote Desktop", "the console", "VMware Horizon".
    pub protocol: &'static str,
    /// When the user signed in to it.
    pub logon_unix: i64,
}

/// The account's Windows session under another protocol, if any.
pub fn other_protocol_session(account: &Account) -> Option<OtherProtocolSession> {
    let s = account_sessions(account).ok()?.into_iter().find(|s| !s.is_gdp())?;
    Some(OtherProtocolSession { id: s.id, protocol: s.protocol(), logon_unix: logon_unix(s.id).unwrap_or(0) })
}

/// Whether `winstation` is one of ghost-wrds's connections (GDP-Tcp#N).
fn is_gdp_winstation(winstation: &str) -> bool {
    let prefix = crate::wrds::WINSTATION;
    winstation.len() >= prefix.len()
        && winstation[..prefix.len()].eq_ignore_ascii_case(prefix)
        && matches!(winstation.as_bytes().get(prefix.len()), None | Some(b'#'))
}

/// A 16-bit piece of Windows session `id`'s information.
fn query_u16(id: u32, class: WTS_INFO_CLASS) -> Option<u16> {
    let mut info: *mut u16 = ptr::null_mut();
    let mut len = 0u32;
    if unsafe { WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, id, class, &mut info, &mut len) } == 0 {
        return None;
    }
    let value = (len >= 2).then(|| unsafe { *info });
    unsafe { WTSFreeMemory(info.cast()) };
    value
}

/// When the user signed in to Windows session `id`, in Unix seconds.
fn logon_unix(id: u32) -> Option<i64> {
    let mut info: *mut u16 = ptr::null_mut();
    let mut len = 0u32;
    if unsafe { WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, id, WTSSessionInfo, &mut info, &mut len) } == 0 {
        return None;
    }
    let logon = if len as usize >= std::mem::size_of::<WTSINFOW>() {
        Some(unsafe { (*(info as *const WTSINFOW)).LogonTime })
    } else {
        None
    };
    unsafe { WTSFreeMemory(info.cast()) };
    // A FILETIME: 100 ns intervals since 1601.
    logon.filter(|t| *t > 0).map(|t| t / 10_000_000 - 11_644_473_600)
}

/// A NUL-terminated UTF-16 string from Windows.
unsafe fn wide_to_string(p: *const u16) -> String {
    if p.is_null() {
        return String::new();
    }
    let mut len = 0;
    while *p.add(len) != 0 {
        len += 1;
    }
    String::from_utf16_lossy(std::slice::from_raw_parts(p, len))
}

/// This process's token (LocalSystem's), as a primary token for Windows
/// session `session_id`.
fn system_token_for(session_id: u32) -> Result<HANDLE> {
    let mut own: HANDLE = ptr::null_mut();
    if unsafe { OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &mut own) } == 0 {
        bail!("cannot open this service's token (error {})", unsafe { GetLastError() });
    }
    let mut token: HANDLE = ptr::null_mut();
    let duplicated =
        unsafe { DuplicateTokenEx(own, TOKEN_ALL_ACCESS, ptr::null(), SecurityImpersonation, TokenPrimary, &mut token) };
    let error = unsafe { GetLastError() };
    unsafe { CloseHandle(own) };
    if duplicated == 0 {
        bail!("cannot duplicate this service's token (error {error})");
    }
    // Needs SE_TCB_NAME, which LocalSystem has.
    let id = session_id;
    if unsafe {
        SetTokenInformation(token, TokenSessionId, (&id as *const u32).cast(), std::mem::size_of::<u32>() as u32)
    } == 0
    {
        let error = unsafe { GetLastError() };
        unsafe { CloseHandle(token) };
        bail!("cannot move a token to Windows session {session_id} (error {error})");
    }
    Ok(token)
}

/// Starts `exe -S args...` in Windows session `session_id`, as SYSTEM, with
/// `log` as its stderr: in a session ghost-wrds is signing a user in to,
/// from its sign-in screen on. LocalSystem only.
pub fn spawn_in_session(exe: &Path, args: &[String], session_id: u32, log: File) -> Result<Spawned> {
    let token = system_token_for(session_id)?;
    let result = spawn_with_token(exe, args, token, log);
    unsafe { CloseHandle(token) };
    let mut spawned = result?;
    spawned.windows_session = session_id;
    tracing::info!("starting shade in Windows session {session_id}");
    Ok(spawned)
}

/// An anonymous pipe: (our end, its end). Only its end is inheritable.
fn pipe(child_reads: bool) -> Result<(HANDLE, HANDLE)> {
    let sa = SECURITY_ATTRIBUTES {
        nLength: std::mem::size_of::<SECURITY_ATTRIBUTES>() as u32,
        lpSecurityDescriptor: ptr::null_mut(),
        bInheritHandle: 1,
    };
    let (mut read, mut write): (HANDLE, HANDLE) = (ptr::null_mut(), ptr::null_mut());
    if unsafe { CreatePipe(&mut read, &mut write, &sa, 0) } == 0 {
        bail!("CreatePipe failed (error {})", unsafe { GetLastError() });
    }
    let (ours, theirs) = if child_reads { (write, read) } else { (read, write) };
    unsafe { SetHandleInformation(ours, HANDLE_FLAG_INHERIT, 0) };
    Ok((ours, theirs))
}

fn quote(arg: &str) -> String {
    if !arg.is_empty() && !arg.contains([' ', '\t', '"']) {
        return arg.to_string();
    }
    format!("\"{}\"", arg.replace('"', "\\\""))
}

fn spawn_with_token(exe: &Path, args: &[String], token: HANDLE, log: File) -> Result<Spawned> {
    let (stdin_ours, stdin_theirs) = pipe(true)?;
    let (stdout_ours, stdout_theirs) = match pipe(false) {
        Ok(p) => p,
        Err(e) => {
            unsafe {
                CloseHandle(stdin_ours);
                CloseHandle(stdin_theirs);
            }
            return Err(e);
        }
    };
    let log_handle = log.into_raw_handle() as HANDLE;
    unsafe { SetHandleInformation(log_handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) };
    let close_all = || unsafe {
        CloseHandle(stdin_ours);
        CloseHandle(stdin_theirs);
        CloseHandle(stdout_ours);
        CloseHandle(stdout_theirs);
        CloseHandle(log_handle);
    };

    // Exactly these three handles are inherited, whatever else in this
    // process happens to be inheritable while another session starts.
    let inherit = [stdin_theirs, stdout_theirs, log_handle];
    let mut attr_size = 0usize;
    unsafe { InitializeProcThreadAttributeList(ptr::null_mut(), 1, 0, &mut attr_size) };
    let mut attr_buf = vec![0u64; attr_size.div_ceil(8)];
    let attrs = attr_buf.as_mut_ptr() as *mut c_void;
    if unsafe { InitializeProcThreadAttributeList(attrs, 1, 0, &mut attr_size) } == 0
        || unsafe {
            UpdateProcThreadAttribute(
                attrs,
                0,
                PROC_THREAD_ATTRIBUTE_HANDLE_LIST as usize,
                inherit.as_ptr().cast(),
                std::mem::size_of_val(&inherit),
                ptr::null_mut(),
                ptr::null(),
            )
        } == 0
    {
        close_all();
        bail!("cannot set up the handle list (error {})", unsafe { GetLastError() });
    }

    let mut env: *mut c_void = ptr::null_mut();
    if unsafe { CreateEnvironmentBlock(&mut env, token, 0) } == 0 {
        env = ptr::null_mut();
    }

    let exe_w: Vec<u16> = exe.as_os_str().encode_wide_nul();
    let mut cmdline = quote(&exe.to_string_lossy());
    cmdline.push_str(" -S");
    for a in args {
        cmdline.push(' ');
        cmdline.push_str(&quote(a));
    }
    let mut cmdline_w: Vec<u16> = cmdline.encode_utf16().chain(std::iter::once(0)).collect();
    let mut desktop: Vec<u16> = "winsta0\\default".encode_utf16().chain(std::iter::once(0)).collect();
    let dir_w: Vec<u16> = exe.parent().map(|d| d.as_os_str().encode_wide_nul()).unwrap_or_else(|| vec![0]);

    let mut si: STARTUPINFOEXW = unsafe { std::mem::zeroed() };
    si.StartupInfo.cb = std::mem::size_of::<STARTUPINFOEXW>() as u32;
    si.StartupInfo.lpDesktop = desktop.as_mut_ptr();
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = stdin_theirs;
    si.StartupInfo.hStdOutput = stdout_theirs;
    si.StartupInfo.hStdError = log_handle;
    si.lpAttributeList = attrs;
    let mut pi: PROCESS_INFORMATION = unsafe { std::mem::zeroed() };
    let ok = unsafe {
        CreateProcessAsUserW(
            token,
            exe_w.as_ptr(),
            cmdline_w.as_mut_ptr(),
            ptr::null(),
            ptr::null(),
            1,
            CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
            env,
            dir_w.as_ptr(),
            &si.StartupInfo,
            &mut pi,
        )
    };
    let error = unsafe { GetLastError() };
    unsafe {
        DeleteProcThreadAttributeList(attrs);
        if !env.is_null() {
            DestroyEnvironmentBlock(env);
        }
    }
    if ok == 0 {
        close_all();
        bail!("CreateProcessAsUserW failed (error {error})");
    }
    unsafe {
        CloseHandle(pi.hThread);
        // Its ends are the child's now.
        CloseHandle(stdin_theirs);
        CloseHandle(stdout_theirs);
        CloseHandle(log_handle);
    }
    let stdin = tokio::fs::File::from_std(unsafe { File::from_raw_handle(stdin_ours as _) });
    let stdout = tokio::fs::File::from_std(unsafe { File::from_raw_handle(stdout_ours as _) });
    Ok(Spawned {
        stdin: Box::new(stdin),
        stdout: Box::new(stdout),
        process: Process::Handle(OwnedProcess(pi.hProcess)),
        windows_session: 0,
    })
}

trait EncodeWideNul {
    fn encode_wide_nul(&self) -> Vec<u16>;
}

impl EncodeWideNul for std::ffi::OsStr {
    fn encode_wide_nul(&self) -> Vec<u16> {
        use std::os::windows::ffi::OsStrExt;
        self.encode_wide().chain(std::iter::once(0)).collect()
    }
}

#[cfg(test)]
mod tests {
    use super::{is_gdp_winstation, AccountSession, GDP_CLIENT_PRODUCT_ID};

    #[test]
    fn gdp_winstations_are_ghost_wrds_connections() {
        assert!(is_gdp_winstation("GDP-Tcp#5"));
        assert!(is_gdp_winstation("gdp-tcp#12"));
        assert!(is_gdp_winstation("GDP-Tcp"));
        assert!(!is_gdp_winstation("Console"));
        assert!(!is_gdp_winstation("RDP-Tcp#0"));
        assert!(!is_gdp_winstation("GDP-Tcpx#1"));
        assert!(!is_gdp_winstation(""));
    }

    fn session(winstation: &str, product_id: u16) -> AccountSession {
        AccountSession { id: 1, winstation: winstation.into(), product_id, remembered: false }
    }

    fn remembered(winstation: &str, product_id: u16) -> AccountSession {
        AccountSession { remembered: true, ..session(winstation, product_id) }
    }

    #[test]
    fn sessions_are_gdp_by_winstation_or_last_client() {
        // Connected: by the WinStation, whatever the last client was.
        assert!(session("GDP-Tcp#3", GDP_CLIENT_PRODUCT_ID).is_gdp());
        assert!(!session("RDP-Tcp#0", 1).is_gdp());
        assert!(!session("RDP-Tcp#0", GDP_CLIENT_PRODUCT_ID).is_gdp());
        assert!(!session("Console", 0).is_gdp());
        // Disconnected: by the last client's product id.
        assert!(session("", GDP_CLIENT_PRODUCT_ID).is_gdp());
        assert!(!session("", 1).is_gdp());
        assert!(!session("", 0).is_gdp());
        // Disconnected by this service stopping, which reads as the
        // console's: by this service's memory of it.
        assert!(remembered("", 0).is_gdp());
        assert!(!remembered("", 1).is_gdp());
        assert!(!remembered("Console", 0).is_gdp());
    }

    #[test]
    fn other_protocols_are_named_for_the_user() {
        assert_eq!(session("Console", 0).protocol(), "the console");
        assert_eq!(session("", 0).protocol(), "the console");
        assert_eq!(session("RDP-Tcp#0", 1).protocol(), "Remote Desktop");
        assert_eq!(session("", 1).protocol(), "Remote Desktop");
        assert_eq!(session("VMware-RDS#2", 1).protocol(), "VMware Horizon");
    }
}
