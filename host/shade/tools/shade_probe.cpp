// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// shade-probe: a headless GDP client for testing shade on a machine that
// can't run spectre (no GPU, no Vulkan). It connects as spectre would
// (gdp-spec.md §6), pins the certificate, presents a token, reassembles
// the video and writes it to an Annex B .h264 file, sending StatsReports
// so the host sees a live viewer. It prints what it got.
//
// Straight to a session (§6.11):
//   shade-probe -h HOST -p PORT -P SHA256 -t TOKEN [options]
// Through the lobby (§4), as spectre-qt does, then to the session:
//   shade-probe -h HOST -L LOBBY_PORT -K LOBBY_SHA256 -u USER [options]
// with the password in SHADE_PROBE_PASSWORD (never on a command line).
//
// Options: -s SECONDS (default 5), -o FILE (default probe.h264), -m to move
// the host's pointer to the middle of the output once, checking input, -r WxH
// to ask for that size in the hello, -R WxH to ask for it halfway through
// (ResolutionChange), either as WxH@SCALE to ask for a scale too (1.5 is
// 150%), -l to offer lossless refinement (gdp-spec.md §7.8) and
// report how much of the output the overlay plane ends up covering exactly,
// -Z (with -l) to pause refinement at half time and resume at three quarters.
//
// Rate control and FEC (gdp-spec.md §7.5, §9.7): -e offers "fec", -d PCT drops
// that share of the video and parity datagrams at random, as a lossy link
// would, and -N lan|internet|mobile names the network profile (auto otherwise).
// Its StatsReports carry the loss, slice and byte counts spectre's do.
//
// -H HZ asks for that frame rate in the hello, -Y HZ halfway through
// (ResolutionChange). It answers a DiagnosticsRequest (§7.11) with a line
// of its own and prints each DesktopState (§7.13).
//
// File transfer (gdp-spec.md §7.12): -f FILE sends FILE to the session, as
// a drop on spectre's window does; -G DIR fetches the files the session's
// clipboard holds into DIR; -C FILE copies FILE on the viewer's side
// (file-clipboard), so that a paste in the session reads it from the probe.
// -T TEXT copies TEXT on the viewer's side (clipboard, §7.9).

#include "gdp/clipboard.hpp"
#include "gdp/clock.hpp"
#include "gdp/datagram.hpp"
#include "gdp/fec.hpp"
#include "gdp/file_transfer.hpp"
#include "gdp/framing.hpp"
#include "gdp/lobby_client.hpp"
#include "gdp/refine.hpp"
#include "gdp/transport.hpp"
#include "gdp/version.hpp"
#include "gdp/video_reassembler.hpp"
#include "session.pb.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gs = gdp::session;

namespace {

void usage() {
	fprintf(stderr,
		"usage: shade-probe -h HOST -p PORT -P SHA256 -t TOKEN [-s SECONDS] [-o FILE] [-m] [-r WxH[@S]] [-R WxH[@S]]\n"
		"       shade-probe -h HOST -L LOBBY_PORT -K LOBBY_SHA256 -u USER [-s SECONDS] [-o FILE] [-m] [-r WxH[@S]] [-R WxH[@S]]\n"
		"         (password in SHADE_PROBE_PASSWORD)\n"
		"       file transfer: [-f FILE] [-G DIR] [-C FILE]; clipboard: [-T TEXT]\n"
		"       rate control: [-e] [-d PERCENT] [-N lan|internet|mobile]\n"
		"       frame rate: [-H HZ] (in the hello) [-Y HZ] (halfway through)\n");
}

struct Target {
	std::string host;
	uint16_t port = 0;
	std::string pin;
	std::string token;
};

// gdp-spec.md §4: LobbyHello, the password, SessionOpen, Redirect.
bool lobby_login(const std::string &host, uint16_t port, const std::string &pin, const std::string &user,
	const std::string &password, Target *out) {
	gdp::LobbyClient lobby;
	bool done = false;
	bool ok = false;
	lobby.on_certificate = [&](const std::string &sha256) {
		if (sha256 != pin) {
			fprintf(stderr, "lobby certificate %s is not the pinned one\n", sha256.c_str());
			return false;
		}
		return true;
	};
	lobby.on_auth_prompt = [&](const std::string &prompt, bool echo) {
		printf("lobby asks: \"%s\" (echo %d)\n", prompt.c_str(), echo);
		lobby.respond(password);
	};
	lobby.on_session_list = [&](const gdp::SessionListInfo &list) {
		printf("session list: %zu running, %zu types, default \"%s\"\n", list.running.size(), list.types.size(),
			list.default_type.c_str());
		lobby.open_session("");
	};
	lobby.on_redirect = [&](const std::string &rhost, uint16_t rport, const std::string &token, int64_t expiry,
							 const std::string &cert) {
		printf("redirect to %s port %u, token of %zu characters, expires %lld, session certificate %s\n",
			rhost.empty() ? "(the lobby's host)" : rhost.c_str(), rport, token.size(), (long long)expiry,
			cert.c_str());
		out->host = rhost.empty() ? host : rhost;
		out->port = rport;
		out->token = token;
		out->pin = cert;
		ok = true;
		done = true;
	};
	lobby.on_error = [&](const std::string &message) {
		fprintf(stderr, "lobby error: %s (code %llu)\n", message.c_str(), (unsigned long long)lobby.error_code());
		done = true;
	};
	if (!lobby.connect(host, port, user)) {
		fprintf(stderr, "cannot connect to the lobby\n");
		return false;
	}
	uint64_t start = gdp::monotonic_us();
	while (!done && gdp::monotonic_us() - start < 30'000'000) {
		Sleep(2);
		lobby.dispatch();
	}
	return ok;
}

// What -f, -G, -C and -T ask for.
struct FileOptions {
	std::string send;      // -f
	std::string fetch_dir; // -G
	std::string copy;      // -C
	std::string text;      // -T: text copied on the viewer's side (clipboard)
	bool any() const { return !send.empty() || !fetch_dir.empty() || !copy.empty() || !text.empty(); }
};

// UTF-8 to a path and back.
std::filesystem::path upath(const std::string &utf8) {
	int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), nullptr, 0);
	std::wstring w((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), w.data(), n);
	return std::filesystem::path(w);
}

std::string utf8(const std::filesystem::path &p) {
	const std::wstring &w = p.native();
	int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
	std::string s((size_t)n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
	return s;
}

bool read_whole(const std::string &path, std::vector<uint8_t> *out) {
	std::ifstream in(upath(path), std::ios::binary);
	if (!in) {
		return false;
	}
	out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
	return true;
}

// The probe's end of file transfer: one "file" stream per upload, fetch or
// answer, each a StreamOpen and then the exchange §7.12 gives it.
class FileProbe {
public:
	explicit FileProbe(FileOptions options) : options_(std::move(options)) {}

	// The session accepted "file" (and, for -G and -C, the rest).
	void start(gdp::Connection *conn, gdp::Stream *control) {
		conn_ = conn;
		if (!options_.send.empty()) {
			upload();
		}
		if (!options_.copy.empty()) {
			copy_name_ = utf8(upath(options_.copy).filename());
			if (!read_whole(options_.copy, &copy_bytes_)) {
				fprintf(stderr, "file: cannot read %s\n", options_.copy.c_str());
				failures_++;
				return;
			}
			gs::ControlEnvelope env;
			gs::FileList *list = env.mutable_file_list();
			list->set_list_id(1);
			gs::FileListEntry *e = list->add_files();
			e->set_name(copy_name_);
			e->set_size(copy_bytes_.size());
			control->send_message(env);
			printf("file: copied %s (%zu bytes) on the viewer's side\n", copy_name_.c_str(), copy_bytes_.size());
		}
	}

	void on_file_list(const gs::FileList &list) {
		printf("file: the session's clipboard holds %d entries (list %llu)\n", list.files_size(),
			(unsigned long long)list.list_id());
		if (options_.fetch_dir.empty()) {
			return;
		}
		for (int i = 0; i < list.files_size(); i++) {
			const gs::FileListEntry &e = list.files(i);
			if (e.parent() != 0 || e.directory()) {
				continue;
			}
			fetch(list.list_id(), (uint32_t)i, e.name());
		}
	}

	void on_file_fetch(const gs::FileFetch &fetch) {
		fetches_++;
		auto stream = conn_->open_stream();
		gs::StreamOpen open;
		open.set_kind(gdp::kStreamKindFile);
		gs::FileOpen fo;
		fo.mutable_answer()->set_fetch_id(fetch.fetch_id());
		open.set_params(fo.SerializeAsString());
		stream->send_message(open);
		gs::FileReply reply;
		if (fetch.listing() || fetch.list_id() != 1 || fetch.index() != 0 || copy_bytes_.empty()) {
			reply.mutable_refused()->set_code(gs::FILE_ERROR_GONE);
			stream->send_message(reply);
			stream->send(nullptr, 0, true);
		} else {
			uint64_t size = copy_bytes_.size();
			uint64_t offset = std::min<uint64_t>(fetch.offset(), size);
			uint64_t len = fetch.length() == 0 ? size - offset : std::min<uint64_t>(fetch.length(), size - offset);
			auto *s = reply.mutable_sending();
			s->set_name(copy_name_);
			s->set_size(len);
			s->set_offset(offset);
			s->set_file_size(size);
			stream->send_message(reply);
			stream->send(copy_bytes_.data() + offset, (size_t)len, true);
			answered_bytes_ += len;
			printf("file: the session fetched %s bytes %llu-%llu\n", copy_name_.c_str(), (unsigned long long)offset,
				(unsigned long long)(offset + len));
		}
		held_.push_back(std::move(stream));
	}

	// Prints what came of it; how many things failed.
	int report() const {
		if (!options_.copy.empty()) {
			printf("file: answered %d fetch(es), %llu bytes\n", fetches_, (unsigned long long)answered_bytes_);
		}
		return failures_ + (int)pending_;
	}

private:
	void upload() {
		std::vector<uint8_t> bytes;
		if (!read_whole(options_.send, &bytes)) {
			fprintf(stderr, "file: cannot read %s\n", options_.send.c_str());
			failures_++;
			return;
		}
		std::string name = utf8(upath(options_.send).filename());
		auto data = std::make_shared<std::vector<uint8_t>>(std::move(bytes));
		auto stream = conn_->open_stream();
		gdp::Stream *s = stream.get();
		gs::StreamOpen open;
		open.set_kind(gdp::kStreamKindFile);
		gs::FileOpen fo;
		fo.mutable_offer()->set_name(name);
		fo.mutable_offer()->set_size(data->size());
		open.set_params(fo.SerializeAsString());
		s->send_message(open);
		auto reader = std::make_shared<gdp::FrameReader>();
		pending_++;
		s->on_data = [this, s, reader, data, name](const uint8_t *d, size_t len) {
			s->consume(len);
			gs::FileReply reply;
			reader->feed_and_drain(d, len, &reply, [&] {
				if (reply.has_accepted()) {
					printf("file: the session accepted %s; sending %zu bytes\n", name.c_str(), data->size());
					s->send(data->data(), data->size(), true);
				} else if (reply.has_saved()) {
					printf("file: saved as \"%s\" in %s\n", reply.saved().name().c_str(),
						reply.saved().directory().c_str());
					pending_--;
				} else {
					fprintf(stderr, "file: %s: %s with code %d\n", name.c_str(),
						reply.has_refused() ? "refused" : "failed",
						reply.has_refused() ? (int)reply.refused().code() : (int)reply.failed().code());
					pending_--;
					failures_++;
				}
				return true;
			});
		};
		s->on_reset = [this, name](uint64_t code) {
			fprintf(stderr, "file: %s: the stream was reset (%llu)\n", name.c_str(), (unsigned long long)code);
		};
		held_.push_back(std::move(stream));
	}

	void fetch(uint64_t list_id, uint32_t index, const std::string &name) {
		auto stream = conn_->open_stream();
		gdp::Stream *s = stream.get();
		gs::StreamOpen open;
		open.set_kind(gdp::kStreamKindFile);
		gs::FileOpen fo;
		fo.mutable_request()->set_list_id(list_id);
		fo.mutable_request()->set_index(index);
		open.set_params(fo.SerializeAsString());
		s->send_message(open);
		s->send(nullptr, 0, true);
		struct State {
			gdp::FrameThenRawReader reader{gdp::kMaxFileOpenFrameSize};
			std::ofstream out;
			uint64_t size = 0;
			uint64_t got = 0;
			bool ok = false;
		};
		auto st = std::make_shared<State>();
		pending_++;
		std::filesystem::path path = upath(options_.fetch_dir) / upath(name);
		s->on_data = [this, s, st, path, name](const uint8_t *d, size_t len) {
			s->consume(len);
			bool was_framed = st->reader.state() == gdp::FrameThenRawReader::State::kFramed;
			if (st->reader.feed(d, len) != gdp::FrameThenRawReader::State::kFramed) {
				return;
			}
			if (!was_framed) {
				gs::FileReply reply;
				if (!reply.ParseFromString(st->reader.frame()) || !reply.has_sending()) {
					fprintf(stderr, "file: fetching %s: refused (%d)\n", name.c_str(),
						reply.has_refused() ? (int)reply.refused().code() : -1);
					return;
				}
				st->size = reply.sending().size();
				st->out.open(path, std::ios::binary);
				st->ok = true;
			}
			std::vector<uint8_t> raw = st->reader.take_data();
			st->got += raw.size();
			st->out.write(reinterpret_cast<const char *>(raw.data()), (std::streamsize)raw.size());
		};
		s->on_fin = [this, st, path, name] {
			st->out.close();
			pending_--;
			if (st->ok && st->got == st->size) {
				printf("file: fetched %s (%llu bytes) into %s\n", name.c_str(), (unsigned long long)st->got,
					utf8(path).c_str());
			} else {
				fprintf(stderr, "file: fetching %s failed: %llu of %llu bytes\n", name.c_str(),
					(unsigned long long)st->got, (unsigned long long)st->size);
				failures_++;
			}
		};
		s->on_reset = [this, name](uint64_t code) {
			fprintf(stderr, "file: fetching %s: reset (%llu)\n", name.c_str(), (unsigned long long)code);
			pending_--;
			failures_++;
		};
		held_.push_back(std::move(stream));
	}

	FileOptions options_;
	gdp::Connection *conn_ = nullptr;
	std::vector<std::unique_ptr<gdp::Stream>> held_;
	std::string copy_name_;
	std::vector<uint8_t> copy_bytes_;
	int fetches_ = 0;
	uint64_t answered_bytes_ = 0;
	int failures_ = 0;
	int pending_ = 0;
};

// A size and scale to ask for: in the hello, or as a ResolutionChange halfway
// through. A scale of 0 is none.
struct SizeRequests {
	uint32_t hello_width = 0, hello_height = 0;
	double hello_scale = 0;
	uint32_t change_width = 0, change_height = 0;
	// -H, -Y: a frame rate, Hz, in the hello and the change (0: none).
	uint32_t hello_hz = 0, change_hz = 0;
	double change_scale = 0;
};

// -e, -d, -N: the link the probe asks for and plays.
struct LinkOptions {
	bool fec = false;
	int drop_percent = 0;
	gs::NetworkProfile profile = gs::NETWORK_PROFILE_AUTO;
};

// WxH, or WxH@SCALE (1.5 for 150%).
bool parse_size(const char *v, uint32_t *w, uint32_t *h, double *scale) {
	return v && sscanf_s(v, "%ux%u@%lf", w, h, scale) >= 2;
}

int run_session(const Target &target, int seconds, const std::string &out_path, bool move_pointer, bool refine,
	const FileOptions &file_options,
	bool pause_refine,
	const SizeRequests &sizes,
	const LinkOptions &link) {
	FILE *out = nullptr;
	if (fopen_s(&out, out_path.c_str(), "wb") != 0 || !out) {
		fprintf(stderr, "cannot write %s\n", out_path.c_str());
		return 1;
	}

	gdp::Transport transport;
	std::unique_ptr<gdp::Connection> conn = transport.connect(target.host, target.port, gdp::kAlpn);
	gdp::Stream *control = nullptr;
	gdp::Stream *input = nullptr;
	gdp::FrameReader reader;
	gdp::VideoFrameReassembler reassembler;
	bool accepted = false;
	bool done = false;
	uint32_t frames = 0, keyframes = 0, highest = 0, cursor_shapes = 0;
	uint64_t video_bytes = 0;
	bool have_highest = false;
	bool wrote_keyframe = false;
	uint64_t first_frame_us = 0, last_frame_us = 0, accept_us = 0;
	// After a DisplaysChanged: report the next frame (§7.2: a keyframe).
	bool report_next_frame = false;
	bool sent_change = false;
	// -e, -d: datagrams dropped on purpose, the frames lost for good (bit i
	// is frame highest - i, as in StreamStats.loss_bitmap), the bytes that
	// arrived since the last report, and the frames FEC rebuilt.
	uint32_t drop_state = 0x9e3779b9u;
	uint64_t dropped = 0, datagrams = 0, lost_frames = 0, recovered_frames = 0;
	uint64_t loss_bitmap = 0;
	uint64_t bytes_since_report = 0, last_report_us = 0;
	FileProbe files(file_options);
	// With -l: the overlay plane (§9.6), as which pixels are set, and what
	// built it.
	uint32_t out_width = 0, out_height = 0;
	std::vector<uint8_t> plane;
	uint32_t resets = 0, layer_only = 0, bad_containers = 0, clear_rects = 0, tile_rects = 0;
	uint64_t tile_bytes = 0;
	int pause_step = 0;
	auto size_plane = [&](uint32_t w, uint32_t h) {
		out_width = w;
		out_height = h;
		plane.assign((size_t)w * h, 0);
	};
	auto fill = [&](const gdp::RefineRect &r, uint8_t v) {
		for (uint32_t y = r.y; y < (uint32_t)r.y + r.height && y < out_height; ++y) {
			for (uint32_t x = r.x; x < (uint32_t)r.x + r.width && x < out_width; ++x) {
				plane[(size_t)y * out_width + x] = v;
			}
		}
	};

	conn->on_state_changed = [&](gdp::ConnectionState st) {
		if (st == gdp::ConnectionState::kConnected) {
			if (conn->peer_certificate_sha256() != target.pin) {
				fprintf(stderr, "certificate %s is not the pinned one\n", conn->peer_certificate_sha256().c_str());
				conn->close(0);
				done = true;
				return;
			}
			control = conn->open_control_stream();
			input = conn->open_input_stream();
			control->on_data = [&](const uint8_t *data, size_t len) {
				gs::ControlEnvelope env;
				reader.feed_and_drain(data, len, &env, [&] {
					if (env.has_accept()) {
						const gs::SessionAccept &a = env.accept();
						accepted = true;
						accept_us = gdp::monotonic_us();
						const gs::DisplayDescriptor &d = a.outputs(0).display();
						size_plane(d.width(), d.height());
						printf("accepted: codec %s, %ux%u @ %.2f Hz, scale %.2f, encoder %s, user %s on %s, caps:", a.codec().c_str(),
							d.width(), d.height(), d.refresh_mhz() / 1000.0, d.scale(), a.encoder().c_str(), a.host_user().c_str(),
							a.host_name().c_str());
						for (const auto &c : a.capabilities()) {
							printf(" %s", c.c_str());
						}
						printf("\n");
						printf("network profile %s, bitrate ceiling %.1f Mbit/s\n",
							gs::NetworkProfile_Name(a.network_profile()).c_str(), a.bitrate_ceiling_bps() / 1e6);
						if (!file_options.text.empty()) {
							gs::ControlEnvelope copy;
							copy.mutable_clipboard()->set_mime_type(gdp::kClipboardMimeText);
							copy.mutable_clipboard()->set_data(file_options.text);
							control->send_message(copy);
							printf("clipboard: copied %zu bytes of text on the viewer's side\n",
								file_options.text.size());
						}
						if (!file_options.send.empty() || !file_options.fetch_dir.empty() ||
							!file_options.copy.empty()) {
							bool file = false;
							for (const auto &c : a.capabilities()) {
								file = file || c == gdp::kCapabilityFile;
							}
							if (file) {
								files.start(conn.get(), control);
							} else {
								fprintf(stderr, "file: the session didn't accept \"file\"\n");
							}
						}
						if (move_pointer) {
							gs::InputEnvelope ie;
							ie.set_client_time_us(gdp::monotonic_us());
							ie.mutable_pointer_motion()->set_dx(0.5);
							ie.mutable_pointer_motion()->set_dy(0.5);
							ie.mutable_pointer_motion()->set_absolute(true);
							input->send_message(ie);
						}
					} else if (env.has_cursor_shape()) {
						cursor_shapes++;
						printf("cursor shape %ux%u hotspot %u,%u (%zu bytes)\n", env.cursor_shape().width(),
							env.cursor_shape().height(), env.cursor_shape().hotspot_x(), env.cursor_shape().hotspot_y(),
							env.cursor_shape().argb8888().size());
					} else if (env.has_displays_changed()) {
						const gs::DisplayDescriptor &d = env.displays_changed().outputs(0).display();
						printf("displays changed: %ux%u @ %.2f Hz, scale %.2f\n", d.width(), d.height(),
							d.refresh_mhz() / 1000.0, d.scale());
						size_plane(d.width(), d.height());
						report_next_frame = true;
					} else if (env.has_desktop_state()) {
						printf("desktop state: idle_inhibited=%d\n", env.desktop_state().idle_inhibited());
					} else if (env.has_diagnostics_request()) {
						// §7.11: answered once, as spectre does.
						gs::ControlEnvelope reply;
						char text[160];
						snprintf(text, sizeof text, "shade-probe: %u frames received (%u keyframes) so far\n", frames,
							keyframes);
						reply.mutable_diagnostics_report()->set_text(text);
						control->send_message(reply);
						printf("diagnostics requested; answered\n");
					} else if (env.has_network_profile_changed()) {
						printf("network profile now %s\n",
							gs::NetworkProfile_Name(env.network_profile_changed().profile()).c_str());
					} else if (env.has_file_list()) {
						files.on_file_list(env.file_list());
					} else if (env.has_file_fetch()) {
						files.on_file_fetch(env.file_fetch());
					} else if (env.has_clipboard()) {
						printf("clipboard: %zu bytes of text\n", env.clipboard().data().size());
					}
					return true;
				});
			};
			gs::ControlEnvelope env;
			gs::SessionHello *hello = env.mutable_hello();
			hello->set_token(target.token);
			hello->add_codecs("h264");
			hello->add_capabilities("color");
			if (refine) {
				hello->add_capabilities(gdp::kCapabilityRefine);
			}
			if (file_options.any()) {
				hello->add_capabilities(gdp::kCapabilityFile);
				hello->add_capabilities("clipboard");
				hello->add_capabilities(gdp::kCapabilityFileClipboard);
			}
			if (link.fec) {
				hello->add_capabilities(gdp::kCapabilityFec);
			}
			hello->set_network_profile(link.profile);
			hello->add_decoders("software");
			hello->set_client_name("shade-probe");
			if (sizes.hello_width || sizes.hello_hz) {
				gs::DisplayDescriptor *d = hello->add_displays();
				d->set_width(sizes.hello_width);
				d->set_height(sizes.hello_height);
				d->set_scale(sizes.hello_scale);
				d->set_refresh_mhz(sizes.hello_hz * 1000);
			}
			control->send_message(env);
		} else if (st == gdp::ConnectionState::kShutdown) {
			fprintf(stderr, "connection closed: %s (code %llu)\n", conn->shutdown_reason().c_str(),
				(unsigned long long)conn->shutdown_error_code());
			done = true;
		}
	};
	conn->on_datagram = [&](const uint8_t *data, size_t len, uint64_t) {
		auto channel = gdp::peek_channel(data, len);
		if (channel != gdp::DatagramChannel::kVideo && channel != gdp::DatagramChannel::kVideoParity) {
			return;
		}
		datagrams++;
		if (link.drop_percent > 0) {
			drop_state = drop_state * 1664525u + 1013904223u;
			if ((drop_state >> 8) % 100 < (uint32_t)link.drop_percent) {
				dropped++;
				return;
			}
		}
		bytes_since_report += len;
		const uint8_t *payload = nullptr;
		size_t payload_len = 0;
		gdp::VideoFrameReassembler::Frame frame;
		if (channel == gdp::DatagramChannel::kVideoParity) {
			gdp::VideoParityHeader phdr;
			if (!gdp::VideoParityHeader::decode(data, len, &phdr, &payload, &payload_len) ||
				!reassembler.push_parity(phdr, payload, payload_len, &frame)) {
				return;
			}
		} else {
			gdp::VideoDatagramHeader hdr;
			if (!gdp::VideoDatagramHeader::decode(data, len, &hdr, &payload, &payload_len) ||
				!reassembler.push(hdr, payload, payload_len, &frame)) {
				return;
			}
		}
		recovered_frames += frame.recovered ? 1 : 0;
		// Frames between the last delivered and this one never will be.
		if (have_highest) {
			uint32_t advance = frame.frame_id - highest;
			loss_bitmap = advance >= 64 ? 0 : loss_bitmap << advance;
			for (uint32_t i = 1; i < advance; ++i) {
				lost_frames++;
				if (i < 64) {
					loss_bitmap |= uint64_t{1} << i;
				}
			}
		}
		highest = frame.frame_id;
		have_highest = true;
		const uint8_t *base = frame.data.data();
		size_t base_len = frame.data.size();
		if (refine) {
			gdp::RefineLayer layer;
			if (!gdp::refine_parse_frame(frame.data.data(), frame.data.size(), &base, &base_len, &layer)) {
				bad_containers++;
				return;
			}
			if (layer.reset) {
				resets++;
				std::fill(plane.begin(), plane.end(), uint8_t{0});
			}
			for (const gdp::RefineRect &r : layer.clears) {
				fill(r, 0);
			}
			for (const gdp::RefineRect &r : layer.tiles) {
				fill(r, 1);
			}
			clear_rects += (uint32_t)layer.clears.size();
			tile_rects += (uint32_t)layer.tiles.size();
			tile_bytes += layer.tile_pixels.size();
			if (base_len == 0) {
				layer_only++;
				return; // no video
			}
		}
		uint64_t now = gdp::monotonic_us();
		if (!frames) {
			first_frame_us = now;
			printf("first frame %.1f ms after accept, keyframe=%d, %zu bytes\n", (now - accept_us) / 1000.0,
				frame.keyframe, base_len);
		}
		if (report_next_frame) {
			report_next_frame = false;
			printf("next frame: keyframe=%d\n", frame.keyframe);
		}
		last_frame_us = now;
		frames++;
		keyframes += frame.keyframe ? 1 : 0;
		video_bytes += base_len;
		if (frame.keyframe || wrote_keyframe) {
			wrote_keyframe = true;
			fwrite(base, 1, base_len, out);
		}
	};

	uint64_t start = gdp::monotonic_us();
	uint64_t next_stats = start + 250'000;
	while (!done && gdp::monotonic_us() - start < (uint64_t)seconds * 1'000'000) {
		Sleep(2);
		transport.dispatch();
		uint64_t now = gdp::monotonic_us();
		if (accepted && control && (sizes.change_width || sizes.change_hz) && !sent_change &&
			now - start >= (uint64_t)seconds * 500'000) {
			sent_change = true;
			gs::ControlEnvelope env;
			env.mutable_resolution_change()->set_stream_id(0);
			env.mutable_resolution_change()->mutable_display()->set_width(sizes.change_width);
			env.mutable_resolution_change()->mutable_display()->set_height(sizes.change_height);
			env.mutable_resolution_change()->mutable_display()->set_scale(sizes.change_scale);
			env.mutable_resolution_change()->mutable_display()->set_refresh_mhz(sizes.change_hz * 1000);
			control->send_message(env);
			printf("asked for %ux%u, scale %.2f, %u Hz\n", sizes.change_width, sizes.change_height, sizes.change_scale,
				sizes.change_hz);
		}
		if (accepted && control && pause_refine && pause_step < 2 &&
			now - start >= (uint64_t)seconds * (pause_step == 0 ? 500'000 : 750'000)) {
			gs::ControlEnvelope env;
			env.mutable_refine_pause()->set_paused(pause_step == 0);
			control->send_message(env);
			printf("refinement %s; the plane covers %.1f%% of the output\n", pause_step == 0 ? "paused" : "resumed",
				[&] {
					size_t set = 0;
					for (uint8_t s : plane) {
						set += s;
					}
					return plane.empty() ? 0.0 : 100.0 * (double)set / (double)plane.size();
				}());
			pause_step++;
		}
		if (accepted && control && now >= next_stats) {
			next_stats = now + 250'000;
			gs::ControlEnvelope env;
			gs::StatsReport *s = env.mutable_stats();
			s->set_rtt_us(conn->rtt_us());
			if (have_highest) {
				gs::StreamStats *st = s->add_streams();
				st->set_stream_id(0);
				st->set_highest_frame_id_acked(highest);
				st->set_loss_bitmap(loss_bitmap);
				gdp::VideoFrameReassembler::Stats rs = reassembler.take_stats();
				st->set_slices_expected(rs.slices_expected);
				st->set_slices_lost(rs.slices_lost);
				st->set_fec_recovered_frames(rs.frames_recovered);
				if (last_report_us) {
					st->set_interval_us((uint32_t)(now - last_report_us));
					st->set_bytes_received(bytes_since_report);
				}
			}
			last_report_us = now;
			bytes_since_report = 0;
			control->send_message(env);
		}
	}
	fclose(out);
	int exit_code = 1;
	if (accepted) {
		double span = (last_frame_us - first_frame_us) / 1e6;
		printf("received %u frames (%u keyframes), %.1f KiB, %.1f fps over %.1f s, %u cursor shapes, rtt %u us\n",
			frames, keyframes, video_bytes / 1024.0, span > 0 ? (frames - 1) / span : 0.0, span, cursor_shapes,
			conn->rtt_us());
		if (refine) {
			size_t set = 0;
			for (uint8_t s : plane) {
				set += s;
			}
			printf("refine: %u resets, %u layer-only frames, %u clear rects, %u tile rects, %.1f KiB of tile "
				   "pixels, %u bad containers; the plane covers %.1f%% of the output\n",
				resets, layer_only, clear_rects, tile_rects, tile_bytes / 1024.0, bad_containers,
				plane.empty() ? 0.0 : 100.0 * (double)set / (double)plane.size());
		}
		if (link.fec || link.drop_percent) {
			printf("link: %llu of %llu datagrams dropped, %llu frames lost, %llu rebuilt from parity\n",
				(unsigned long long)dropped, (unsigned long long)datagrams, (unsigned long long)lost_frames,
				(unsigned long long)recovered_frames);
		}
		printf("wrote %s\n", out_path.c_str());
		exit_code = frames ? 0 : 1;
		if (file_options.any() && files.report() != 0) {
			exit_code = 1;
		}
	}
	if (conn && conn->state() != gdp::ConnectionState::kShutdown) {
		conn->close(0);
		for (int i = 0; i < 20; ++i) {
			Sleep(5);
			transport.dispatch();
		}
	}
	return exit_code;
}

} // namespace

int main(int argc, char **argv) {
	Target target;
	target.host = "127.0.0.1";
	int lobby_port = 0;
	std::string lobby_pin;
	std::string user;
	int seconds = 5;
	std::string out_path = "probe.h264";
	bool move_pointer = false;
	bool refine = false;
	bool pause_refine = false;
	SizeRequests sizes;
	FileOptions file_options;
	LinkOptions link;
	for (int i = 1; i < argc; ++i) {
		std::string a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : nullptr;
		if (a == "-h" && v) {
			target.host = v, ++i;
		} else if (a == "-p" && v) {
			target.port = (uint16_t)atoi(v), ++i;
		} else if (a == "-P" && v) {
			target.pin = v, ++i;
		} else if (a == "-t" && v) {
			target.token = v, ++i;
		} else if (a == "-L" && v) {
			lobby_port = atoi(v), ++i;
		} else if (a == "-K" && v) {
			lobby_pin = v, ++i;
		} else if (a == "-u" && v) {
			user = v, ++i;
		} else if (a == "-s" && v) {
			seconds = atoi(v), ++i;
		} else if (a == "-o" && v) {
			out_path = v, ++i;
		} else if (a == "-l") {
			refine = true;
		} else if (a == "-Z") {
			pause_refine = true;
		} else if (a == "-f" && v) {
			file_options.send = v, ++i;
		} else if (a == "-G" && v) {
			file_options.fetch_dir = v, ++i;
		} else if (a == "-C" && v) {
			file_options.copy = v, ++i;
		} else if (a == "-T" && v) {
			file_options.text = v, ++i;
		} else if (a == "-m") {
			move_pointer = true;
		} else if (a == "-e") {
			link.fec = true;
		} else if (a == "-d" && v) {
			link.drop_percent = atoi(v), ++i;
		} else if (a == "-N" && v) {
			std::string p = v;
			++i;
			link.profile = p == "lan"	   ? gs::NETWORK_PROFILE_LAN
						   : p == "internet" ? gs::NETWORK_PROFILE_INTERNET
						   : p == "mobile"	 ? gs::NETWORK_PROFILE_MOBILE
											 : gs::NETWORK_PROFILE_AUTO;
		} else if (a == "-r" && parse_size(v, &sizes.hello_width, &sizes.hello_height, &sizes.hello_scale)) {
			++i;
		} else if (a == "-H" && v) {
			sizes.hello_hz = (uint32_t)atoi(v), ++i;
		} else if (a == "-Y" && v) {
			sizes.change_hz = (uint32_t)atoi(v), ++i;
		} else if (a == "-R" && parse_size(v, &sizes.change_width, &sizes.change_height, &sizes.change_scale)) {
			++i;
		} else {
			usage();
			return 2;
		}
	}

	if (lobby_port) {
		if (lobby_pin.empty() || user.empty()) {
			usage();
			return 2;
		}
		std::string password;
		char *env = nullptr;
		size_t len = 0;
		if (_dupenv_s(&env, &len, "SHADE_PROBE_PASSWORD") == 0 && env) {
			password = env;
			free(env);
		}
		if (!lobby_login(target.host, (uint16_t)lobby_port, lobby_pin, user, password, &target)) {
			return 1;
		}
	} else if (!target.port || target.pin.empty() || target.token.empty()) {
		usage();
		return 2;
	}
	if (pause_refine && !refine) {
		usage();
		return 2;
	}
	return run_session(target, seconds, out_path, move_pointer, refine, file_options, pause_refine, sizes, link);
}
