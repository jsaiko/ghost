// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// shade: the session agent of ghost's Windows host, as wraith is of the
// Linux one. Streams the desktop of the session it runs in to one spectre
// viewer and injects that viewer's input.
//
// Two ways to run:
//  - by hand, with a fixed port and a static token (gdp-spec.md §6.11);
//  - under ghostd.exe (-S), which sends the session secret and a port range
//    over stdin, takes the port and certificate fingerprint back on
//    stdout, and mints the single-use tokens (§4.8) its lobby hands out.

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "gdp/clock.hpp"
#include "gdp/error_codes.hpp"
#include "gdp/fec.hpp"
#include "gdp/refine.hpp"
#include "gdp/version.hpp"
#include "session.pb.h"
#include "session/audio/audio_pipeline.hpp"
#include "session/audio/microphone.hpp"
#include "session/clipboard/user_clipboard.hpp"
#include "session/files/clipboard_helper.hpp"
#include "session/files/files_helper.hpp"
#include "session/files/session_files.hpp"
#include "session/files/user_token.hpp"
#include "session/input/input_injector.hpp"
#include "session/report/report_cli.hpp"
#include "session/report/report_server.hpp"
#include "session/service_channel.hpp"
#include "session/session_cert.hpp"
#include "session/session_server.hpp"
#include "session/token.hpp"
#include "session/video_pipeline.hpp"

#include <windows.h>

#include <powerbase.h>
#include <shellscalingapi.h>
#include <timeapi.h>
#include <wtsapi32.h>

#include <openssl/crypto.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace {

std::atomic<bool> g_stop{false};
// What the viewer is closed with when this ends: SESSION_ENDED, or the code
// of the service's SessionEnd.
std::atomic<uint64_t> g_end_code{(uint64_t)gdp::ErrorCode::kSessionEnded};

// Set once the viewer has been told the session ended (or there was none).
HANDLE g_viewer_closed = nullptr;
// How long Windows may be kept waiting for that while it ends the session.
constexpr DWORD kViewerCloseMs = 5000;
// How often whether the desktop holds the display awake is checked.
constexpr uint64_t kIdleCheckUs = 1'000'000;

// AudioCapture DWORD under ghost-wrds's key: whether sessions get a
// microphone, as ghost-audio.dll reads it (audio/devices.cpp). 1, the
// default, or 0.
bool audio_capture_enabled() {
	DWORD v = 1;
	DWORD size = sizeof v;
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ghost\\wrds", L"AudioCapture", RRF_RT_REG_DWORD, nullptr, &v,
			&size) != ERROR_SUCCESS) {
		return true;
	}
	return v != 0;
}

// ClientScale DWORD under ghost-wrds's key: whether the session takes the
// viewer's scale with its size (gdp-spec.md §6.2), as wraith's
// display.client_scale. 1, the default, or 0 to leave the session's own.
bool client_scale_enabled() {
	DWORD v = 1;
	DWORD size = sizeof v;
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ghost\\wrds", L"ClientScale", RRF_RT_REG_DWORD, nullptr, &v,
			&size) != ERROR_SUCCESS) {
		return true;
	}
	return v != 0;
}

// FileTransfer DWORD under ghost-wrds's key: whether viewers may send files
// to the session and take the files copied in it (gdp-spec.md §7.12). 1,
// the default, or 0.
bool file_transfer_enabled() {
	DWORD v = 1;
	DWORD size = sizeof v;
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ghost\\wrds", L"FileTransfer", RRF_RT_REG_DWORD, nullptr, &v,
			&size) != ERROR_SUCCESS) {
		return true;
	}
	return v != 0;
}

// Fec DWORD under ghost-wrds's key: forward error correction for the video
// (gdp-spec.md §9.7), as wraith's network.fec. Absent, parity follows the
// viewer's loss; 0 sends none (and "fec" isn't offered); 1-100 always sends
// that many percent.
void fec_setting(shade::FecController::Mode *mode, double *fixed_ratio) {
	DWORD v = 0;
	DWORD size = sizeof v;
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ghost\\wrds", L"Fec", RRF_RT_REG_DWORD, nullptr, &v, &size) !=
		ERROR_SUCCESS) {
		*mode = shade::FecController::Mode::kAuto;
	} else if (v == 0) {
		*mode = shade::FecController::Mode::kOff;
	} else {
		*mode = shade::FecController::Mode::kFixed;
		*fixed_ratio = std::min<DWORD>(v, 100) / 100.0;
	}
}

// Whether a program holds the display awake (SetThreadExecutionState's or a
// power request's ES_DISPLAY_REQUIRED: a video playing, a presentation), for
// DesktopState (gdp-spec.md §7.13). Windows keeps one execution state for
// the whole machine, so on a host with several users this is true while any
// of their sessions holds it: a hint that may keep a viewer's display awake
// for someone else's video.
bool display_required() {
	EXECUTION_STATE state = 0;
	if (CallNtPowerInformation(SystemExecutionState, nullptr, 0, &state, sizeof state) != 0) {
		return false;
	}
	return (state & ES_DISPLAY_REQUIRED) != 0;
}

// The scale Windows draws the monitor showing `output` at: its effective
// DPI over 96. This process is per-monitor DPI aware, so it's the real one.
double monitor_scale(const RECT &output) {
	HMONITOR monitor = MonitorFromRect(&output, MONITOR_DEFAULTTOPRIMARY);
	UINT dpi_x = 0;
	UINT dpi_y = 0;
	if (FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y)) || dpi_x == 0) {
		return 1.0;
	}
	return dpi_x / 96.0;
}

BOOL WINAPI on_console_ctrl(DWORD) {
	g_stop = true;
	return TRUE;
}

// The WinStation this process's Windows session is connected through:
// "Console", "RDP-Tcp#3", ghost-wrds's "GDP-Tcp#5" ... Empty if unknown.
std::wstring winstation_name() {
	wchar_t *name = nullptr;
	DWORD size = 0;
	if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSWinStationName, &name,
			&size) ||
		!name) {
		return {};
	}
	std::wstring result = name;
	WTSFreeMemory(name);
	return result;
}

// Whether `winstation` is one of ghost-wrds's connections.
bool is_gdp_winstation(const std::wstring &winstation) {
	static const wchar_t kGdp[] = L"GDP-Tcp";
	const size_t n = wcslen(kGdp);
	return winstation.size() >= n && _wcsnicmp(winstation.c_str(), kGdp, n) == 0 &&
		(winstation.size() == n || winstation[n] == L'#');
}

// Whether ghost-wrds gives a GDP session's RDPDR a channel: its
// DriveRedirection switch (wrds/config.hpp), on unless set to 0.
bool wrds_drive_redirection() {
	DWORD value = 1;
	DWORD size = sizeof value;
	RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ghost\\wrds", L"DriveRedirection", RRF_RT_REG_DWORD, nullptr, &value,
		&size);
	return value != 0;
}

// Set when this session is GDP's (ghost-wrds connected it): it ends if the
// console or an RDP or Horizon client takes it, as they can at any time.
std::atomic<bool> g_end_on_take_over{false};

LRESULT CALLBACK on_end_session(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
	// Windows connected the session somewhere: ghost-wrds reconnecting it,
	// or the console or another client taking it from the viewer, who is
	// closed then, as an RDP client taken over is disconnected.
	if (msg == WM_WTSSESSION_CHANGE && (wparam == WTS_CONSOLE_CONNECT || wparam == WTS_REMOTE_CONNECT) &&
		g_end_on_take_over) {
		std::wstring winstation = winstation_name();
		if (!winstation.empty() && !is_gdp_winstation(winstation)) {
			const bool console = wparam == WTS_CONSOLE_CONNECT;
			SHADE_LOG_INFO("the session was taken over %s (%ls); ending",
				console ? "at the console" : "by another client", winstation.c_str());
			g_end_code = (uint64_t)(console ? gdp::ErrorCode::kEndedByLocalLogin : gdp::ErrorCode::kTakenOver);
			g_stop = true;
		}
		return 0;
	}
	// wparam: the session is ending (no program cancelled it).
	if (msg == WM_ENDSESSION && wparam) {
		SHADE_LOG_INFO("Windows is ending the session (%s); ending",
			(lparam & ENDSESSION_LOGOFF) ? "the user signed out" : "shutting down");
		g_stop = true;
		// Windows may kill this process as soon as this returns: not before
		// the viewer has been told.
		WaitForSingleObject(g_viewer_closed, kViewerCloseMs);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

// Signing out of Windows ends its session, and this process with it: as a
// SYSTEM process in the session it is killed outright, and the viewer is
// left on a connection gone silent. Windows tells the session's windows
// (WM_ENDSESSION) as it starts to close the user's programs, before that:
// end then, closing the viewer with SESSION_ENDED. WTS_SESSION_LOGOFF comes
// too late, after the kill. It takes a top-level window -- a message-only
// one hears no such broadcast -- hidden, on a thread of its own: the
// threads that follow the input desktop must own none. In a GDP session
// the window also hears the session being connected elsewhere.
void end_on_sign_out() {
	std::thread([] {
		WNDCLASSW wc{};
		wc.lpfnWndProc = on_end_session;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"shade";
		RegisterClassW(&wc);
		HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"shade", WS_POPUP, 0, 0, 0, 0,
			nullptr, nullptr, wc.hInstance, nullptr);
		if (!hwnd) {
			SHADE_LOG_ERROR("cannot watch for signing out: %lu", GetLastError());
			return;
		}
		if (g_end_on_take_over && !WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION)) {
			SHADE_LOG_ERROR("cannot watch for the session being taken over: %lu", GetLastError());
		}
		MSG msg;
		while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
			DispatchMessageW(&msg);
		}
	}).detach();
}

void usage() {
	fprintf(stderr,
		"usage: shade -l PORT [-t TOKEN] [options]\n"
		"       shade -S [options]\n"
		"       shade --report [DIRECTORY]\n"
		"\n"
		"Streams this Windows session to one spectre client. With -l, without a\n"
		"lobby (gdp-spec.md 6.11), the token from -t or SHADE_TOKEN; with -S, as\n"
		"started by ghostd.exe, which sends its settings on stdin. --report, run in\n"
		"the session, writes a support report (default: to the desktop).\n"
		"\n"
		"  -l PORT     UDP port to listen on\n"
		"  -t TOKEN    static token the client must present\n"
		"  -S          run under ghostd.exe\n"
		"  -c CERT     PEM certificate (default: a throwaway one, generated)\n"
		"  -k KEY      PEM private key for -c\n"
		"  -b MBPS     video bitrate ceiling, Mbit/s (default 80)\n"
		"  -r FPS      highest frame rate a viewer may ask for (default 60)\n"
		"  -g          capture with GDI, never Desktop Duplication\n"
		"  -v          verbose logging\n");
}

bool parse_int(const char *s, int lo, int hi, int *out) {
	char *end = nullptr;
	long v = strtol(s, &end, 10);
	if (!end || *end || v < lo || v > hi) {
		return false;
	}
	*out = (int)v;
	return true;
}

} // namespace

int main(int argc, char **argv) {
	// A support report (session/report/report_cli.hpp), run by the user in
	// the session: `--report [directory]`.
	if (argc >= 2 && strcmp(argv[1], "--report") == 0) {
		return shade::run_report_mode(argc >= 3 ? argv[2] : nullptr);
	}
	// The clipboard helper (session/files/files_helper.hpp), which
	// shade starts as the session's user: `-F IN OUT [-v]`, the
	// pipe handles it inherited.
	if (argc >= 4 && strcmp(argv[1], "-F") == 0) {
		shade::log_init(argc >= 5 && strcmp(argv[4], "-v") == 0 ? shade::LogLevel::Debug : shade::LogLevel::Info);
		HANDLE in = (HANDLE)(uintptr_t)_strtoui64(argv[2], nullptr, 10);
		HANDLE out = (HANDLE)(uintptr_t)_strtoui64(argv[3], nullptr, 10);
		return shade::run_files_helper(in, out);
	}

	int port = 0;
	int mbps = 80; // wraith's encode.max_bitrate_mbps
	int fps = 60;
	bool force_gdi = false;
	bool verbose = false;
	bool managed = false;
	std::string token;
	std::string cert_file;
	std::string key_file;

	for (int i = 1; i < argc; ++i) {
		std::string a = argv[i];
		auto value = [&]() -> const char * { return i + 1 < argc ? argv[++i] : nullptr; };
		const char *v = nullptr;
		if (a == "-l" && (v = value()) && parse_int(v, 1, 65535, &port)) {
		} else if (a == "-t" && (v = value())) {
			token = v;
		} else if (a == "-S") {
			managed = true;
		} else if (a == "-c" && (v = value())) {
			cert_file = v;
		} else if (a == "-k" && (v = value())) {
			key_file = v;
		} else if (a == "-b" && (v = value()) && parse_int(v, 1, 1000, &mbps)) {
		} else if (a == "-r" && (v = value()) && parse_int(v, 10, 240, &fps)) {
		} else if (a == "-g") {
			force_gdi = true;
		} else if (a == "-v") {
			verbose = true;
		} else {
			usage();
			return 2;
		}
	}
	if (!managed && token.empty()) {
		char *env = nullptr;
		size_t len = 0;
		if (_dupenv_s(&env, &len, "SHADE_TOKEN") == 0 && env) {
			token = env;
			free(env);
			_putenv_s("SHADE_TOKEN", "");
		}
	}
	if ((managed ? (port || !token.empty()) : (!port || token.empty())) ||
		cert_file.empty() != key_file.empty()) {
		usage();
		return 2;
	}
	shade::log_init(verbose ? shade::LogLevel::Debug : shade::LogLevel::Info);

	// Under the service: its settings first. Every failure from here on is
	// reported back to it before exiting, so the lobby can tell the client.
	std::unique_ptr<shade::ServiceChannel> service;
	shade::control::SessionInit init;
	auto fail = [&](gdp::ErrorCode code, const std::string &message) {
		SHADE_LOG_ERROR("%s", message.c_str());
		if (service) {
			shade::control::SessionToService msg;
			msg.mutable_failed()->set_code((uint32_t)code);
			msg.mutable_failed()->set_message(message);
			service->send(msg);
		}
		return 1;
	};
	std::unique_ptr<shade::TokenVerifier> verifier;
	if (managed) {
		service = std::make_unique<shade::ServiceChannel>();
		std::string error;
		if (!service->read_init(&init, &error)) {
			SHADE_LOG_ERROR("%s", error.c_str());
			return 1;
		}
		// The account it's for, which as SYSTEM it doesn't run as.
		std::optional<uint32_t> rid =
			init.user_rid() ? std::optional<uint32_t>(init.user_rid()) : shade::current_user_rid();
		if (init.session_secret().size() != 32 || !rid || init.port_count() == 0 ||
			init.port_base() + init.port_count() > 65536) {
			return fail(gdp::ErrorCode::kSessionStartFailed, "unusable SessionInit from the service");
		}
		std::vector<uint8_t> secret(init.session_secret().begin(), init.session_secret().end());
		verifier = std::make_unique<shade::TokenVerifier>(secret, *rid);
		SHADE_LOG_INFO("started by ghostd.exe for session type \"%s\"", init.session_type().c_str());
	}

	// Per-monitor DPI awareness: capture and input work in physical pixels.
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	timeBeginPeriod(1);
	SetConsoleCtrlHandler(on_console_ctrl, TRUE);
	g_viewer_closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	// Under the service, in a session ghost-wrds connected; not under `ghostd
	// serve`, which streams its own session wherever it's connected.
	if (managed) {
		std::wstring winstation = winstation_name();
		g_end_on_take_over = is_gdp_winstation(winstation);
		SHADE_LOG_INFO("Windows session connected through %ls", winstation.empty() ? L"(unknown)" : winstation.c_str());
	}
	end_on_sign_out();

	shade::SessionCert cert;
	std::string error;
	if (cert_file.empty()) {
		wchar_t temp[MAX_PATH];
		GetTempPathW(MAX_PATH, temp);
		std::wstring dir = std::wstring(temp) + L"shade-" + std::to_wstring(GetCurrentProcessId());
		if (!shade::generate_session_cert(dir, &cert, &error)) {
			return fail(gdp::ErrorCode::kSessionStartFailed, error);
		}
	} else if (!shade::load_session_cert(cert_file, key_file, &cert, &error)) {
		return fail(gdp::ErrorCode::kSessionStartFailed, error);
	}

	shade::VideoPipeline pipeline;
	shade::VideoPipeline::Config pc;
	pc.fps = fps;
	pc.bitrate_bps = (uint32_t)mbps * 1'000'000u;
	pc.force_gdi = force_gdi;
	if (!pipeline.start(pc, &error)) {
		cert.remove_files();
		return fail(gdp::ErrorCode::kSessionStartFailed, "cannot capture this session: " + error);
	}

	shade::InputInjector injector;
	injector.set_output_rect(pipeline.output_rect());

	shade::SessionServer::Config sc;
	if (managed) {
		sc.validate_token = [&verifier](const std::string &presented) {
			return verifier->verify(presented, (int64_t)time(nullptr));
		};
	} else {
		sc.validate_token = [token](const std::string &presented) {
			return presented.size() == token.size() &&
				   CRYPTO_memcmp(presented.data(), token.data(), token.size()) == 0;
		};
	}
	sc.host_user = !init.user_name().empty() ? init.user_name() : shade::current_user_name();
	sc.host_name = shade::computer_name();
	sc.bitrate_ceiling_bps = pc.bitrate_bps;
	sc.client_scale = client_scale_enabled();
	sc.max_refresh_hz = (uint32_t)fps;

	// The session's audio (gdp-spec.md §10): its output device, "Remote
	// Audio (Ghost)", which ghost-audio.dll gives only the sessions
	// ghost-wrds creates -- so only a session the service started has any.
	shade::AudioPipeline audio;
	if (managed) {
		if (audio.open(&error)) {
			sc.audio = audio.format();
		} else {
			SHADE_LOG_INFO("no audio: %s", error.c_str());
		}
	}
	// And its microphone (§10.1), "Remote Microphone (Ghost)", the same
	// DLL's -- unless AudioCapture under ghost-wrds's key is 0, which takes
	// the device away and so the offer.
	shade::Microphone microphone;
	if (managed && audio_capture_enabled()) {
		if (microphone.open(&error)) {
			sc.microphone = microphone.format();
			sc.capabilities.push_back(gdp::kCapabilityMicrophone);
		} else {
			SHADE_LOG_INFO("no microphone: %s", error.c_str());
		}
	}

	// Lossless refinement (gdp-spec.md §7.8): every frame is read back for
	// x264 anyway, so the layer costs a hash per tile and the tiles it sends.
	sc.capabilities.push_back(gdp::kCapabilityRefine);

	// Forward error correction (gdp-spec.md §9.7), unless Fec is 0.
	fec_setting(&sc.fec_mode, &sc.fec_fixed_ratio);
	if (sc.fec_mode != shade::FecController::Mode::kOff) {
		sc.capabilities.push_back(gdp::kCapabilityFec);
	} else {
		SHADE_LOG_INFO("no fec: Fec is 0");
	}

	// Text copied either side (gdp-spec.md §7.9), read and written by the
	// clipboard helper as the session's user (files/clipboard_helper.hpp),
	// from the first viewer with "clipboard" on, once someone is signed in.
	// Until then there is nothing that is the user's to copy.
	shade::SessionUser session_user;
	shade::UserClipboard clipboard;
	shade::ClipboardHelper clipboard_helper([&session_user] { return session_user.token(); },
		[&clipboard](const shade::files::ClipboardChanged &now) { clipboard.changed(now); });
	sc.capabilities.push_back(gdp::kCapabilityClipboard);

	// Files both ways (gdp-spec.md §7.12), done as the session's user
	// (files/user_token.hpp): what the viewer sends goes to their Downloads,
	// what they copy in Explorer goes to the viewer, and with the clipboard,
	// the viewer's own copies can be pasted here.
	// The viewer's shared folders are drives, \\tsclient\<name>, through
	// Windows' drive redirection (drives/drives.hpp), once ghostd.exe passes
	// the channel ghost-wrds opened for it: "file-share" is offered to the
	// viewers that come while it is open, or coming. Declared before `files`, which
	// reads for it, to outlive it.
	shade::Drives drives;
	// In a session ghost-wrds connected, the channel comes just after a
	// viewer may attach: "file-share" is offered from the start.
	if (g_end_on_take_over && wrds_drive_redirection()) {
		drives.expect_channel();
	}
	std::mutex channel_mutex;
	HANDLE pending_channel = nullptr; // from the service's thread, under channel_mutex
	std::unique_ptr<shade::SessionFiles> files;
	shade::SessionServer *server_ptr = nullptr;
	if (file_transfer_enabled()) {
		sc.capabilities.push_back(gdp::kCapabilityFile);
		sc.capabilities.push_back(gdp::kCapabilityFileClipboard);
		sc.capabilities.push_back(gdp::kCapabilityFileShare);
	} else {
		SHADE_LOG_INFO("no file transfer: FileTransfer is 0");
	}

	auto report_viewer = [&](bool attached) {
		if (service) {
			shade::control::SessionToService msg;
			msg.mutable_viewer()->set_attached(attached);
			service->send(msg);
		}
	};
	shade::SessionServer::Hooks hooks;
	hooks.viewer_attached = [&](const shade::SessionServer::ViewerTerms &terms) {
		injector.set_output_rect(pipeline.output_rect());
		shade::VideoPipeline::ViewerTerms video;
		video.matrix = terms.bt709 ? shade::YuvMatrix::Bt709 : shade::YuvMatrix::Bt601;
		video.refine = terms.refine;
		video.network_profile = terms.network_profile;
		pipeline.set_active(true, video);
		audio.set_encoding(true);
		if (terms.clipboard) {
			clipboard_helper.want();
		}
		if (terms.file) {
			files = std::make_unique<shade::SessionFiles>(server_ptr, &session_user, &clipboard_helper, &drives,
				terms, clipboard.current_files());
		}
		if (terms.file_share) {
			drives.viewer_attached(terms.client_name);
		}
		report_viewer(true);
	};
	hooks.viewer_detached = [&] {
		files.reset();
		drives.viewer_left();
		pipeline.set_active(false);
		audio.set_encoding(false);
		injector.release_all();
		report_viewer(false);
	};
	hooks.keyframe_requested = [&] { pipeline.request_keyframe(); };
	hooks.bitrate_changed = [&](uint32_t bitrate_bps) { pipeline.set_bitrate(bitrate_bps); };
	hooks.network_profile_changed = [&](int profile) { pipeline.set_network_profile(profile); };
	hooks.refine_paused = [&](bool paused) { pipeline.set_refine_paused(paused); };
	hooks.frames_lost = [&](const std::vector<uint64_t> &seqs, bool unknown) { pipeline.frames_lost(seqs, unknown); };
	hooks.resize_requested = [&](uint32_t w, uint32_t h, uint32_t refresh_mhz, uint32_t scale_percent) {
		// Only the service can resize the Windows session, and only one it
		// had TermService create; started by hand, the output stays as is.
		if (!service) {
			return false;
		}
		shade::control::SessionToService msg;
		msg.mutable_resize()->set_width(w);
		msg.mutable_resize()->set_height(h);
		msg.mutable_resize()->set_refresh_mhz(refresh_mhz);
		msg.mutable_resize()->set_scale_percent(scale_percent);
		service->send(msg);
		return true;
	};
	hooks.logout_requested = [&] {
		// The service logs the Windows session off once this process has
		// closed the viewer (SESSION_ENDED) and exited. Started by hand,
		// it runs in the Windows session of whoever started it, which is
		// not the viewer's to end.
		if (!service) {
			SHADE_LOG_INFO("the viewer asked to log out; not supported by a directly started session");
			return;
		}
		SHADE_LOG_INFO("the viewer asked to log out; ending the session");
		shade::control::SessionToService msg;
		msg.mutable_logout();
		service->send(msg);
		g_stop = true;
	};
	hooks.output_size = [&](int *w, int *h) { pipeline.output_size(w, h); };
	hooks.frame_rate_changed = [&](uint32_t hz) { pipeline.set_fps((int)hz); };
	hooks.output_scale = [&] { return monitor_scale(pipeline.output_rect()); };
	hooks.clipboard_received = [&](const std::string &text) { clipboard_helper.set_text(text); };
	hooks.clipboard_text = [&] { return clipboard.current(); };
	hooks.stream_opened = [&](std::unique_ptr<gdp::Stream> stream) {
		if (files) {
			files->add_stream(std::move(stream));
		}
	};
	hooks.file_list_received = [&](const gdp::session::FileList &list) {
		if (files) {
			files->client_list(list);
		}
	};
	hooks.file_share_available = [&] { return drives.available(); };
	hooks.file_share_received = [&](const gdp::session::FileShare &share) { drives.share(share); };
	hooks.microphone_reset = [&] { microphone.reset(); };
	hooks.microphone_packet = [&](uint16_t seq, const uint8_t *data, size_t len) {
		microphone.on_packet(seq, data, len);
	};
	hooks.input = [&](const gdp::session::InputEnvelope &env) {
		if (env.has_key()) {
			injector.key(env.key().hid_usage(), env.key().state() == gdp::session::KEY_STATE_PRESSED);
		} else if (env.has_pointer_motion()) {
			const auto &m = env.pointer_motion();
			injector.pointer_motion(m.dx(), m.dy(), m.absolute());
		} else if (env.has_pointer_button()) {
			const auto &b = env.pointer_button();
			injector.pointer_button(b.button(), b.state() == gdp::session::KEY_STATE_PRESSED);
		} else if (env.has_pointer_axis()) {
			injector.pointer_axis(env.pointer_axis().horizontal(), env.pointer_axis().vertical());
		}
	};

	// Declared first, so it outlives the server: a DiagnosticsRequest it
	// asked for answers into it.
	shade::ReportServer reports;
	shade::SessionServer server(sc, hooks);
	server_ptr = &server;
	if (managed) {
		// The first free port of the range: another session may hold the rest.
		port = 0;
		for (uint32_t p = init.port_base(); p < init.port_base() + init.port_count(); ++p) {
			bool in_use = false;
			if (server.listen((uint16_t)p, cert.cert_file, cert.key_file, &in_use)) {
				port = (int)p;
				break;
			}
			if (!in_use) {
				pipeline.stop();
				cert.remove_files();
				return fail(gdp::ErrorCode::kSessionStartFailed, "cannot listen on UDP port " + std::to_string(p));
			}
		}
		if (!port) {
			pipeline.stop();
			cert.remove_files();
			return fail(gdp::ErrorCode::kHostFull, "every session port is taken");
		}
	} else {
		bool in_use = false;
		if (!server.listen((uint16_t)port, cert.cert_file, cert.key_file, &in_use)) {
			SHADE_LOG_ERROR("cannot listen on UDP port %d%s", port, in_use ? ": already in use" : "");
			pipeline.stop();
			cert.remove_files();
			return 1;
		}
	}

	int w = 0;
	int h = 0;
	pipeline.output_size(&w, &h);
	SHADE_LOG_INFO("listening on UDP port %d, streaming %dx%d at up to %d fps and %d Mbit/s", port, w, h, fps, mbps);
	SHADE_LOG_INFO("certificate fingerprint %s", cert.sha256.c_str());
	// `shade --report`, run in this session, asks through it.
	reports.start();
	if (service) {
		shade::control::SessionToService msg;
		msg.mutable_ready()->set_port((uint32_t)port);
		msg.mutable_ready()->set_cert_sha256(cert.sha256);
		service->send(msg);
		service->watch([](const shade::control::SessionEnd *end) {
			if (end) {
				SHADE_LOG_INFO("ghostd.exe ended the session: %s", end->message().c_str());
				g_end_code = end->code();
			} else {
				SHADE_LOG_INFO("ghostd.exe closed the channel; ending");
			}
			g_stop = true;
		},
		[&injector](const shade::control::SessionInput &input) {
			injector.set_devices((HANDLE)(uintptr_t)input.keyboard(), (HANDLE)(uintptr_t)input.mouse());
		},
		[&](const shade::control::SessionChannel &channel) {
			HANDLE h = (HANDLE)(uintptr_t)channel.handle();
			if (channel.name() != "RDPDR" || !h) {
				CloseHandle(h);
				return;
			}
			// For the session's thread, which owns the drives.
			std::lock_guard<std::mutex> lock(channel_mutex);
			if (pending_channel) {
				CloseHandle(pending_channel);
			}
			pending_channel = h;
		});
	} else {
		fprintf(stderr, "\nconnect with:\n  spectre -h %s -p %d -P %s -t <token>\n\n", sc.host_name.c_str(), port,
			cert.sha256.c_str());
	}

	shade::CursorImage last_shape;
	bool cursor_hidden = false;
	uint64_t next_idle_check_us = 0;
	while (!g_stop) {
		WaitForSingleObject(pipeline.event_handle(), 2);
		server.poll();
		// Rate control's frame gate, for the frames the pipeline encodes next.
		server.frames_skipped(pipeline.take_frames_skipped());
		pipeline.set_send_allowed(server.video_gate_open());
		reports.poll(server);
		// DesktopState (gdp-spec.md §7.13): a change may be reported a little late.
		if (uint64_t now = gdp::monotonic_us(); now >= next_idle_check_us) {
			next_idle_check_us = now + kIdleCheckUs;
			server.set_idle_inhibited(display_required());
		}
		// The clipboard helper started, or started again if it died: it
		// tells what the clipboard holds as it starts.
		clipboard_helper.poll();
		std::string copied;
		if (clipboard.take_change(&copied)) {
			server.send_clipboard(copied);
		}
		std::vector<std::string> copied_files;
		if (clipboard.take_files_change(&copied_files) && files) {
			files->copied_files_changed(copied_files);
		}
		if (files) {
			files->poll();
		}
		{
			std::lock_guard<std::mutex> lock(channel_mutex);
			if (pending_channel) {
				drives.set_channel(pending_channel);
				pending_channel = nullptr;
			}
		}
		shade::AudioPipeline::Packet packet;
		while (audio.pop(&packet)) {
			server.send_audio(packet.data, packet.capture_us);
		}
		shade::PipelineEvent ev;
		while (pipeline.pop(&ev)) {
			switch (ev.kind) {
			case shade::PipelineEvent::Kind::kVideo:
				server.send_video_frame(ev.data, ev.keyframe, ev.capture_us, ev.width, ev.height, ev.seq,
					ev.layer_only);
				injector.set_output_rect(pipeline.output_rect());
				break;
			case shade::PipelineEvent::Kind::kCursorShape:
				if (ev.cursor.width == 0) {
					cursor_hidden = true;
				} else {
					last_shape = ev.cursor;
					cursor_hidden = false;
				}
				server.send_cursor_shape(ev.cursor);
				break;
			case shade::PipelineEvent::Kind::kCursorPosition:
				if (cursor_hidden && last_shape.width) {
					cursor_hidden = false;
					server.send_cursor_shape(last_shape);
				}
				server.send_cursor_position(ev.x, ev.y);
				break;
			}
		}
	}

	SHADE_LOG_INFO("stopping");
	server.close_viewer(g_end_code);
	server.poll();
	SetEvent(g_viewer_closed);
	if (service) {
		shade::control::SessionToService msg;
		msg.mutable_ending()->set_code((uint32_t)g_end_code);
		service->send(msg);
	}
	// Partial files deleted, the viewer's copy off the clipboard.
	files.reset();
	pipeline.stop();
	injector.release_all();
	cert.remove_files();
	timeEndPeriod(1);
	return 0;
}
