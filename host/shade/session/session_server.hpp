// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The session connection, shade's end (gdp-spec.md §6-§11): one listening
// port, connections held pending until their SessionHello's token checks
// out (§6.3), one viewer at a time with take-over (§6.4), the handshake
// (§6.5-§6.7), the control and input streams, video sent as sliced
// datagrams (§9) with their parity (§9.7), audio (§10), and the streams
// file transfer opens (§7.12). The video's bitrate, pacing and parity
// follow the viewer's reports (§7.5; rate/).
//
// Which tokens are good is the caller's: a static token for a session
// started by hand (§6.11), a lobby-minted one (§4.8) under the service.
// Everything runs on the thread that calls poll().
#pragma once

#include "gdp/audio_format.hpp"
#include "gdp/clipboard.hpp"
#include "gdp/clock.hpp"
#include "gdp/framing.hpp"
#include "gdp/transport.hpp"
#include "session/capture/frame_source.hpp" // CursorImage
#include "session/rate/fec_controller.hpp"
#include "session/rate/path_rate_estimator.hpp"
#include "session/rate/rate_controller.hpp"

#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gdp::session {
class ControlEnvelope;
class DisplayDescriptor;
class FileFetch;
class FileList;
class FileShare;
class InputEnvelope;
class SessionHello;
class StatsReport;
class StreamStats;
} // namespace gdp::session

namespace shade {

class SessionServer {
public:
	using TokenValidator = std::function<bool(const std::string &token)>;

	struct Config {
		TokenValidator validate_token;
		std::string host_user;
		std::string host_name;
		std::string encoder_name = "software";
		uint32_t bitrate_ceiling_bps = 80'000'000;
		// What the encoder can make, in the host's order of preference.
		std::vector<std::string> codecs = {"h264"};
		// Capabilities this host implements (gdp-spec.md §6.7).
		std::vector<std::string> capabilities = {"color"};
		// The audio stream's format (§6.8), if the session has audio.
		std::optional<gdp::AudioFormat> audio;
		// The microphone stream's format (§6.8, §10.1), if the session has
		// a microphone; "microphone" is offered then.
		std::optional<gdp::AudioFormat> microphone;
		// Whether a viewer's DisplayDescriptor.scale (§6.2) is passed on
		// with its size; off, the session keeps its own.
		bool client_scale = true;
		// The highest frame rate a viewer may ask for (shade -r).
		uint32_t max_refresh_hz = 60;
		// With "fec" in effect (§9.7, offered only if listed above): parity
		// that follows the viewer's loss, a fixed share of the video, or none.
		FecController::Mode fec_mode = FecController::Mode::kAuto;
		double fec_fixed_ratio = 0.2;
	};

	// What a viewer was accepted with.
	struct ViewerTerms {
		bool bt709 = false;      // "color" in effect
		bool refine = false;     // "refine" in effect: every payload a §9.5 container
		// The gdp::session::NetworkProfile rate control runs on: its hello's,
		// or for AUTO the one the link was classified as; network_profile_changed
		// reports later changes.
		int network_profile = 0;
		bool clipboard = false;      // "clipboard" in effect
		bool file = false;           // "file" in effect: its streams come to stream_opened
		bool file_clipboard = false; // "file-clipboard" in effect (with "file" and "clipboard")
		bool file_share = false;     // "file-share" in effect (with "file")
		std::string client_name;     // SessionHello.client_name, untrusted; may be empty
	};

	// What the session does with a viewer: the video pipeline and input.
	struct Hooks {
		// A viewer was accepted with these terms. Start capturing: the first
		// frame must be a keyframe.
		std::function<void(const ViewerTerms &terms)> viewer_attached;
		std::function<void()> viewer_detached;
		std::function<void()> keyframe_requested;
		// With "refine" in effect (§7.8): the viewer's RefinePause, and the
		// payloads it lost (send_video_frame's `seq`), whose layers must be
		// redone; `unknown`, a lost frame too old to name.
		std::function<void(bool paused)> refine_paused;
		std::function<void(const std::vector<uint64_t> &seqs, bool unknown)> frames_lost;
		// The output size the session reports; asked at accept time.
		std::function<void(int *width, int *height)> output_size;
		// The frame rate to capture and encode at, from the viewer's
		// DisplayDescriptor.refresh_mhz (§6.2) as frame_rate_for() bounds it:
		// set as a viewer is accepted, before viewer_attached, and when a
		// ResolutionChange asks for another.
		std::function<void(uint32_t hz)> frame_rate_changed;
		// The scale Windows draws the output at (1.0 is 96 DPI); asked at
		// accept time and every kScalePollUs while a viewer is attached,
		// since a scale change shows in no frame.
		std::function<double()> output_scale;
		std::function<void(const gdp::session::InputEnvelope &)> input;
		// The viewer wants the output this size (its hello's first display,
		// or a ResolutionChange), already checked against §7.2, at the frame
		// rate in effect, and this DPI scale in percent (100-500; 0 leaves it
		// as it is). If the output does change, the frames say so
		// (send_video_frame), and output_scale the scale. Returns whether it
		// was passed on to something that may resize the output.
		std::function<bool(uint32_t width, uint32_t height, uint32_t refresh_mhz, uint32_t scale_percent)>
			resize_requested;
		// The viewer sent LogoutRequest (§7.10): end the desktop session.
		// Ending it closes the viewer with SESSION_ENDED, which is the
		// request's only answer.
		std::function<void()> logout_requested;
		// With "clipboard" in effect (§7.9): text the viewer copied, to put
		// on this session's clipboard, and what that holds now, sent once
		// as a viewer is accepted. UTF-8, LF line ends.
		std::function<void(const std::string &text)> clipboard_received;
		std::function<std::string()> clipboard_text;
		// With "microphone" in effect (§10.1): a viewer was accepted, whose
		// packets' seq starts at 0, and one of its Opus packets.
		std::function<void()> microphone_reset;
		std::function<void(uint16_t seq, const uint8_t *data, size_t len)> microphone_packet;
		// With "file" in effect (§7.12): a "file" stream the viewer opened,
		// whose StreamOpen hasn't been read. Unset, it is reset.
		std::function<void(std::unique_ptr<gdp::Stream>)> stream_opened;
		// With "file-clipboard" in effect: the viewer's copied files.
		std::function<void(const gdp::session::FileList &)> file_list_received;
		// Whether "file-share" may be offered to a viewer now: something can
		// show its shared folders. Unset, it isn't.
		std::function<bool()> file_share_available;
		// With "file-share" in effect: a folder the viewer shares, or takes back.
		std::function<void(const gdp::session::FileShare &)> file_share_received;
		// The encoder's bitrate as rate control moves it (§7.5): set once as
		// a viewer is accepted, before viewer_attached, and on each change.
		// The target less what FEC's parity takes.
		std::function<void(uint32_t bitrate_bps)> bitrate_changed;
		// An AUTO link reclassified (§6.9): the profile rate control runs on now.
		std::function<void(int network_profile)> network_profile_changed;
	};

	SessionServer(Config config, Hooks hooks);
	~SessionServer();

	bool listen(uint16_t port, const std::string &cert_file, const std::string &key_file, bool *address_in_use);

	// Runs the transport's callbacks and the pending connections' deadlines.
	void poll();

	bool active() const { return viewer_ != nullptr && viewer_->accepted; }

	// Sends one encoded frame (§9) on stream 0. A frame of a new size is
	// announced with DisplaysChanged first (§7.2). No-op without a viewer.
	// `seq` is the caller's number for it, handed back by frames_lost;
	// `layer_only` is a refinement payload with no video (§9.5), whose loss
	// needs no keyframe.
	void send_video_frame(const std::vector<uint8_t> &data, bool keyframe, int64_t capture_us, int width,
		int height, uint64_t seq = 0, bool layer_only = false);
	void send_cursor_shape(const CursorImage &cursor);
	// Sent only while the client moves the pointer relatively (§7.4).
	void send_cursor_position(double x, double y);
	// Text copied in this session (§7.9): sent if "clipboard" is in effect
	// and it isn't empty, too long, or the viewer's own text coming back.
	void send_clipboard(const std::string &text);
	// One Opus packet of Config::audio's format (§10), ahead of any video
	// waiting to go. `capture_us` is gdp::monotonic_us() at its capture.
	void send_audio(const std::vector<uint8_t> &packet, int64_t capture_us);

	// The files copied in this session (§7.12): sent if "file" and
	// "clipboard" are in effect.
	void send_file_list(const gdp::session::FileList &list);
	// Asks the viewer for one of its copied files' bytes or a folder's
	// listing (§7.12, "file-clipboard").
	void send_file_fetch(const gdp::session::FileFetch &fetch);
	// The viewer's connection's RTT, µs (0 without one), and whether the
	// video's datagrams are going out as fast as they come: what file data
	// paces itself by, so it never queues in front of the video.
	uint32_t rtt_us() const;
	bool send_queue_clear() const;

	// Whether a frame should be encoded now (§7.5): false while the video's
	// send backlog is past the network profile's limit, when a new frame
	// would only queue behind it. Asked by the network loop as often as it
	// runs; the frames skipped for it are reported with frames_skipped().
	bool video_gate_open();
	void frames_skipped(uint32_t count);

	// Whether something in the desktop holds the display awake (a video
	// playing, a presentation): sent to the viewer as DesktopState (§7.13)
	// after SessionAccept and on each change.
	void set_idle_inhibited(bool inhibited);

	// What a support report (report/) says of the connection: the viewer,
	// what it negotiated, and the rate control's state now. Plain text.
	std::string status_text() const;
	// Asks the viewer for its side of the report (DiagnosticsRequest,
	// gdp-spec.md §7.11): `done` gets its DiagnosticsReport's text, or a
	// sentence saying why there is none if the viewer leaves first. False,
	// and `done` dropped, with no viewer or a request already waiting. The
	// viewer may never answer: cancel_client_diagnostics() gives up.
	bool request_client_diagnostics(std::function<void(std::string)> done);
	void cancel_client_diagnostics() { diagnostics_done_ = nullptr; }

	// Ends the viewer's connection with `code` (gdp-spec.md §12).
	void close_viewer(uint64_t code);

private:
	struct Pending {
		std::unique_ptr<gdp::Connection> conn;
		gdp::Stream *control = nullptr;
		gdp::Stream *input = nullptr;
		gdp::FrameReader reader;
		uint64_t deadline_us = 0;
		std::string source;
		// Its SessionHello, once read; acted on in poll().
		std::unique_ptr<gdp::session::SessionHello> hello;
		bool done = false; // promoted or closed; erased on the next poll()
	};
	struct Viewer {
		std::unique_ptr<gdp::Connection> conn;
		gdp::Stream *control = nullptr;
		gdp::Stream *input = nullptr;
		gdp::FrameReader control_reader;
		gdp::FrameReader input_reader;
		bool accepted = false;
		bool closed = false;
		bool bt709 = false;
		gdp::SessionClock clock;
		uint32_t next_frame_id = 0;
		uint32_t last_keyframe_id = 0;
		bool sent_keyframe = false;
		int announced_width = 0;
		int announced_height = 0;
		uint32_t refresh_mhz = 60000;
		// The scale last reported (OutputDescriptor.display.scale), and when
		// output_scale was last asked.
		double announced_scale = 1.0;
		uint64_t scale_checked_us = 0;
		// Loss repair (§7.5): the newest lost frame already acted on, and a
		// repair owed for owed_newest_lost once the profile's least interval
		// between repair keyframes is up.
		bool have_reported_loss = false;
		uint32_t newest_lost = 0;
		uint64_t last_repair_us = 0;
		bool repair_owed = false;
		uint32_t owed_newest_lost = 0;
		// Rate control (§7.5, rate/): the target, the path's measured rate
		// for pacing, and with "fec" the parity. What the transport counted
		// at the last report, and the worst send backlog and the frames
		// skipped for it since.
		std::unique_ptr<RateController> rate;
		PathRateEstimator path_rate;
		std::unique_ptr<FecController> fec;
		gdp::Connection::DatagramStats last_datagram_stats;
		uint64_t max_queue_age_since_report = 0;
		uint32_t frames_skipped_since_report = 0;
		uint32_t encoder_bps = 0;
		uint64_t pacing_bps = 0;
		uint64_t logged_pacing_bps = 0;
		double logged_fec_ratio = 0;
		size_t slice_payload = 0;
		std::vector<uint8_t> fec_scratch;
		// The last report's highest_frame_id_acked: what is below it in the
		// next report's bitmap was reported already.
		bool have_stats = false;
		uint32_t last_highest_acked = 0;
		bool refine = false;
		// The frames sent recently, by frame_id % kSentFrames.
		struct SentFrame {
			uint32_t frame_id = 0;
			uint64_t seq = 0;
			bool layer_only = false;
			bool valid = false;
		};
		static constexpr size_t kSentFrames = 256;
		std::vector<SentFrame> sent_frames = std::vector<SentFrame>(kSentFrames);
		bool relative_pointer = false;
		std::string client_name;
		// ResolutionChanges passed on and not yet answered (§7.2): answered
		// by the frames' new size, or as they are at resize_answer_due_us.
		uint32_t resize_answers_owed = 0;
		uint64_t resize_answer_due_us = 0;
		bool clipboard = false;
		gdp::ClipboardEcho clipboard_echo;
		uint16_t next_audio_seq = 0;
		bool microphone = false;
		bool file = false;
		bool file_clipboard = false;
		bool file_share = false;
		// For status_text(): what it negotiated.
		std::string codec;
		std::string capabilities;
	};

	void on_new_connection(std::unique_ptr<gdp::Connection> conn);
	void on_pending_hello(Pending *p, const gdp::session::SessionHello &hello);
	void accept_viewer(Pending *p, const gdp::session::SessionHello &hello, const std::string &codec);
	void on_control(const gdp::session::ControlEnvelope &env);
	void on_input(const gdp::session::InputEnvelope &env);
	void on_stats(const gdp::session::StatsReport &stats);
	void on_stream_stats(uint32_t rtt_us, const gdp::session::StreamStats &s);
	// The loss newly reported up to `highest`: refinement layers redone,
	// and a keyframe for the newest lost frame that carried video.
	void repair_loss(uint32_t highest, uint64_t new_loss, uint64_t loss_bitmap);
	// A repair keyframe owed, if the profile's interval is up and no
	// keyframe since has done it.
	void service_owed_repair();
	// The encoder's share of the rate controller's target, to
	// bitrate_changed if it moved (or `force`).
	void apply_bitrate(uint64_t interval_us, bool force);
	// Video pacing from the target and the path's measured rate.
	void apply_pacing();
	void send_displays_changed();
	void send_desktop_state();
	// The frame rate to run at for a viewer's refresh_mhz (§6.2): the
	// nearest whole Hz from 30 to max_refresh_hz, or 60 for none.
	uint32_t frame_rate_for(uint32_t refresh_mhz) const;
	// Applies a frame rate: frame_rate_changed, if it is new. Returns whether.
	bool set_frame_rate(uint32_t hz);
	// The viewer and what it negotiated, a line each, for status_text().
	std::string viewer_summary() const;
	// Passes a size and scale the viewer asked for to resize_requested, if
	// §7.2 allows the size and they aren't the output's already. Returns
	// whether it did.
	bool request_size(const gdp::session::DisplayDescriptor &d);
	// Sends the DisplaysChanged still owed to ResolutionChanges.
	void answer_resizes();
	void send_control(const google::protobuf::MessageLite &env);
	void detach_viewer(const char *why);
	void enforce_pending_limits(const std::string &source);

	Config config_;
	Hooks hooks_;
	gdp::Transport transport_;
	std::list<std::unique_ptr<Pending>> pending_;
	std::unique_ptr<Viewer> viewer_;
	CursorImage cursor_; // the latest shape, resent to each new viewer
	bool have_cursor_ = false;
	std::function<void(std::string)> diagnostics_done_;
	bool idle_inhibited_ = false;
	// The last viewer accepted, and when it left: for status_text() once
	// it's gone.
	std::string last_viewer_;
};

} // namespace shade
