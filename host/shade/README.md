# shade

shade is ghost's host for Windows: it serves GDP sessions from Windows
Server, several users per host (RDSH-style), the way VMware Horizon
serves Blast sessions, without RDP in the display path. It is
independent of the Linux host (`ghostd`, `wraith`) and shares only
`libgdp` with the rest of ghost.

## Parts

| Part | Language | Status | What it does |
|---|---|---|---|
| `shade.exe` | Rust | working, one user | The service: lobby, sign-in, session tokens, starting `shade-session`. |
| `shade-session.exe` | C++ | working | The session agent: captures, encodes and streams one session's desktop, injects input. |
| `ghost-wrds.dll` | C++ | planned | RDS protocol provider: lets TermService create and sign in sessions for GDP connections. |
| `ghost-idd` | C++ | planned | Indirect display driver in remote-session mode: each session's display, and frames on the GPU. |
| `shade-probe.exe` | C++ | dev tool | A headless GDP client, for testing where spectre can't run. |

```
spectre-qt ──lobby (gdp/1, UDP 4442)──▶ shade.exe ── stdin/stdout ──▶ shade-session.exe
spectre ────session (gdp/1, UDP 47100+)──────────────────────────────▶ shade-session.exe
```

## shade.exe

`shade serve` runs the lobby (gdp-spec.md §4) in the foreground:

- Signs users in with their Windows password (`LogonUserW`, network
  logon): local accounts as `name`, domain ones as `DOMAIN\name` or a UPN.
  Every failure is `AUTH_FAILED`, after a 2 s delay.
- Offers one session type, `desktop`. A user's running session is
  reattached to; otherwise `shade-session -S` is started.
- Sends the session its secret and the port range
  (`proto/shade_control.proto`), takes back its port and certificate
  fingerprint, and redirects the client with a 30 s single-use token
  (§4.8; the "uid" is the RID of the user's SID).
- Keeps the host certificate in `%LOCALAPPDATA%\ghost\shade`;
  `shade fingerprint` prints it for clients to pin.
- Closing it ends its sessions: each is told through its stdin and gets
  5 s to close its viewer.

Until `ghost-wrds` exists, sessions start in `shade.exe`'s own Windows
session, as its user, so it serves only that user; anyone else is
refused with `SESSION_START_FAILED` after signing in.

`shade session-test` starts a session for the account it runs as, as
the lobby does after a sign-in, and prints `-p PORT -P CERT -t TOKEN`
for it: the session start and tokens, tested without a password.

## shade-session

Runs inside the session it streams, as that session's user. Under
`shade.exe` with `-S`; by hand with a fixed port and static token
(gdp-spec.md §6.11):

```
shade-session -l 47100 -t SECRET
spectre -h HOST -p 47100 -P FINGERPRINT -t SECRET
```

What it does now:

- Capture with DXGI Desktop Duplication (GDI as the fallback, or with
  `-g`), pointer shape and position sent separately.
- H.264 with x264 (software), keyframes on request and on reported loss.
- `color` capability: BT.709 when the client offers it, BT.601 otherwise.
- Keyboard (HID usages to scan codes, so the session's layout applies),
  absolute and relative pointer, buttons, wheel, through `SendInput`.
- One viewer, take-over, the pending-connection rules of §6.3.

Not yet: resolution changes, hardware encoders (NVENC, AMF, QSV), audio,
clipboard, file transfer, FEC, rate adaptation, the secure desktop (UAC,
lock screen), and the device redirections.

## Building

On Windows with Visual Studio 2022 (C++ workload), vcpkg and Rust:

```
cmake -S . -B build-shade -G Ninja ^
  -DCMAKE_TOOLCHAIN_FILE=%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake ^
  -DVCPKG_MANIFEST_DIR=%CD%\packaging\windows\shade ^
  -DVCPKG_TARGET_TRIPLET=x64-windows ^
  -DGHOST_BUILD_SHADE=ON -DGHOST_BUILD_CLIENT=OFF -DGHOST_BUILD_LAUNCHER=OFF
cmake --build build-shade --target shade-session shade-probe shade_token_test
ctest --test-dir build-shade -R shade

cd host\shade\service
cargo test
cargo build --release
copy target\release\shade.exe ..\..\..\build-shade\bin\
```

`shade.exe` looks for `shade-session.exe` next to itself
(`--session-exe` otherwise).

## Testing without a client machine

Through the lobby, as spectre-qt would (the password is read from the
environment, never the command line):

```
shade serve
set SHADE_PROBE_PASSWORD=...
shade-probe -h 127.0.0.1 -L 4442 -K <shade fingerprint> -u %USERNAME% -s 5
```

Straight to a session:

```
shade-session -l 47100 -t SECRET
shade-probe -h 127.0.0.1 -p 47100 -P FINGERPRINT -t SECRET -s 5 -o out.h264
```

`shade-probe` prints what the session accepted, the frames it received
and their rate, and writes the video as an Annex B `.h264` file.
