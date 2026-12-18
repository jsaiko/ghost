// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/session_server.hpp"

#include "common/log.hpp"
#include "gdp/clock.hpp"
#include "gdp/datagram.hpp"
#include "gdp/error_codes.hpp"
#include "gdp/file_transfer.hpp"
#include "gdp/negotiation.hpp"
#include "gdp/refine.hpp"
#include "gdp/version.hpp"
#include "session.pb.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace shade {

namespace {

namespace gs = gdp::session;

// gdp-spec.md §6.3.
constexpr uint64_t kHelloDeadlineUs = 5'000'000;
constexpr size_t kMaxPendingPerSource = 2;
constexpr size_t kMaxPending = 16;
// The least time between two keyframes sent to repair loss (§7.5): a burst
// of loss reports must not turn into a burst of keyframes.
constexpr uint64_t kMinRepairIntervalUs = 250'000;
// How long a ResolutionChange that was passed on waits for frames of the
// new size before it is answered with the size as it is (§7.2).
constexpr uint64_t kResizeAnswerUs = 3'000'000;
// How often the output's scale is checked while a viewer is attached:
// Windows applies a new one a moment after the layout that asked for it,
// and nothing in the frames shows it.
constexpr uint64_t kScalePollUs = 250'000;
// File data goes out only while no video datagram has waited longer than
// this to leave (§7.12: never a queue in front of the video).
constexpr uint64_t kFileQueueAgeUs = 5'000;

// The DPI scale in percent to ask for with a viewer's size (§6.2): its
// scale in Windows's 25% steps, kept to 100%..500% (Windows has no lower
// scale), or 100% when it sends none, so that a scale one viewer asked for
// doesn't outlast it. Windows may still settle on another.
uint32_t requested_scale_percent(double scale) {
	if (!std::isfinite(scale) || scale <= 0.0) {
		return 100;
	}
	return (uint32_t)std::clamp(std::lround(scale * 4.0) * 25L, 100L, 500L);
}

uint32_t scale_percent(double scale) {
	return (uint32_t)std::lround(scale * 100.0);
}

} // namespace

SessionServer::SessionServer(Config config, Hooks hooks) : config_(std::move(config)), hooks_(std::move(hooks)) {}

SessionServer::~SessionServer() {
	pending_.clear();
	viewer_.reset();
}

bool SessionServer::listen(uint16_t port, const std::string &cert_file, const std::string &key_file,
	bool *address_in_use) {
	return transport_.listen(port, gdp::kAlpn, cert_file, key_file,
		[this](std::unique_ptr<gdp::Connection> conn) { on_new_connection(std::move(conn)); }, address_in_use);
}

void SessionServer::on_new_connection(std::unique_ptr<gdp::Connection> conn) {
	auto p = std::make_unique<Pending>();
	Pending *raw = p.get();
	p->source = conn->remote_host();
	p->deadline_us = gdp::monotonic_us() + kHelloDeadlineUs;
	p->reader.set_max_frame_size(gdp::kMaxPreAuthFrameSize);
	SHADE_LOG_INFO("connection from %s port %u", p->source.c_str(), conn->remote_port());

	conn->on_control_stream = [raw](gdp::Stream *s) {
		raw->control = s;
		s->on_data = [raw](const uint8_t *data, size_t len) {
			if (raw->done || raw->hello) {
				return;
			}
			gs::ControlEnvelope env;
			bool got = false;
			bool ok = raw->reader.feed_and_drain(data, len, &env, [&] {
				got = true;
				return false; // only the first frame matters while pending
			});
			if (!ok || (got && !env.has_hello())) {
				SHADE_LOG_INFO("%s: first control frame is not a SessionHello", raw->source.c_str());
				raw->conn->close((uint64_t)gdp::ErrorCode::kAuthFailed);
				raw->done = true;
				return;
			}
			if (got) {
				// Acted on in poll(), outside this callback: accepting moves the
				// connection and replaces this very handler.
				raw->hello = std::make_unique<gs::SessionHello>(env.hello());
			}
		};
	};
	conn->on_input_stream = [raw](gdp::Stream *s) {
		raw->input = s;
		s->on_data = [](const uint8_t *, size_t) {}; // input from a pending peer is discarded (§6.3)
	};
	conn->on_state_changed = [raw](gdp::ConnectionState state) {
		if (state == gdp::ConnectionState::kShutdown) {
			raw->done = true;
		}
	};
	p->conn = std::move(conn);
	pending_.push_back(std::move(p));
	enforce_pending_limits(raw->source);
}

void SessionServer::enforce_pending_limits(const std::string &source) {
	auto live = [](const std::unique_ptr<Pending> &p) { return !p->done; };
	size_t from_source = 0;
	for (auto &p : pending_) {
		if (live(p) && p->source == source) {
			from_source++;
		}
	}
	if (from_source > kMaxPendingPerSource) {
		for (auto &p : pending_) {
			if (live(p) && p->source == source) {
				SHADE_LOG_INFO("%s: too many pending connections; dropping its oldest", source.c_str());
				p->conn->close((uint64_t)gdp::ErrorCode::kAuthFailed);
				p->done = true;
				break;
			}
		}
	}
	size_t total = (size_t)std::count_if(pending_.begin(), pending_.end(), live);
	if (total > kMaxPending) {
		std::map<std::string, size_t> counts;
		for (auto &p : pending_) {
			if (live(p)) {
				counts[p->source]++;
			}
		}
		auto most = std::max_element(counts.begin(), counts.end(),
			[](const auto &a, const auto &b) { return a.second < b.second; });
		for (auto &p : pending_) {
			if (live(p) && p->source == most->first) {
				p->conn->close((uint64_t)gdp::ErrorCode::kAuthFailed);
				p->done = true;
				break;
			}
		}
	}
}

void SessionServer::poll() {
	transport_.dispatch();

	uint64_t now = gdp::monotonic_us();
	for (auto it = pending_.begin(); it != pending_.end();) {
		Pending *p = it->get();
		if (!p->done && p->hello) {
			on_pending_hello(p, *p->hello);
		} else if (!p->done && now > p->deadline_us) {
			SHADE_LOG_INFO("%s: no SessionHello within the deadline", p->source.c_str());
			p->conn->close((uint64_t)gdp::ErrorCode::kAuthFailed);
			p->done = true;
		}
		if (p->done) {
			it = pending_.erase(it);
		} else {
			++it;
		}
	}

	if (viewer_ && viewer_->closed) {
		detach_viewer(viewer_->conn ? viewer_->conn->shutdown_reason().c_str() : "closed");
	}
	if (viewer_ && viewer_->resize_answers_owed > 0 && now >= viewer_->resize_answer_due_us) {
		SHADE_LOG_INFO("the output stayed %dx%d", viewer_->announced_width, viewer_->announced_height);
		answer_resizes();
	}
	// A new scale: answers a ResolutionChange that asked for it (which no
	// frame of a new size will), or is announced as any change is (§7.2).
	if (viewer_ && viewer_->accepted && hooks_.output_scale && now - viewer_->scale_checked_us >= kScalePollUs) {
		viewer_->scale_checked_us = now;
		double scale = hooks_.output_scale();
		if (scale_percent(scale) != scale_percent(viewer_->announced_scale)) {
			SHADE_LOG_INFO("output scale is now %u%%", scale_percent(scale));
			viewer_->announced_scale = scale;
			if (viewer_->resize_answers_owed > 0) {
				answer_resizes();
			} else {
				send_displays_changed();
			}
		}
	}
}

void SessionServer::on_pending_hello(Pending *p, const gs::SessionHello &hello) {
	p->done = true; // whatever happens next, it is no longer pending
	if (!config_.validate_token || !config_.validate_token(hello.token())) {
		SHADE_LOG_INFO("%s: token refused", p->source.c_str());
		p->conn->close((uint64_t)gdp::ErrorCode::kAuthFailed);
		return;
	}
	if (viewer_ && !viewer_->closed && !hello.take_over()) {
		SHADE_LOG_INFO("%s: the session already has a viewer", p->source.c_str());
		p->conn->close((uint64_t)gdp::ErrorCode::kAlreadyConnected);
		return;
	}
	std::vector<std::string> offered(hello.codecs().begin(), hello.codecs().end());
	std::vector<std::string> common = gdp::common_video_codecs(offered, config_.codecs);
	if (common.empty()) {
		SHADE_LOG_INFO("%s: no codec in common", p->source.c_str());
		p->conn->close((uint64_t)gdp::ErrorCode::kNoCommonCodec);
		return;
	}
	if (viewer_) {
		SHADE_LOG_INFO("%s takes the session over", p->source.c_str());
		close_viewer((uint64_t)gdp::ErrorCode::kTakenOver);
		detach_viewer("taken over");
	}
	accept_viewer(p, hello, common.front());
}

void SessionServer::accept_viewer(Pending *p, const gs::SessionHello &hello, const std::string &codec) {
	viewer_ = std::make_unique<Viewer>();
	Viewer *v = viewer_.get();
	v->conn = std::move(p->conn);
	v->control = p->control;
	v->input = p->input;
	v->control_reader = std::move(p->reader);
	v->control_reader.set_max_frame_size(gdp::kMaxFrameSize);
	v->client_name = hello.client_name().size() <= 64 ? hello.client_name() : std::string();

	v->control->on_data = [this](const uint8_t *data, size_t len) {
		if (!viewer_ || viewer_->closed) {
			return;
		}
		gs::ControlEnvelope env;
		bool ok = viewer_->control_reader.feed_and_drain(data, len, &env, [&] {
			on_control(env);
			return viewer_ && !viewer_->closed;
		});
		if (!ok && viewer_ && !viewer_->closed) {
			close_viewer(viewer_->control_reader.error_code());
		}
	};
	auto attach_input = [this](gdp::Stream *s) {
		viewer_->input = s;
		s->on_data = [this](const uint8_t *data, size_t len) {
			if (!viewer_ || viewer_->closed) {
				return;
			}
			gs::InputEnvelope env;
			bool ok = viewer_->input_reader.feed_and_drain(data, len, &env, [&] {
				on_input(env);
				return viewer_ && !viewer_->closed;
			});
			if (!ok && viewer_ && !viewer_->closed) {
				close_viewer(viewer_->input_reader.error_code());
			}
		};
	};
	if (v->input) {
		attach_input(v->input);
	}
	v->conn->on_input_stream = attach_input;
	v->conn->on_state_changed = [this](gdp::ConnectionState state) {
		if (state == gdp::ConnectionState::kShutdown && viewer_) {
			viewer_->closed = true;
		}
	};
	// §3.2, §10.1: the microphone is the only channel a viewer sends on,
	// and only once accepted with "microphone"; anything else is dropped.
	v->conn->on_datagram = [this](const uint8_t *data, size_t len, uint64_t) {
		if (!viewer_ || viewer_->closed || !viewer_->accepted || !viewer_->microphone ||
			gdp::peek_channel(data, len) != gdp::DatagramChannel::kMicrophone) {
			return;
		}
		gdp::AudioDatagramHeader hdr;
		const uint8_t *payload = nullptr;
		size_t payload_len = 0;
		if (!gdp::AudioDatagramHeader::decode(data, len, &hdr, &payload, &payload_len,
				gdp::DatagramChannel::kMicrophone)) {
			return;
		}
		if (hooks_.microphone_packet) {
			hooks_.microphone_packet(hdr.seq, payload, payload_len);
		}
	};

	std::vector<std::string> offered_caps(hello.capabilities().begin(), hello.capabilities().end());
	std::vector<std::string> caps = gdp::negotiate_capabilities(offered_caps, config_.capabilities);
	// §7.12: file-clipboard builds on file and clipboard; it isn't in
	// effect without them, whatever either side lists.
	if (!gdp::has_capability(caps, gdp::kCapabilityFile) || !gdp::has_capability(caps, gdp::kCapabilityClipboard)) {
		caps.erase(std::remove(caps.begin(), caps.end(), std::string(gdp::kCapabilityFileClipboard)), caps.end());
	}
	v->bt709 = gdp::has_capability(caps, gdp::kCapabilityColor);
	v->clipboard = gdp::has_capability(caps, gdp::kCapabilityClipboard);
	v->file = gdp::has_capability(caps, gdp::kCapabilityFile);
	v->file_clipboard = gdp::has_capability(caps, gdp::kCapabilityFileClipboard);
	v->microphone = config_.microphone && gdp::has_capability(caps, gdp::kCapabilityMicrophone);
	v->refine = gdp::has_capability(caps, gdp::kCapabilityRefine);

	int width = 0;
	int height = 0;
	uint32_t refresh = 60000;
	if (hooks_.output_size) {
		hooks_.output_size(&width, &height, &refresh);
	}
	v->announced_width = width;
	v->announced_height = height;
	v->refresh_mhz = refresh;
	if (hooks_.output_scale) {
		v->announced_scale = hooks_.output_scale();
		v->scale_checked_us = gdp::monotonic_us();
	}

	gs::ControlEnvelope env;
	gs::SessionAccept *accept = env.mutable_accept();
	gs::OutputDescriptor *out = accept->add_outputs();
	out->set_stream_id(0);
	out->mutable_display()->set_width((uint32_t)width);
	out->mutable_display()->set_height((uint32_t)height);
	out->mutable_display()->set_refresh_mhz(refresh);
	out->mutable_display()->set_scale(v->announced_scale);
	gs::ColorDescription *color = out->mutable_color();
	color->set_matrix(v->bt709 ? gs::COLOR_MATRIX_BT709 : gs::COLOR_MATRIX_BT601);
	color->set_range(gs::COLOR_RANGE_LIMITED);
	color->set_primaries(gs::COLOR_PRIMARIES_BT709);
	color->set_transfer(gs::COLOR_TRANSFER_SRGB);
	color->set_bit_depth(8);
	color->set_chroma(gs::CHROMA_420);
	accept->set_codec(codec);
	accept->set_bitrate_ceiling_bps(config_.bitrate_ceiling_bps);
	for (const std::string &c : caps) {
		accept->add_capabilities(c);
	}
	accept->set_network_profile(hello.network_profile());
	accept->set_via_gateway(hello.via_gateway());
	accept->set_encoder(v->refine ? config_.encoder_name + "+refine" : config_.encoder_name);
	accept->set_host_user(config_.host_user);
	accept->set_host_name(config_.host_name);
	if (config_.audio) {
		gs::AudioConfig *audio = accept->mutable_audio();
		audio->set_sample_rate_hz(config_.audio->sample_rate_hz);
		audio->set_channels(config_.audio->channels);
		audio->set_frame_ms(config_.audio->frame_ms);
		audio->set_codec(config_.audio->codec);
	}
	if (v->microphone) {
		gs::AudioConfig *mic = accept->mutable_microphone();
		mic->set_sample_rate_hz(config_.microphone->sample_rate_hz);
		mic->set_channels(config_.microphone->channels);
		mic->set_frame_ms(config_.microphone->frame_ms);
		mic->set_codec(config_.microphone->codec);
		if (hooks_.microphone_reset) {
			hooks_.microphone_reset();
		}
	}

	// Pace datagrams at twice the ceiling: keyframes go out smoothly instead
	// of overflowing a slower hop's buffer, ordinary frames see no delay.
	v->conn->set_pacing_rate((uint64_t)config_.bitrate_ceiling_bps / 8 * 2);
	// §7.12: the viewer opens a "file" stream per file, four at once.
	if (v->file) {
		v->conn->on_stream = [this](std::unique_ptr<gdp::Stream> stream) {
			if (viewer_ && !viewer_->closed && hooks_.stream_opened) {
				hooks_.stream_opened(std::move(stream));
			}
			// Otherwise dropped here, which resets it.
		};
		v->conn->allow_streams(gdp::kFileStreamsAtOnce);
	}
	v->clock.reset();
	v->accepted = true;
	send_control(env);
	SHADE_LOG_INFO("viewer %s (%s) attached: %s %dx%d, capabilities [%s]", v->conn->remote_host().c_str(),
		v->client_name.empty() ? "unnamed" : v->client_name.c_str(), codec.c_str(), width, height, [&] {
			std::string s;
			for (const std::string &c : caps) {
				s += (s.empty() ? "" : " ") + c;
			}
			return s;
		}().c_str());

	if (have_cursor_) {
		send_cursor_shape(cursor_);
	}
	// §7.9: the clipboard may have changed while no viewer was attached.
	if (hooks_.clipboard_text) {
		send_clipboard(hooks_.clipboard_text());
	}
	if (hooks_.viewer_attached) {
		ViewerTerms terms;
		terms.bt709 = v->bt709;
		terms.refine = v->refine;
		terms.network_profile = (int)hello.network_profile();
		terms.clipboard = v->clipboard;
		terms.file = v->file;
		terms.file_clipboard = v->file_clipboard;
		hooks_.viewer_attached(terms);
	}
	// §6.2: the first display entry asks for a size, as a ResolutionChange.
	if (hello.displays_size() > 0) {
		request_size(hello.displays(0));
	}

	// Frames the client sent behind its hello, already buffered.
	gs::ControlEnvelope queued;
	while (viewer_ && !viewer_->closed &&
		   viewer_->control_reader.drain(&queued) == gdp::FrameReader::Result::kOk) {
		on_control(queued);
	}
}

void SessionServer::detach_viewer(const char *why) {
	if (!viewer_) {
		return;
	}
	bool was_accepted = viewer_->accepted;
	SHADE_LOG_INFO("viewer detached: %s", why && *why ? why : "closed");
	viewer_.reset();
	if (was_accepted && hooks_.viewer_detached) {
		hooks_.viewer_detached();
	}
}

void SessionServer::close_viewer(uint64_t code) {
	if (viewer_ && !viewer_->closed) {
		viewer_->conn->close(code);
		viewer_->closed = true;
	}
}

void SessionServer::send_control(const google::protobuf::MessageLite &env) {
	if (viewer_ && viewer_->control && !viewer_->closed) {
		if (!viewer_->control->send_message(env)) {
			SHADE_LOG_ERROR("a control message did not fit a frame");
		}
	}
}

void SessionServer::on_control(const gs::ControlEnvelope &env) {
	if (env.has_stats()) {
		on_stats(env.stats());
	} else if (env.has_ping()) {
		gs::ControlEnvelope reply;
		reply.mutable_pong()->set_nonce(env.ping().nonce());
		send_control(reply);
	} else if (env.has_keyframe_request()) {
		if (hooks_.keyframe_requested) {
			hooks_.keyframe_requested();
		}
	} else if (env.has_resolution_change()) {
		// §7.2: answered with the output as it is afterwards. A session whose
		// Windows session can be resized (ghost-idd's) changes size a moment
		// later, so a request passed on is answered by the frames of the new
		// size (send_video_frame), or after kResizeAnswerUs without them;
		// anything else is answered at once.
		if (request_size(env.resolution_change().display())) {
			viewer_->resize_answers_owed++;
			viewer_->resize_answer_due_us = gdp::monotonic_us() + kResizeAnswerUs;
		} else if (viewer_->resize_answers_owed > 0) {
			viewer_->resize_answers_owed++; // in line behind the one being waited on
		} else {
			send_displays_changed();
		}
	} else if (env.has_clipboard()) {
		const gs::ClipboardData &c = env.clipboard();
		if (viewer_->clipboard && c.mime_type() == gdp::kClipboardMimeText &&
			viewer_->clipboard_echo.should_apply(c.data())) {
			// Before it's applied: the clipboard's change notice comes back
			// as a local change, which must not go back to the viewer.
			viewer_->clipboard_echo.note_applied(c.data());
			if (hooks_.clipboard_received) {
				hooks_.clipboard_received(c.data());
			}
		}
	} else if (env.has_refine_pause()) {
		if (viewer_->refine && hooks_.refine_paused) {
			hooks_.refine_paused(env.refine_pause().paused());
		}
	} else if (env.has_logout_request()) {
		if (hooks_.logout_requested) {
			hooks_.logout_requested();
		}
	} else if (env.has_file_list()) {
		// §7.12: the viewer's copied files, only with file-clipboard.
		if (viewer_->file_clipboard && hooks_.file_list_received) {
			hooks_.file_list_received(env.file_list());
		}
	}
	// Anything else is ignored (§7.1).
}

void SessionServer::on_stats(const gs::StatsReport &stats) {
	Viewer *v = viewer_.get();
	for (const gs::StreamStats &s : stats.streams()) {
		if (s.stream_id() != 0) {
			continue;
		}
		// Bit i of the bitmap is frame (highest - i). Only the bits for
		// frames past the last report's highest can be news.
		const uint32_t highest = s.highest_frame_id_acked();
		uint64_t new_loss = s.loss_bitmap();
		if (v->have_stats) {
			uint32_t advance = highest - v->last_highest_acked;
			new_loss = advance >= 64 ? new_loss : new_loss & ((uint64_t{1} << advance) - 1);
		}
		v->have_stats = true;
		v->last_highest_acked = highest;

		// Refinement: each newly lost frame's layer is redone, at once --
		// that costs only what the frame carried.
		if (v->refine && new_loss != 0 && hooks_.frames_lost) {
			std::vector<uint64_t> seqs;
			bool unknown = false;
			for (uint64_t bits = new_loss; bits != 0; bits &= bits - 1) {
				unsigned long i = 0;
				_BitScanForward64(&i, bits);
				uint32_t frame_id = highest - (uint32_t)i;
				const Viewer::SentFrame &sent = v->sent_frames[frame_id % Viewer::kSentFrames];
				if (sent.valid && sent.frame_id == frame_id) {
					seqs.push_back(sent.seq);
				} else {
					unknown = true;
				}
			}
			hooks_.frames_lost(seqs, unknown);
		}

		// The video: the newest lost frame that carried any. A layer-only
		// frame broke no reference.
		uint64_t video_loss = s.loss_bitmap();
		for (uint64_t bits = video_loss; bits != 0; bits &= bits - 1) {
			unsigned long i = 0;
			_BitScanForward64(&i, bits);
			uint32_t frame_id = highest - (uint32_t)i;
			const Viewer::SentFrame &sent = v->sent_frames[frame_id % Viewer::kSentFrames];
			if (sent.valid && sent.frame_id == frame_id && sent.layer_only) {
				video_loss &= ~(uint64_t{1} << i);
			}
		}
		if (video_loss == 0) {
			continue;
		}
		unsigned long bit = 0;
		_BitScanForward64(&bit, video_loss);
		uint32_t newest = highest - (uint32_t)bit;
		if (v->have_reported_loss && gdp::pts_diff(newest, v->newest_lost) <= 0) {
			continue; // nothing newer than what was already repaired
		}
		if (v->sent_keyframe && gdp::pts_diff(v->last_keyframe_id, newest) > 0) {
			// A keyframe sent after the lost frame already repairs it.
			v->have_reported_loss = true;
			v->newest_lost = newest;
			continue;
		}
		uint64_t now = gdp::monotonic_us();
		if (now - v->last_repair_us < kMinRepairIntervalUs) {
			continue; // reconsidered on the next report
		}
		SHADE_LOG_DEBUG("frame %u reported lost; repairing with a keyframe", newest);
		v->have_reported_loss = true;
		v->newest_lost = newest;
		v->last_repair_us = now;
		if (hooks_.keyframe_requested) {
			hooks_.keyframe_requested();
		}
	}
}

void SessionServer::on_input(const gs::InputEnvelope &env) {
	if (!viewer_ || !viewer_->accepted) {
		return;
	}
	if (env.has_pointer_motion()) {
		viewer_->relative_pointer = !env.pointer_motion().absolute();
	}
	if (hooks_.input) {
		hooks_.input(env);
	}
}

bool SessionServer::request_size(const gs::DisplayDescriptor &d) {
	const uint32_t w = d.width();
	const uint32_t h = d.height();
	if (w == 0 && h == 0) {
		return false; // no size asked for
	}
	if (w % 2 != 0 || h % 2 != 0 || w < 320 || h < 320 || w > 8192 || h > 8192) {
		SHADE_LOG_INFO("viewer asked for %ux%u, which §7.2 refuses", w, h);
		return false;
	}
	const uint32_t scale = config_.client_scale ? requested_scale_percent(d.scale()) : 0;
	if (viewer_ && (int)w == viewer_->announced_width && (int)h == viewer_->announced_height &&
		(scale == 0 || scale == scale_percent(viewer_->announced_scale))) {
		return false;
	}
	if (scale) {
		SHADE_LOG_INFO("viewer asked for %ux%u at %u%%", w, h, scale);
	} else {
		SHADE_LOG_INFO("viewer asked for %ux%u", w, h);
	}
	return hooks_.resize_requested && hooks_.resize_requested(w, h, d.refresh_mhz(), scale);
}

void SessionServer::answer_resizes() {
	for (; viewer_ && viewer_->resize_answers_owed > 0; viewer_->resize_answers_owed--) {
		send_displays_changed();
	}
}

void SessionServer::send_displays_changed() {
	Viewer *v = viewer_.get();
	if (!v) {
		return;
	}
	gs::ControlEnvelope env;
	gs::OutputDescriptor *out = env.mutable_displays_changed()->add_outputs();
	out->set_stream_id(0);
	out->mutable_display()->set_width((uint32_t)v->announced_width);
	out->mutable_display()->set_height((uint32_t)v->announced_height);
	out->mutable_display()->set_refresh_mhz(v->refresh_mhz);
	out->mutable_display()->set_scale(v->announced_scale);
	gs::ColorDescription *color = out->mutable_color();
	color->set_matrix(v->bt709 ? gs::COLOR_MATRIX_BT709 : gs::COLOR_MATRIX_BT601);
	color->set_range(gs::COLOR_RANGE_LIMITED);
	color->set_primaries(gs::COLOR_PRIMARIES_BT709);
	color->set_transfer(gs::COLOR_TRANSFER_SRGB);
	color->set_bit_depth(8);
	color->set_chroma(gs::CHROMA_420);
	send_control(env);
}

void SessionServer::send_clipboard(const std::string &text) {
	Viewer *v = viewer_.get();
	if (!active() || v->closed || !v->clipboard || !v->clipboard_echo.should_send(text)) {
		return;
	}
	v->clipboard_echo.note_sent(text);
	gs::ControlEnvelope env;
	env.mutable_clipboard()->set_mime_type(gdp::kClipboardMimeText);
	env.mutable_clipboard()->set_data(text);
	send_control(env);
}

void SessionServer::send_file_list(const gs::FileList &list) {
	if (!active() || viewer_->closed || !viewer_->file || !viewer_->clipboard) {
		return;
	}
	gs::ControlEnvelope env;
	*env.mutable_file_list() = list;
	send_control(env);
}

void SessionServer::send_file_fetch(const gs::FileFetch &fetch) {
	if (!active() || viewer_->closed || !viewer_->file_clipboard) {
		return;
	}
	gs::ControlEnvelope env;
	*env.mutable_file_fetch() = fetch;
	send_control(env);
}

uint32_t SessionServer::rtt_us() const {
	return active() && !viewer_->closed ? viewer_->conn->rtt_us() : 0;
}

bool SessionServer::send_queue_clear() const {
	if (!active() || viewer_->closed) {
		return true;
	}
	// The oldest datagram still waiting to go: past a few milliseconds, the
	// path is full and file data would only add to the wait.
	return viewer_->conn->datagram_stats().oldest_queued_age_us < kFileQueueAgeUs;
}

void SessionServer::send_audio(const std::vector<uint8_t> &packet, int64_t capture_us) {
	if (!active() || viewer_->closed || !config_.audio || packet.empty()) {
		return;
	}
	Viewer *v = viewer_.get();
	int64_t held_us = (int64_t)gdp::monotonic_us() - capture_us;
	gdp::AudioDatagramHeader hdr;
	hdr.seq = v->next_audio_seq++;
	// The capture time of its first sample on the session clock (§11).
	uint32_t frame_us = config_.audio->frame_ms * 1000;
	hdr.pts = v->clock.now_us() - (uint32_t)(held_us > 0 ? held_us : 0) - frame_us;
	std::vector<uint8_t> datagram(1 + gdp::AudioDatagramHeader::kSize + packet.size());
	hdr.encode(datagram.data());
	std::memcpy(datagram.data() + 1 + gdp::AudioDatagramHeader::kSize, packet.data(), packet.size());
	v->conn->send_datagram(datagram.data(), datagram.size(), /*priority=*/true);
}

void SessionServer::send_video_frame(const std::vector<uint8_t> &data, bool keyframe, int64_t capture_us,
	int width, int height, uint64_t seq, bool layer_only) {
	if (!active() || viewer_->closed || data.empty()) {
		return;
	}
	Viewer *v = viewer_.get();
	if (width != v->announced_width || height != v->announced_height) {
		v->announced_width = width;
		v->announced_height = height;
		SHADE_LOG_INFO("output is now %dx%d", width, height);
		if (v->resize_answers_owed > 0) {
			answer_resizes();
		} else {
			send_displays_changed();
		}
	}
	int64_t held_us = (int64_t)gdp::monotonic_us() - capture_us;
	gdp::VideoDatagramHeader hdr;
	hdr.stream_id = 0;
	hdr.frame_id = v->next_frame_id++;
	hdr.flags = keyframe ? gdp::VideoDatagramHeader::kFlagKeyframe : 0;
	// The capture time on the session clock (§11).
	hdr.pts = v->clock.now_us() - (uint32_t)(held_us > 0 ? held_us : 0);
	hdr.host_latency = gdp::VideoDatagramHeader::host_latency_from_us(held_us);
	v->sent_frames[hdr.frame_id % Viewer::kSentFrames] = Viewer::SentFrame{hdr.frame_id, seq, layer_only, true};
	size_t max_payload = gdp::slice_payload_for(v->conn->max_datagram_size());
	bool sent = gdp::slice_video_frame(hdr, data.data(), data.size(), max_payload,
		[v](const uint8_t *dg, size_t len) { return v->conn->send_datagram(dg, len); });
	if (!sent) {
		SHADE_LOG_DEBUG("frame %u could not be queued whole", hdr.frame_id);
	}
	if (keyframe) {
		v->last_keyframe_id = hdr.frame_id;
		v->sent_keyframe = true;
	}
}

void SessionServer::send_cursor_shape(const CursorImage &cursor) {
	if (cursor.width) {
		cursor_ = cursor;
		have_cursor_ = true;
	}
	if (!active()) {
		return;
	}
	gs::ControlEnvelope env;
	gs::CursorShape *cs = env.mutable_cursor_shape();
	cs->set_width(cursor.width);
	cs->set_height(cursor.height);
	cs->set_hotspot_x(cursor.hotspot_x);
	cs->set_hotspot_y(cursor.hotspot_y);
	// CursorImage's bytes are already B, G, R, A, premultiplied: the wire's
	// little-endian ARGB.
	cs->set_argb8888(cursor.bgra.data(), cursor.bgra.size());
	send_control(env);
}

void SessionServer::send_cursor_position(double x, double y) {
	if (!active() || !viewer_->relative_pointer) {
		return;
	}
	gs::ControlEnvelope env;
	env.mutable_cursor_position()->set_x(x);
	env.mutable_cursor_position()->set_y(y);
	send_control(env);
}

} // namespace shade
