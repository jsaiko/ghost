// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! ghostd as a Windows service: `ghostd install`, `ghostd uninstall`, and the
//! service itself (`ghostd service`, which only the Service Control Manager
//! runs).
//!
//! install copies ghostd.exe, shade.exe and their DLLs into
//! %ProgramFiles%\ghost\shade -- a service running as LocalSystem must not
//! run anything from a directory an ordinary user can write -- registers
//! the service there (automatic start, restarted on failure), and opens
//! the firewall for those programs. Running it again updates the
//! installation in place. State (the host certificate) and logs live in
//! %ProgramData%\ghost\shade, which only SYSTEM and Administrators can read.

use std::ffi::OsString;
use std::path::{Path, PathBuf};
use std::sync::{Arc, OnceLock};
use std::time::{Duration, Instant};

use anyhow::{anyhow, bail, Context, Result};
use windows_service::service::{
    ServiceAccess, ServiceAction, ServiceActionType, ServiceControl, ServiceControlAccept, ServiceErrorControl,
    ServiceExitCode, ServiceFailureActions, ServiceFailureResetPeriod, ServiceInfo, ServiceStartType, ServiceState,
    ServiceStatus, ServiceType,
};
use windows_service::service_control_handler::{self, ServiceControlHandlerResult};
use windows_service::service_manager::{ServiceManager, ServiceManagerAccess};
use windows_service::{define_windows_service, service_dispatcher};

use crate::ServeArgs;

pub const SERVICE_NAME: &str = "ghostd";
const DISPLAY_NAME: &str = "ghostd (ghost Windows host)";
const DESCRIPTION: &str = "Serves GDP remote desktop sessions (ghost) from this host.";

const FIREWALL_LOBBY_RULE: &str = "ghostd lobby";
const FIREWALL_SESSIONS_RULE: &str = "ghostd sessions";

/// %ProgramFiles%\ghost\shade: the installed programs.
pub fn install_dir() -> PathBuf {
    let base = std::env::var_os("ProgramFiles").map(PathBuf::from).unwrap_or_else(|| PathBuf::from(r"C:\Program Files"));
    base.join("ghost").join("shade")
}

/// %ProgramData%\ghost\shade: the service's state and logs.
pub fn state_dir() -> PathBuf {
    let base = std::env::var_os("ProgramData").map(PathBuf::from).unwrap_or_else(|| PathBuf::from(r"C:\ProgramData"));
    base.join("ghost").join("shade")
}

/// Creates `dir` (and its parents) with a protected DACL: full control for
/// SYSTEM and Administrators, inherited by what's inside, nobody else.
/// An existing directory is left as it is.
pub fn create_private_dir(dir: &Path) -> Result<()> {
    create_dir_with_acl(dir, "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)")
}

/// Creates `dir` (and its parents) with the DACL `sddl`, protected from
/// inheritance. An existing directory is left as it is.
pub fn create_dir_with_acl(dir: &Path, sddl: &str) -> Result<()> {
    use windows_sys::Win32::Foundation::{GetLastError, LocalFree, ERROR_ALREADY_EXISTS};
    use windows_sys::Win32::Security::Authorization::{
        ConvertStringSecurityDescriptorToSecurityDescriptorW, SDDL_REVISION_1,
    };
    use windows_sys::Win32::Security::SECURITY_ATTRIBUTES;
    use windows_sys::Win32::Storage::FileSystem::CreateDirectoryW;

    if dir.is_dir() {
        return Ok(());
    }
    if let Some(parent) = dir.parent() {
        std::fs::create_dir_all(parent).with_context(|| format!("creating {}", parent.display()))?;
    }
    let sddl: Vec<u16> = sddl.encode_utf16().chain([0]).collect();
    let path: Vec<u16> = dir.as_os_str().encode_wide().chain([0]).collect();
    unsafe {
        let mut sd = std::ptr::null_mut();
        if ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.as_ptr(), SDDL_REVISION_1, &mut sd, std::ptr::null_mut()) == 0 {
            bail!("cannot build the ACL for {} (error {})", dir.display(), GetLastError());
        }
        let sa = SECURITY_ATTRIBUTES {
            nLength: std::mem::size_of::<SECURITY_ATTRIBUTES>() as u32,
            lpSecurityDescriptor: sd,
            bInheritHandle: 0,
        };
        let ok = CreateDirectoryW(path.as_ptr(), &sa);
        let err = GetLastError();
        LocalFree(sd);
        if ok == 0 && err != ERROR_ALREADY_EXISTS {
            bail!("cannot create {} (error {err})", dir.display());
        }
    }
    Ok(())
}

use std::os::windows::ffi::OsStrExt;

fn manager(access: ServiceManagerAccess) -> Result<ServiceManager> {
    ServiceManager::local_computer(None::<&str>, access).map_err(|e| {
        anyhow!("cannot open the Service Control Manager ({e}); run this from an elevated (Run as administrator) prompt")
    })
}

/// Stops the service if it runs, and waits (up to 30 s) until it has.
fn stop_and_wait(service: &windows_service::service::Service) -> Result<()> {
    let status = service.query_status()?;
    if status.current_state == ServiceState::Stopped {
        return Ok(());
    }
    if status.current_state != ServiceState::StopPending {
        service.stop()?;
    }
    let deadline = Instant::now() + Duration::from_secs(30);
    while service.query_status()?.current_state != ServiceState::Stopped {
        if Instant::now() > deadline {
            bail!("the service did not stop within 30 s");
        }
        std::thread::sleep(Duration::from_millis(250));
    }
    Ok(())
}

/// The programs to install: ghostd.exe (this one), shade.exe, and
/// the DLLs beside shade.exe.
fn files_to_install(session_exe: &Path) -> Result<Vec<PathBuf>> {
    let mut files = vec![std::env::current_exe()?, session_exe.to_path_buf()];
    let dir = session_exe.parent().ok_or_else(|| anyhow!("{} has no directory", session_exe.display()))?;
    for entry in std::fs::read_dir(dir)? {
        let path = entry?.path();
        if path.extension().is_some_and(|e| e.eq_ignore_ascii_case("dll")) {
            files.push(path);
        }
    }
    Ok(files)
}

/// Copies `src` over `dst`. ghost-wrds.dll can't be overwritten while
/// TermService has it loaded, but it can be renamed: the old file moves
/// aside, to be deleted at the next boot, or by a later install once
/// nothing has it loaded.
pub fn replace_file(src: &Path, dst: &Path) -> Result<()> {
    let name = dst.file_name().ok_or_else(|| anyhow!("{} has no file name", dst.display()))?.to_string_lossy().into_owned();
    if let Some(Ok(entries)) = dst.parent().map(std::fs::read_dir) {
        for entry in entries.flatten() {
            if entry.file_name().to_string_lossy().starts_with(&format!("{name}.old-")) {
                let _ = std::fs::remove_file(entry.path());
            }
        }
    }
    const ERROR_SHARING_VIOLATION: i32 = 32;
    match std::fs::copy(src, dst) {
        Ok(_) => Ok(()),
        Err(e) if e.raw_os_error() == Some(ERROR_SHARING_VIOLATION) => {
            let aside = dst.with_file_name(format!("{name}.old-{}", crate::sessions::now_unix()));
            std::fs::rename(dst, &aside).with_context(|| format!("moving {} aside", dst.display()))?;
            delete_at_boot(&aside);
            std::fs::copy(src, dst).with_context(|| format!("copying {} to {}", src.display(), dst.display()))?;
            println!("{name} is in use; the new one takes effect when the program using it restarts");
            Ok(())
        }
        Err(e) => Err(e).with_context(|| format!("copying {} to {}", src.display(), dst.display())),
    }
}

/// Has Windows delete `path` as it next starts (it can't be deleted
/// while it is loaded). Best effort: a later install deletes it too.
fn delete_at_boot(path: &Path) {
    use windows_sys::Win32::Storage::FileSystem::{MoveFileExW, MOVEFILE_DELAY_UNTIL_REBOOT};
    let wide: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
    // SAFETY: `wide` is NUL-terminated and outlives the call; a null new
    // name asks for deletion.
    if unsafe { MoveFileExW(wide.as_ptr(), std::ptr::null(), MOVEFILE_DELAY_UNTIL_REBOOT) } == 0 {
        tracing::debug!("cannot schedule {} for deletion at boot", path.display());
    }
}

fn netsh(args: &[&str]) -> Result<()> {
    let out = std::process::Command::new("netsh").args(args).output().context("running netsh")?;
    if !out.status.success() {
        bail!("netsh {}: {}", args.join(" "), String::from_utf8_lossy(&out.stdout).trim());
    }
    Ok(())
}

fn set_firewall(lobby_port: u16, session_ports: (u16, u16), dir: &Path) -> Result<()> {
    for name in [FIREWALL_LOBBY_RULE, FIREWALL_SESSIONS_RULE] {
        // Absent is fine: it's being replaced.
        let _ = netsh(&["advfirewall", "firewall", "delete", "rule", &format!("name={name}")]);
    }
    let service = dir.join("ghostd.exe");
    let session = dir.join("shade.exe");
    netsh(&[
        "advfirewall", "firewall", "add", "rule",
        &format!("name={FIREWALL_LOBBY_RULE}"), "dir=in", "action=allow", "protocol=UDP",
        &format!("localport={lobby_port}"), &format!("program={}", service.display()), "profile=domain,private",
    ])?;
    netsh(&[
        "advfirewall", "firewall", "add", "rule",
        &format!("name={FIREWALL_SESSIONS_RULE}"), "dir=in", "action=allow", "protocol=UDP",
        &format!("localport={}-{}", session_ports.0, session_ports.1), &format!("program={}", session.display()),
        "profile=domain,private",
    ])?;
    Ok(())
}

pub fn install(args: &ServeArgs) -> Result<()> {
    let session_exe = match &args.session_exe {
        Some(p) => p.clone(),
        None => std::env::current_exe()?.with_file_name("shade.exe"),
    };
    if !session_exe.exists() {
        bail!("{} not found: build it, or name it with --session-exe", session_exe.display());
    }
    args.check_ports()?;
    let manager = manager(ServiceManagerAccess::CONNECT | ServiceManagerAccess::CREATE_SERVICE)?;
    let access = ServiceAccess::QUERY_STATUS
        | ServiceAccess::START
        | ServiceAccess::STOP
        | ServiceAccess::CHANGE_CONFIG;
    let existing = manager.open_service(SERVICE_NAME, access).ok();
    if let Some(service) = &existing {
        println!("stopping the running service to update it...");
        stop_and_wait(service)?;
    }
    // With the service stopped, anything still on the lobby port is
    // something else -- a `ghostd serve` in a console, most likely -- and
    // the service would fail to start behind it.
    // The service binds both families on one socket, so either taken stops it.
    if std::net::UdpSocket::bind(("::", args.port)).is_err() || std::net::UdpSocket::bind(("0.0.0.0", args.port)).is_err() {
        bail!("UDP port {} is in use (a `ghostd serve` still running?); stop it first", args.port);
    }

    let dir = install_dir();
    std::fs::create_dir_all(&dir).with_context(|| format!("creating {}", dir.display()))?;
    for file in files_to_install(&session_exe)? {
        let target = dir.join(file.file_name().unwrap());
        // Copying onto ghostd.exe itself when run from the install directory.
        if file.canonicalize().ok() == target.canonicalize().ok() {
            continue;
        }
        replace_file(&file, &target)?;
    }
    println!("installed the programs in {}", dir.display());

    create_private_dir(&state_dir())?;
    create_private_dir(&state_dir().join("logs"))?;

    let mut launch: Vec<OsString> = vec!["service".into()];
    launch.extend(args.service_cli().into_iter().map(OsString::from));
    let info = ServiceInfo {
        name: SERVICE_NAME.into(),
        display_name: DISPLAY_NAME.into(),
        service_type: ServiceType::OWN_PROCESS,
        start_type: ServiceStartType::AutoStart,
        error_control: ServiceErrorControl::Normal,
        executable_path: dir.join("ghostd.exe"),
        launch_arguments: launch,
        dependencies: vec![],
        account_name: None, // LocalSystem
        account_password: None,
    };
    let service = match existing {
        Some(service) => {
            service.change_config(&info)?;
            service
        }
        None => manager.create_service(&info, access)?,
    };
    service.set_description(DESCRIPTION)?;
    service.update_failure_actions(ServiceFailureActions {
        reset_period: ServiceFailureResetPeriod::After(Duration::from_secs(24 * 3600)),
        reboot_msg: None,
        command: None,
        actions: Some(vec![
            ServiceAction { action_type: ServiceActionType::Restart, delay: Duration::from_secs(5) },
            ServiceAction { action_type: ServiceActionType::Restart, delay: Duration::from_secs(30) },
            ServiceAction { action_type: ServiceActionType::Restart, delay: Duration::from_secs(60) },
        ]),
    })?;

    set_firewall(args.port, args.session_port_range(), &dir)?;
    println!("opened the firewall: UDP {} and {}-{}", args.port, args.session_port_range().0, args.session_port_range().1);

    service.start::<&str>(&[])?;
    // Running isn't serving: it stops again if it can't bind the lobby
    // port, a moment after starting.
    std::thread::sleep(Duration::from_secs(3));
    if service.query_status()?.current_state != ServiceState::Running {
        bail!(
            "the {SERVICE_NAME} service stopped right after starting; see {}",
            state_dir().join("ghostd.log").display()
        );
    }
    println!("started the {SERVICE_NAME} service");
    let cert = crate::cert::fingerprint_when_ready(&state_dir(), Duration::from_secs(10));
    match cert {
        Some(sha256) => println!("host certificate fingerprint: {sha256}"),
        None => println!("the service has not written its certificate yet; see {}", state_dir().join("ghostd.log").display()),
    }
    Ok(())
}

pub fn uninstall() -> Result<()> {
    let manager = manager(ServiceManagerAccess::CONNECT)?;
    match manager.open_service(SERVICE_NAME, ServiceAccess::QUERY_STATUS | ServiceAccess::STOP | ServiceAccess::DELETE) {
        Ok(service) => {
            stop_and_wait(&service)?;
            service.delete()?;
            println!("removed the {SERVICE_NAME} service");
        }
        Err(_) => println!("the {SERVICE_NAME} service is not installed"),
    }
    for name in [FIREWALL_LOBBY_RULE, FIREWALL_SESSIONS_RULE] {
        let _ = netsh(&["advfirewall", "firewall", "delete", "rule", &format!("name={name}")]);
    }
    if crate::wrds::is_registered() {
        crate::wrds::uninstall()?;
    }
    let dir = install_dir();
    if dir.exists() {
        match std::fs::remove_dir_all(&dir) {
            Ok(()) => println!("removed {}", dir.display()),
            Err(e) => println!("could not remove {}: {e}", dir.display()),
        }
    }
    println!("kept {} (the host certificate and logs)", state_dir().display());
    Ok(())
}

// --- The service itself ---

static SERVE_ARGS: OnceLock<ServeArgs> = OnceLock::new();

define_windows_service!(ffi_service_main, service_main);

/// Hands the process to the Service Control Manager; returns when the
/// service has stopped. Only works when the SCM started this process.
pub fn run(args: ServeArgs) -> Result<()> {
    let _ = SERVE_ARGS.set(args);
    service_dispatcher::start(SERVICE_NAME, ffi_service_main)
        .context("not started by the Service Control Manager (use `ghostd serve` to run in a console)")?;
    Ok(())
}

fn service_main(_arguments: Vec<OsString>) {
    if let Err(e) = run_service() {
        tracing::error!("the service failed: {e:#}");
    }
}

fn run_service() -> Result<()> {
    let args = SERVE_ARGS.get().cloned().ok_or_else(|| anyhow!("no arguments"))?;
    let stop = Arc::new(tokio::sync::Notify::new());
    let stop_for_handler = stop.clone();
    let status_handle = service_control_handler::register(SERVICE_NAME, move |control| match control {
        ServiceControl::Stop | ServiceControl::Shutdown => {
            stop_for_handler.notify_one();
            ServiceControlHandlerResult::NoError
        }
        ServiceControl::Interrogate => ServiceControlHandlerResult::NoError,
        _ => ServiceControlHandlerResult::NotImplemented,
    })?;
    let set = |state: ServiceState, wait: Duration| {
        status_handle.set_service_status(ServiceStatus {
            service_type: ServiceType::OWN_PROCESS,
            current_state: state,
            controls_accepted: if state == ServiceState::Running {
                ServiceControlAccept::STOP | ServiceControlAccept::SHUTDOWN
            } else {
                ServiceControlAccept::empty()
            },
            exit_code: ServiceExitCode::Win32(0),
            checkpoint: 0,
            wait_hint: wait,
            process_id: None,
        })
    };
    set(ServiceState::Running, Duration::ZERO)?;

    let runtime = tokio::runtime::Builder::new_multi_thread().enable_all().build()?;
    let result = runtime.block_on(crate::serve(args, crate::Mode::Service, async move {
        stop.notified().await;
        tracing::info!("stop requested");
    }));
    if let Err(e) = &result {
        tracing::error!("{e:#}");
    }
    set(ServiceState::StopPending, Duration::from_secs(10))?;
    runtime.shutdown_timeout(Duration::from_secs(5));
    status_handle.set_service_status(ServiceStatus {
        service_type: ServiceType::OWN_PROCESS,
        current_state: ServiceState::Stopped,
        controls_accepted: ServiceControlAccept::empty(),
        exit_code: ServiceExitCode::Win32(if result.is_ok() { 0 } else { 1 }),
        checkpoint: 0,
        wait_hint: Duration::ZERO,
        process_id: None,
    })?;
    Ok(())
}
