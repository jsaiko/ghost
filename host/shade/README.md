# The Windows host

ghost's host for Windows serves GDP sessions from Windows Server, several
users per host (RDSH-style), the way VMware Horizon serves Blast
sessions, without RDP in the display path. Its programs are named after
their Linux counterparts: `ghostd.exe` is the service (on Linux, ghostd
with ghostseat and ghostauth), and `shade.exe` streams a session (on
Linux, wraith). They are their own programs: the C++ shares only
`libgdp` with the rest of ghost, and `ghostd.exe` uses the Linux host's
portable Rust crates `gdpnet` (certificates, pins, sockets) and
`preauth` (limits on unauthenticated connections).

## Parts

| Part | Language | Status | What it does |
|---|---|---|---|
| `ghostd.exe` | Rust | working | The service: lobby, sign-in, session tokens, starting `shade`. |
| `shade.exe` | C++ | working | The session agent: captures, encodes and streams one session's desktop, injects input. |
| `ghost-wrds.dll` | C++ | experimental | RDS protocol provider: lets TermService create and sign in sessions for GDP connections. |
| `ghost-idd` | C++ | experimental | Indirect display driver in remote-session mode: each session's display, and frames on the GPU. |
| `ghost-audio.dll` | C++ | experimental | Remote Desktop audio endpoint enumerator: each session's speakers, whose sound shade sends, and its microphone, which the viewer's feeds. |
| `shade-probe.exe` | C++ | dev tool | A headless GDP client, for testing where spectre can't run. |

```
spectre-qt ──lobby (gdp/1, UDP 4442)──▶ ghostd.exe ── stdin/stdout ──▶ shade.exe
spectre ────session (gdp/1, UDP 47100+)───────────────────────────────▶ shade.exe
```

## ghostd.exe

`ghostd serve` runs the lobby (gdp-spec.md §4) in the foreground:

- Signs users in with their Windows password (`LogonUserW`, network
  logon): local accounts as `name`, domain ones as `DOMAIN\name` or a UPN.
  Every failure is `AUTH_FAILED`, after a 2 s delay.
- Limits connections that haven't signed in yet as sshd and the Linux
  ghostd do (`preauth`, docs/design/preauth.md), before the QUIC
  handshake: MaxStartups drops new ones at random from 10 open, all of
  them at 100 (`--max-startups`), and PerSourcePenalties refuses an
  address for a while after failed or abandoned logins
  (`--per-source-penalties`; a login Veil relays counts against the
  client's address, not Veil's).
- Offers one session type, `desktop`. A user's running session is
  reattached to; otherwise `shade -S` is started.
- Sends the session its secret and the port range
  (`proto/shade_control.proto`), takes back its port and certificate
  fingerprint, and redirects the client with a 30 s single-use token
  (§4.8; the "uid" is the RID of the user's SID).
- Keeps the host certificate in `%LOCALAPPDATA%\ghost\shade`;
  `ghostd fingerprint` prints it for clients to pin.
- Closing it ends its sessions: each is told through its stdin and gets
  5 s to close its viewer.

Under `ghostd serve`, sessions start in `ghostd.exe`'s own Windows session,
as its user, so it serves only that user; anyone else is refused with
`SESSION_START_FAILED` after signing in.

### The service

`ghostd install` (elevated) copies `ghostd.exe`, `shade.exe` and
their DLLs to `%ProgramFiles%\ghost\shade`, registers the `ghostd`
service there (LocalSystem, automatic start, restarted on failure), opens
the firewall for the lobby and session ports, and starts it. It takes the
same options as `serve`; run it again to update. `ghostd uninstall`
removes it all but the state in `%ProgramData%\ghost\shade` (the host
certificate, `ghostd.log`, and each session's log under `logs`).

As the service, ghostd serves every account that can sign in here, each
in a Windows session connected to GDP through `ghost-wrds`, with the
password they gave the lobby: a new one, or their disconnected one. The
service keeps that connection while their session runs. A running
session whose Windows session got disconnected is reconnected the same
way when they come back.

A session the user has under another protocol -- at the console, or one
an RDP or Horizon client connected last -- GDP can't reconnect:
TermService reconnects only a session of the protocol asking, and signs
the user in to a second one otherwise (Horizon can't either, and offers
to log it out). So the lobby lists it with `other_protocol` (gdp-spec.md
§4.6), spectre asks whether to log it out, losing unsaved work, and a
`SessionOpen` with `log_out_other` logs it out and starts a new session;
without it, the lobby refuses with `OTHER_PROTOCOL_SESSION`. ghost-wrds
marks its sessions with a client product id of its own ("GD",
`WTSClientProductId`), which is how ghostd tells a disconnected GDP
session from one RDP left. A session disconnected by its connection
breaking -- ghostd stopping, to be updated -- reads product id 0, as the
console's does, so ghostd also remembers the sessions it connected, by id
and logon time, in `gdp-sessions` in `%ProgramData%\ghost\shade`, and
forgets one logged out or taken over. The other way round, the console or another
client taking a GDP session ends the viewer, with `ENDED_BY_LOCAL_LOGIN`
(the console) or `TAKEN_OVER`. The host never streams a session where it's
connected; watching one alongside its user would be shadowing, which it
doesn't do yet.

`shade` runs as SYSTEM in the user's Windows session, as
Horizon's Blast worker does, and follows its input desktop: the viewer
sees and drives Windows's sign-in screens, the lock screen, UAC and
elevated windows. A new Windows session is streamed from the moment
TermService creates it, so the viewer watches Windows sign them in, as
an RDP client would; if Windows refuses after all, the viewer is closed
with `SESSION_START_FAILED`. Reconnecting a disconnected session, the
viewer is redirected once the user is back in it.

### Joining Veil

A host can join a Veil broker (gdp-spec.md §5, §13), as a Linux host does:
Veil then signs users in against its own accounts, lists the hosts each
may use, and relays their login to the host they pick. With a join token
from Veil's admin UI, elevated:

```
ghostd join veil.example --token <id>.<secret>:sha256:<fingerprint>   [--address HOST] [--broker-only]
Restart-Service ghostd
ghostd leave
```

`ghostd join` pins Veil's certificate from the token, introduces this host
with its host certificate, which Veil pins in turn, and writes
`broker.conf` beside the certificate in `%ProgramData%\ghost\shade`
(`--state-dir` for another). `--address` is where clients reach this
host's sessions directly, its DNS name by default. The service, when it
next starts, keeps a channel to Veil (`gdp-host/1`, `service/src/broker.rs`):
it dials out, so the host needs no inbound port for it, reconnects with
backoff when it drops, reports its sessions starting and ending and
viewers coming and going, and runs each login Veil relays through the
lobby's own exchange, with the client's address as Veil saw it. With
`--broker-only` (or `broker_only = true` in `broker.conf`) ghostd opens no
lobby of its own, so every login goes through Veil's entitlements.
`ghostd leave` tells Veil to forget the host and removes `broker.conf`.

## ghost-wrds

An RDS protocol provider, as Horizon's `vmwrdspp.dll` is: TermService
loads it for a WinStation of its own, `GDP-Tcp`, and treats each
connection it reports as a client to sign in. ghostd.exe opens one over
the provider's control pipe (`\\.\pipe\ghost-wrds`, SYSTEM and
Administrators only; the format is in `wrds/pipe_link.hpp`) with the
credentials it has checked, and TermService creates a session and signs
the user in, or reconnects their disconnected one, with no RDP client or
console. Closing the pipe disconnects the session; it stays signed in.

```
ghostd wrds install            (elevated; then restart TermService)
ghostd wrds test DOMAIN\user   (elevated; asks for the password)
ghostd wrds uninstall
```

Restarting TermService disconnects every RDP and Horizon session on the
host and stops the services that depend on it; `ghostd wrds install`
prints the commands. The provider logs every call TermService makes to
`%ProgramData%\ghost\wrds\wrds.log`, and `ghostd wrds test` shows them too.

Experimental. On Windows Server 2022 it signs a user in to a new
session, and reconnects them to their disconnected one, with no RDP or
kernel drivers, given these switches under `HKLM\SOFTWARE\ghost\wrds`,
read on every call (`wrds/config.hpp`): `InputHandles` = 1 and
`VideoHandle` = 1 (success with no handles; 0 is `E_NOTIMPL`, which
TermService won't create a session with), and `IddHardwareId` (the
remote-session IDD; TermService won't take a connection without one):
`ghost_remoteidd`, ghost-idd's (below), or Microsoft's
`RdpIdd_IndirectDisplay`, which gives a session no display output that
Desktop Duplication can capture. `SettingsGroups` overrides which connection settings it
offers, for experiments. What TermService turned out to need, which its
SDK doesn't say, is in the comments: `OnReady` before `AcceptConnection`,
licensing through `RequestClientLicense` (`wrds/license.hpp`), and no
credentials in `OnConnected` (`wrds/protocol_manager.cpp`).
`tests/wrds_test.cpp` runs it against a stand-in for TermService.

Each session gets a keyboard and mouse as an RDP one does, from Windows's
own `terminpt.sys` (`wrds/input_devices.hpp`): in `GetInputHandles`,
ghost-wrds creates the software devices `TS_INPT\TS_KBD` and
`TS_INPT\TS_MOU` for the session, hands TermService their input handles,
and passes their control handles to ghostd.exe, which copies them into
shade; the viewer's input goes in through them, as a real
keyboard's and mouse's. Without them a session has no mouse, and
Windows hides its pointer. Only TermService may open the devices, so
this needs no driver of ours. `InputHandles` is what `GetInputHandles`
answers if they can't be made.

Each session also gets Windows' own drive redirection, which shows the
viewer's shared folders as `\\tsclient\<name>` (below). TermService
opens the static channel `RDPDR` through `CreateVirtualChannel`, then
leaves it to the provider to register a channel with rdpdr.sys, as
umrdp.dll does for Windows' own RDP. ghost-wrds tells ghostd.exe
(`VIRTUAL_CHANNEL`), which makes a message-mode pipe of its own, one
PDU a message: it connects the server end to rdpdr.sys for the session
(IOCTL `0x38A803`; `0x38A80B` at sign-in, `0x38A807` when it goes) and
copies the other end into shade, the RDP client's side. rdpdr.sys takes
these IOCTLs only from TermService or UmRdpService (it checks their
service SIDs), so ghostd.exe makes them impersonating a copy of
TermService's token. The connect asks for no audio channel (0x200 in
its flags): without one rdpdr.sys fails the session, though the IOCTL
succeeds, and only its output (0 then) says so. The pipe ghost-wrds
answers TermService with goes unused. `DriveRedirection` = 0 turns it
off (and drive mapping with it, `fDisableCdm`); `ChannelByteMode` = 1
makes ghost-wrds' pipe a byte stream, for experiments.

## ghost-idd

The display of the sessions ghost-wrds creates: a UMDF indirect display
driver (IddCx 1.4) in remote-session mode (`idd/driver.cpp`). TermService
creates its device for each session, `SWD\RemoteDisplayEnum\ghost_remoteidd&SessionId_N`,
and it gives the session one monitor at 1920x1080 and takes the frames
Windows composes for it. The session then has a display output like a
console's, which shade captures with Desktop Duplication, on the
GPU (or WARP, with none). It logs to `%ProgramData%\ghost\idd\idd.log`
(writable by LocalService, which its host process runs as).

Building it needs the WDK, which CMake fetches into the build directory
as Microsoft's NuGet package. For testing, `tools/idd-package.ps1` signs
the package with a self-signed certificate and installs it; Windows takes
a user-mode driver from a trusted publisher with no test-signing mode, so
`-TrustCertificate` makes this machine trust that certificate. Then:

```
tools\idd-package.ps1 -Build build-shade -Version 0.1.0.1 -TrustCertificate -Install   (elevated)
reg add HKLM\SOFTWARE\ghost\wrds /v IddHardwareId /d ghost_remoteidd /f
```

The session is the size the viewer asks for (`SessionHello.displays`,
`ResolutionChange`; gdp-spec.md §7.2): shade passes it to the
service, which passes it to ghost-wrds, which hands it to the driver
(`IOCTL_GHOST_IDD_SET_SIZE`, `idd/ghost_idd_ioctl.h`) through the device
handle TermService gives it; the driver offers the size as a mode and
lays the session out at it, and the frames announce the new size. Under
`ghostd serve`, its own Windows session keeps its size. `shade-probe -r WxH -R WxH`
asks for sizes, in the hello and halfway through.

The viewer's scale (`DisplayDescriptor.scale`, gdp-spec.md §6.2) goes the
same way, in Windows's 25% steps from 100% to 500%, and 100% when the
viewer sends none: the driver lays the session out with it as the
monitor's scale factor (`MonitorScaleFactor`), as an RDP client's desktop
scale factor is. That is a hint, which Windows may override; shade
reports the scale Windows actually draws at (the monitor's effective DPI),
and announces it when it changes. Programs that don't follow DPI changes
keep their old size until restarted, as under RDP. `ClientScale` = 0 under
`HKLM\SOFTWARE\ghost\wrds` leaves sessions their own scale, as wraith's
`display.client_scale` does. `shade-probe -r WxH@1.5` asks for a scale too.

The pointer is a hardware cursor (`IddCxMonitorSetupHardwareCursor`): Windows
leaves it out of the frames, and the viewer draws it from the shape and
position shade sends, with no second, lagging copy in the picture.

Text copied on either side reaches the other's clipboard (`clipboard`,
gdp-spec.md §7.9; `session/clipboard/user_clipboard.hpp`). shade
never touches the clipboard itself: under the service it runs as SYSTEM,
and Windows shows SYSTEM a filtered clipboard, where a copy made through
OLE (Explorer's, Office's) is nothing but "DataObject". All clipboard
work is done by the clipboard helper (below), which runs as the user and
sees what their programs do: it watches the clipboard with a format
listener, sends shade each copy's text and files, and puts the
viewer's text on it as `CF_UNICODETEXT`. Before anyone has signed in
there is no clipboard sync: nothing on the sign-in screen is the user's
to copy.

Files go both ways too (`file` and `file-clipboard`, gdp-spec.md §7.12;
`session/files/`), as with wraith:

- What the viewer sends (a drop on spectre's window) goes to the user's
  Downloads folder: written to a hidden `.ghost-receiving-*` file there by
  a thread of its own, then renamed into place by handle without
  replacing anything (`name (1).ext` when the name is taken). A name
  Windows can't hold (`a:b`, `NUL`, a trailing dot) is refused, not
  changed. A transfer cancelled or cut off is deleted.
- What the user copies in Explorer (`CF_HDROP`) goes to the viewer as a
  `FileList`, folders' contents included, and each file is read when the
  viewer asks, on a thread of its own, paced so it never queues in front
  of the video.
- What the viewer copies can be pasted in the session: its list goes on
  the session's clipboard as Explorer's virtual files
  (`FILEGROUPDESCRIPTORW`, `FILECONTENTS`), and each file is fetched from
  the viewer as Explorer reads it.

shade runs as SYSTEM, and a path on the clipboard is anyone's to
choose, so every file operation is done impersonating the user signed in
to the session (`WTSQueryUserToken`, `session/files/user_token.hpp`):
the viewer reads only what the user could, and what it sends is theirs.
Before anyone has signed in, offers are refused. The virtual files can't
come from SYSTEM either -- Explorer reads them by calling into the
clipboard's object over COM -- so shade starts itself again as
the user, `shade -F`, a clipboard helper that holds the offer and
reads through shade over a pipe (`session/files/files_helper.hpp`,
`session/files/clipboard_helper.hpp`, `proto/shade_files.proto`). It is
started when the first viewer with `clipboard` comes, once someone is
signed in, and keeps running, so a copy made while no viewer is attached
is listed for the next; it is started again if it dies, and tied to
shade by a job object. `FileTransfer` =
0 under `HKLM\SOFTWARE\ghost\wrds` turns file transfer off for sessions
started afterwards.

The viewer's shared folders (`file-share`, spectre `-F`) are drives,
`\\tsclient\<name>` and "<name> on <viewer>" under This PC, through
Windows' drive redirection (`session/drives/`): Windows has no FUSE, but
an RDP session already shows its client's drives that way, served by
UmRdpService and rdpdr.sys, and shade plays the RDP client's part
([MS-RDPEFS], `rdpdr_client.hpp`) on the channel ghost-wrds opens for
it. Each shared folder is announced as a drive once the user is signed
in, and each request rdpdr.sys passes on is answered from the viewer by
`FileFetch` by `share_id` and path: names matched without regard to
case, listings kept 5 s, a file read on in order and asked again where a
read seeks to. The drives are read-only, as a share is: an open that
would write is refused as on a write-protected volume. They go when the
viewer does. The first viewer that shares names the drives for the
channel's life (RDPDR names its client once). Explorer lists a drive in
This PC only once something adds it there, which UmRdpService does for
RDP and shade does the same way for GDP (`explorer_drives.hpp`): a
folder shortcut class per drive in the user's classes, listed under
`Explorer\SessionInfo\<session>\MyComputer\Namespace`, both volatile,
and put back when Explorer resets that key as it starts. In a session
ghost-wrds connected, `file-share` is offered from the start: the
channel comes a moment after a viewer may attach, and what it shares
waits for it. Not under `ghostd serve`, or with `DriveRedirection` = 0.

Not yet: encoding from the swap chain here instead of capturing it again.

`ghostd session-test` starts a session for the account it runs as, as
the lobby does after a sign-in, and prints `-p PORT -P CERT -t TOKEN`
for it: the session start and tokens, tested without a password.

## ghost-audio

The audio devices of the sessions ghost-wrds creates: a custom Remote
Desktop audio endpoint enumerator, as Horizon's `vmwrdsaudio.dll` is
("Implementing a Custom Audio Endpoint Enumerator", Microsoft Learn).
ghost-wrds names it to TermService (`WTS_QUERY_AUDIOENUM_DLL`), and the
`GDP-Tcp` WinStation's `AudioEnumeratorDll` names it too; Windows's
audio service then loads it in every program of the session that uses
audio, and in the audio engine (`audiodg`), and the session has an
output device, "Remote Audio (Ghost)", and a recording device, "Remote
Microphone (Ghost)" (`audio/devices.cpp`). Without an answer, a session
has no audio device at all.

The device hands the engine its own endpoint (`IAudioOutputEndpointRT`,
`audio/render_endpoint.cpp`) and leaves everything else (`IAudioClient`,
volume, meters) to Windows (`E_NOINTERFACE`). The engine writes the
session's mix into it, 32-bit float at 48 kHz stereo, a 10 ms pass at a
time, and the endpoint copies each pass into a ring shade made
for the Windows session, `Global\ghost-audio-<session id>`
(`audio/audio_ring.h`); shade reads it and sends it to the
viewer as Opus (gdp-spec.md §10). While nothing plays the engine stops
the device, and nothing is sent.

The microphone is the same the other way (`IAudioInputEndpointRT`,
`audio/capture_endpoint.cpp`). A viewer that sends its microphone
(spectre's `-M`, gdp-spec.md §10.1) sends Opus packets, which
shade decodes, concealing short gaps, into a second ring,
`Global\ghost-mic-<session id>`, 32-bit float at 48 kHz mono. The
endpoint reads it while something in the session records, and keeps
about 30 ms behind the writer as a jitter buffer. It goes silent and
starts over when the ring runs dry, and skips ahead when it falls more
than 120 ms behind, as the viewer's clock drifts from the engine's. With
no viewer, or a muted one, it records silence.

It loads into other programs, so it has no dependencies beyond the
system's and the static CRT, and pins itself in the audio engine:
Windows would otherwise unload it under the endpoint it handed out. It
logs to `%ProgramData%\ghost\audio\audio.log` (writable by users,
LocalService and NetworkService, as everything that loads it runs as
one of them). `AudioPlayback` = 0 under `HKLM\SOFTWARE\ghost\wrds`
turns session audio off; `AudioCapture` = 0 takes the microphone away
(and shade stops offering `microphone`), for sessions started
afterwards; `AudioEnumeratorDll` names another enumerator (`rdpendp.dll`,
Windows's own, gives a device that plays nowhere).

**Chrome and Edge** play audio from a sandboxed process that loads only
Microsoft-signed DLLs, so no third-party audio enumerator (Citrix's and
Horizon's included) gets their sound. Turn their audio sandbox off with
the `AudioSandboxEnabled` policy, by Group Policy or on the host:

```
reg add HKLM\SOFTWARE\Policies\Google\Chrome /v AudioSandboxEnabled /t REG_DWORD /d 0 /f
reg add HKLM\SOFTWARE\Policies\Microsoft\Edge /v AudioSandboxEnabled /t REG_DWORD /d 0 /f
```

The browser picks it up when it next starts. Other programs play through
the device as they are.

**Microphone privacy**: Windows keeps programs from recording unless
the user's *Settings → Privacy → Microphone* lets them, and on Windows
Server a new profile starts with it off, so the microphone hears nothing,
however much the viewer sends. Turn it on per user, or for everyone with
the Group Policy *App Privacy → Let Windows apps access the microphone*
(`LetAppsAccessMicrophone` = 1, Force Allow).

Not yet: a signature (Microsoft asks for one, so
that protected processes can load it).

## shade

Runs inside the session it streams, as that session's user. Under
`ghostd.exe` with `-S`; by hand with a fixed port and static token
(gdp-spec.md §6.11):

```
shade -l 47100 -t SECRET
spectre -h HOST -p 47100 -P FINGERPRINT -t SECRET
```

What it does now:

- Capture with DXGI Desktop Duplication (GDI as the fallback, or with
  `-g`), pointer shape and position sent separately.
- H.264 with x264 (software), keyframes on request and on reported loss.
- Rate control (gdp-spec.md §7.5, `session/rate/`), wraith's
  (docs/design/transport-and-rate-control.md), written again for shade:
  the bitrate follows the viewer's reports of queuing delay, loss and
  what arrived, between the network profile's floor and the `-b`
  ceiling; an `AUTO` link is classified from the handshake's RTT and
  reclassified as it's measured (`NetworkProfileChanged`, which also
  moves refinement's settle time); video is paced at the path's measured
  rate; a frame due while the send backlog is past the profile's limit
  is skipped rather than queued; and repair keyframes are spaced by the
  profile (none on a LAN, 300 ms internet, 600 ms mobile).
- `fec` capability, forward error correction (§9.7): Reed-Solomon parity
  behind each frame, following the slice loss the viewer reports (none on
  a LAN until there is some, at least 5% internet, 15% mobile), with
  keyframes getting more; the encoder's share of the target is what the
  parity leaves. `Fec` under `HKLM\SOFTWARE\ghost\wrds` = 0 turns it off,
  1-100 fixes the parity at that percentage, for sessions started
  afterwards.
- `color` capability: BT.709 when the client offers it, BT.601 otherwise.
- `refine` capability, lossless refinement (gdp-spec.md §7.8,
  `session/refine/`): a still desktop converges to bit-exact while
  moving content stays on the video. The policy is wraith's
  (docs/design/refinement.md), written again for shade: 16 px tiles
  hashed every frame, sent once they have been still for 80 ms (150 ms
  on the internet profile, 250 ms mobile), Desktop Duplication's dirty
  and move rects as activity, a bandwidth budget of half the bitrate,
  layer-only payloads from an idle pump, lost layers repaired from
  loss reports, and `RefinePause`. x264 needs every frame read back
  anyway, so it costs a hash per tile and the tiles it sends; frame
  reads go through `TileSource`, so a hardware encoder's session could
  hash the texture on the GPU instead.
- Keyboard (HID usages to scan codes, so the session's layout applies),
  absolute and relative pointer, buttons, wheel, through `SendInput`.
- One viewer, take-over, the pending-connection rules of §6.3.
- The input desktop, followed: under the service (as SYSTEM), sign-in,
  the lock screen and UAC too.
- Audio: what the session plays on ghost-audio's device, as Opus (48 kHz
  stereo, 10 ms packets), in sessions ghost-wrds created.
- `microphone` capability: the viewer's microphone, decoded into
  ghost-audio's recording device, in the same sessions.
- `file` and `file-clipboard` capabilities: files both ways, as the
  session's user (above).
- The viewer's frame rate (`DisplayDescriptor.refresh_mhz`, §6.2): the
  hello's, or 60 Hz for none, and a `ResolutionChange`'s, to the nearest
  whole Hz from 30 to `-r` (60 by default), announced with
  `DisplaysChanged` and a keyframe. shade captures and encodes
  at it, whatever the output's size. ghost-idd's modes are all 60 Hz, which is as fast as x264 keeps
  up anyway (wraith caps its software encoder there too). The bitrate
  ceiling (`-b`) is 80 Mbit/s by default, as wraith's is.
- `DesktopState` (§7.13): `idle_inhibited` while a program holds the
  display awake (`ES_DISPLAY_REQUIRED`, as a playing video or a
  presentation asks), checked once a second. Windows keeps one execution
  state for the whole machine, so on a host with several users it is
  true while any session holds the display, and may keep a viewer's
  screen awake for someone else's video.
- Support reports, as `wraith --report`: run inside the session,
  `"%ProgramFiles%\ghost\shade\shade.exe" --report [DIRECTORY]`
  (in PowerShell, `& "$env:ProgramFiles\ghost\shade\shade.exe" --report`)
  writes `ghost-report-<date>-<time>.zip` (default: the desktop) with
  what the running shade negotiated and its rate control's state,
  the viewer's own report (`DiagnosticsRequest`, §7.11, 5 s to answer),
  that shade's recent log, the host's switches under
  `HKLM\SOFTWARE\ghost\wrds`, and the system, monitors and display
  adapters. It asks the running shade over
  `\.\pipe\ghost-shade-report-<session id>` (`session/report/`), which
  answers only a process in its own Windows session. Nothing is sent
  anywhere; the logs that cover the whole host (ghostd.exe's, ghost-wrds',
  ghost-idd's, ghost-audio's) stay with an administrator.

Not yet: hardware encoders (NVENC, AMF, QSV), frame rates above 60 Hz
(they need ghost-idd modes at them, and an encoder that keeps up), a
notification when files arrive, and the device redirections other than
drives.

## Building

On Windows with Visual Studio 2022 (C++ workload), vcpkg and Rust:

```
cmake -S . -B build-shade -G Ninja ^
  -DCMAKE_TOOLCHAIN_FILE=%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake ^
  -DVCPKG_MANIFEST_DIR=%CD%\packaging\windows\shade ^
  -DVCPKG_TARGET_TRIPLET=x64-windows ^
  -DGHOST_BUILD_SHADE=ON -DGHOST_BUILD_CLIENT=OFF -DGHOST_BUILD_LAUNCHER=OFF
cmake --build build-shade --target shade shade-probe ghost-wrds ghost-audio shade_token_test shade_refine_test wrds_test
ctest --test-dir build-shade -R "shade|wrds"

cd host\shade\service
cargo test
cargo build --release
copy target\release\ghostd.exe ..\..\..\build-shade\bin\
```

`ghostd.exe` looks for `shade.exe` next to itself
(`--session-exe` otherwise).

## Testing without a client machine

Through the lobby, as spectre-qt would (the password is read from the
environment, never the command line):

```
ghostd serve
set SHADE_PROBE_PASSWORD=...
shade-probe -h 127.0.0.1 -L 4442 -K <ghostd fingerprint> -u %USERNAME% -s 5
```

Straight to a session:

```
shade -l 47100 -t SECRET
shade-probe -h 127.0.0.1 -p 47100 -P FINGERPRINT -t SECRET -s 5 -o out.h264
```

`shade-probe` prints what the session accepted, the frames it received
and their rate, and writes the video as an Annex B `.h264` file. With
`-l` it offers lossless refinement and reports how much of the output
the overlay plane ends up covering exactly; `-Z` adds a pause and resume.

Rate control and FEC: `-e` offers `fec`, `-d PERCENT` drops that share
of the video and parity datagrams at random, and `-N lan|internet|mobile`
names the network profile; the probe reports the frames lost and those
rebuilt from parity, and `shade -v` logs each report's rate
decision. Dropped in the probe, the loss never reaches QUIC, so it moves
the parity and the repair keyframes but not the bitrate, and nothing on
loopback fills the send queue; the bitrate's response to a congested link
is untested here.

`-H HZ` asks for a frame rate in the hello and `-Y HZ` halfway through;
the probe answers a `DiagnosticsRequest` (so `--report` run meanwhile
gets a `client.txt`) and prints each `DesktopState`.

File transfer: `-f FILE` sends a file to the session, `-G DIR` fetches
the files the session's clipboard holds into `DIR`, and `-C FILE` copies
a file on the viewer's side, which a paste in the session then reads
from the probe. Paste from a real Explorer window to check the last:
a paste run from an elevated process (an elevated PowerShell's
`Shell.Application`) never asks for the files' contents, and an elevated
process can't reach Explorer's windows to paste through them.
