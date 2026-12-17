// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// shade-session: the session agent of shade, the Windows host. Streams the
// desktop of the session it runs in to one spectre viewer and injects that
// viewer's input.
//
// Two ways to run:
//  - by hand, with a fixed port and a static token (gdp-spec.md §6.11);
//  - under shade.exe (-S), which sends the session secret and a port range
//    over stdin, takes the port and certificate fingerprint back on
//    stdout, and mints the single-use tokens (§4.8) its lobby hands out.

#include "common/log.hpp"
#include "common/win_util.hpp"
#include "gdp/clock.hpp"
#include "gdp/error_codes.hpp"
#include "gdp/version.hpp"
#include "session.pb.h"
#include "session/input/input_injector.hpp"
#include "session/service_channel.hpp"
#include "session/session_cert.hpp"
#include "session/session_server.hpp"
#include "session/token.hpp"
#include "session/video_pipeline.hpp"

#include <windows.h>

#include <timeapi.h>

#include <openssl/crypto.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <optional>
#include <string>

namespace {

std::atomic<bool> g_stop{false};

BOOL WINAPI on_console_ctrl(DWORD) {
	g_stop = true;
	return TRUE;
}

// A Windows session with no mouse -- one ghost-wrds signed in, which gives
// TermService no mouse device -- hides the pointer altogether: there is no
// cursor for GetCursorInfo or Desktop Duplication to report, though
// injected input still moves it. Windows shows it when Mouse Keys is on,
// so this turns that on, for this Windows session only (not saved to the
// user's profile). Returns the settings to put back, if it changed them.
std::optional<MOUSEKEYS> show_pointer_without_mouse() {
	if (GetSystemMetrics(SM_MOUSEPRESENT)) {
		return std::nullopt;
	}
	MOUSEKEYS old{sizeof old};
	if (!SystemParametersInfoW(SPI_GETMOUSEKEYS, sizeof old, &old, 0)) {
		SHADE_LOG_ERROR("cannot read the Mouse Keys settings: %lu", GetLastError());
		return std::nullopt;
	}
	if (old.dwFlags & MKF_MOUSEKEYSON) {
		return std::nullopt;
	}
	MOUSEKEYS mk = old;
	mk.dwFlags = (mk.dwFlags | MKF_MOUSEKEYSON | MKF_AVAILABLE) & ~MKF_INDICATOR;
	if (!SystemParametersInfoW(SPI_SETMOUSEKEYS, sizeof mk, &mk, 0)) {
		SHADE_LOG_ERROR("cannot turn on Mouse Keys: %lu", GetLastError());
		return std::nullopt;
	}
	SHADE_LOG_INFO("this Windows session has no mouse; turned on Mouse Keys to show the pointer");
	return old;
}

void usage() {
	fprintf(stderr,
		"usage: shade-session -l PORT [-t TOKEN] [options]\n"
		"       shade-session -S [options]\n"
		"\n"
		"Streams this Windows session to one spectre client. With -l, without a\n"
		"lobby (gdp-spec.md 6.11), the token from -t or SHADE_TOKEN; with -S, as\n"
		"started by shade.exe, which sends its settings on stdin.\n"
		"\n"
		"  -l PORT     UDP port to listen on\n"
		"  -t TOKEN    static token the client must present\n"
		"  -S          run under shade.exe\n"
		"  -c CERT     PEM certificate (default: a throwaway one, generated)\n"
		"  -k KEY      PEM private key for -c\n"
		"  -b MBPS     video bitrate, Mbit/s (default 20)\n"
		"  -r FPS      frame rate (default 60)\n"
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
	int port = 0;
	int mbps = 20;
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
		std::optional<uint32_t> rid = shade::current_user_rid();
		if (init.session_secret().size() != 32 || !rid || init.port_count() == 0 ||
			init.port_base() + init.port_count() > 65536) {
			return fail(gdp::ErrorCode::kSessionStartFailed, "unusable SessionInit from the service");
		}
		std::vector<uint8_t> secret(init.session_secret().begin(), init.session_secret().end());
		verifier = std::make_unique<shade::TokenVerifier>(secret, *rid);
		SHADE_LOG_INFO("started by shade.exe for session type \"%s\"", init.session_type().c_str());
	}

	// Per-monitor DPI awareness: capture and input work in physical pixels.
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	timeBeginPeriod(1);
	SetConsoleCtrlHandler(on_console_ctrl, TRUE);

	shade::SessionCert cert;
	std::string error;
	if (cert_file.empty()) {
		wchar_t temp[MAX_PATH];
		GetTempPathW(MAX_PATH, temp);
		std::wstring dir = std::wstring(temp) + L"shade-session-" + std::to_wstring(GetCurrentProcessId());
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
	sc.host_user = shade::current_user_name();
	sc.host_name = shade::computer_name();
	sc.bitrate_ceiling_bps = pc.bitrate_bps;

	auto report_viewer = [&](bool attached) {
		if (service) {
			shade::control::SessionToService msg;
			msg.mutable_viewer()->set_attached(attached);
			service->send(msg);
		}
	};
	shade::SessionServer::Hooks hooks;
	hooks.viewer_attached = [&](bool bt709) {
		injector.set_output_rect(pipeline.output_rect());
		pipeline.set_active(true, bt709 ? shade::YuvMatrix::Bt709 : shade::YuvMatrix::Bt601);
		report_viewer(true);
	};
	hooks.viewer_detached = [&] {
		pipeline.set_active(false, shade::YuvMatrix::Bt601);
		injector.release_all();
		report_viewer(false);
	};
	hooks.keyframe_requested = [&] { pipeline.request_keyframe(); };
	hooks.resize_requested = [&](uint32_t w, uint32_t h, uint32_t refresh_mhz) {
		// Only the service can resize the Windows session, and only one it
		// had TermService create; started by hand, the output stays as is.
		if (service) {
			shade::control::SessionToService msg;
			msg.mutable_resize()->set_width(w);
			msg.mutable_resize()->set_height(h);
			msg.mutable_resize()->set_refresh_mhz(refresh_mhz);
			service->send(msg);
		}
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
	hooks.output_size = [&](int *w, int *h, uint32_t *refresh_mhz) {
		pipeline.output_size(w, h);
		*refresh_mhz = (uint32_t)fps * 1000;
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

	shade::SessionServer server(sc, hooks);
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
	SHADE_LOG_INFO("listening on UDP port %d, streaming %dx%d at up to %d fps, %d Mbit/s", port, w, h, fps, mbps);
	SHADE_LOG_INFO("certificate fingerprint %s", cert.sha256.c_str());
	if (service) {
		shade::control::SessionToService msg;
		msg.mutable_ready()->set_port((uint32_t)port);
		msg.mutable_ready()->set_cert_sha256(cert.sha256);
		service->send(msg);
		service->watch([] {
			SHADE_LOG_INFO("shade.exe closed the channel; ending");
			g_stop = true;
		});
	} else {
		fprintf(stderr, "\nconnect with:\n  spectre -h %s -p %d -P %s -t <token>\n\n", sc.host_name.c_str(), port,
			cert.sha256.c_str());
	}

	std::optional<MOUSEKEYS> mouse_keys = show_pointer_without_mouse();
	shade::CursorImage last_shape;
	bool cursor_hidden = false;
	while (!g_stop) {
		WaitForSingleObject(pipeline.event_handle(), 2);
		server.poll();
		shade::PipelineEvent ev;
		while (pipeline.pop(&ev)) {
			switch (ev.kind) {
			case shade::PipelineEvent::Kind::kVideo:
				server.send_video_frame(ev.data, ev.keyframe, ev.capture_us, ev.width, ev.height);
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
	server.close_viewer((uint64_t)gdp::ErrorCode::kSessionEnded);
	server.poll();
	pipeline.stop();
	injector.release_all();
	if (mouse_keys) {
		SystemParametersInfoW(SPI_SETMOUSEKEYS, sizeof *mouse_keys, &*mouse_keys, 0);
	}
	cert.remove_files();
	timeEndPeriod(1);
	return 0;
}
