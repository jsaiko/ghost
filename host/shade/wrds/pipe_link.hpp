// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The control pipe between ghostd.exe and ghost-wrds, \\.\pipe\ghost-wrds.
//
// ghost-wrds is the server: it lives in TermService, which runs as
// NetworkService, and only SYSTEM and Administrators may open the pipe.
// ghostd.exe checks the server is TermService's process before it sends
// credentials (service/src/wrds.rs).
//
// One pipe connection is one RDS connection: ghostd.exe sends CONNECT, the
// provider hands TermService a connection and reports what TermService does
// with it, and closing the pipe (or DISCONNECT) breaks the connection, which
// leaves the Windows session disconnected, as an RDP client closing would.
//
// Frames: u32 LE body length, then the body: a u8 type, then the type's
// fields in order. A u32 is 4 bytes LE; a string is a u32 byte length and
// that much UTF-8.
//
//   ghostd.exe -> ghost-wrds
//     1 CONNECT       user, domain, password (strings), width, height (u32),
//                     client name, client address (strings)
//     2 DISCONNECT
//     3 SIZE          width, height, refresh rate in Hz (u32; 0 is 60), DPI
//                     scale in percent (u32; 0 keeps it): the size and scale
//                     the session should be, passed to ghost-idd now or
//                     once it loads (idd/ghost_idd_ioctl.h)
//   ghost-wrds -> ghostd.exe
//     101 TRACE        text: what TermService just did, for ghostd's log
//     102 SESSION_ID   session id (u32): the session TermService created
//     103 LOGGED_ON    session id (u32), user, domain: the user is signed in
//                      to that session (it may be another one, an old
//                      disconnected session TermService reconnected)
//     104 FAILED       hresult (u32), text
//     105 DISCONNECTED the session was disconnected from this connection
//     106 CLOSED       TermService is done with the connection
//     107 INPUT_DEVICES keyboard, mouse (u32): the control handles of the
//                      session's input devices, in TermService's process,
//                      for ghostd.exe to duplicate into shade, which
//                      sends input through them (input_devices.hpp); 0 when
//                      the session has none. Sent from GetInputHandles,
//                      right after SESSION_ID.
//     108 VIRTUAL_CHANNEL name (string), handle (u32): TermService opened
//                      the session's static virtual channel `name`
//                      (RDPDR), and this is shade's end of it, a
//                      message-mode pipe handle in TermService's process,
//                      for ghostd.exe to duplicate into shade. Valid
//                      until the connection closes.

#pragma once

#include <windows.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace wrds {

// The test (tests/wrds_test.cpp) builds the provider with a name of its own.
#ifndef WRDS_PIPE_NAME
#define WRDS_PIPE_NAME L"\\\\.\\pipe\\ghost-wrds"
#endif
constexpr wchar_t kPipeName[] = WRDS_PIPE_NAME;
constexpr uint32_t kMaxFrame = 64 * 1024;

// The client product id ghost-wrds gives its sessions (WTSClientProductId),
// which tells ghostd.exe a session is GDP's even while it's disconnected:
// "GD". service/src/launch.rs has the same.
constexpr USHORT kGdpClientProductId = 0x4744;

enum MsgType : uint8_t {
    kConnect = 1,
    kDisconnect = 2,
    kSize = 3,
    kTrace = 101,
    kSessionId = 102,
    kLoggedOn = 103,
    kFailed = 104,
    kDisconnected = 105,
    kClosed = 106,
    kInputDevices = 107,
    kVirtualChannel = 108,
};

// Builds one frame.
class FrameWriter {
public:
    explicit FrameWriter(MsgType type);
    FrameWriter& u32(uint32_t v);
    FrameWriter& str(const std::wstring& s);
    // The finished frame, length prefix filled in.
    const std::vector<uint8_t>& bytes();

private:
    std::vector<uint8_t> buf_;
};

// Reads one frame's fields; any read past the end fails the reader.
class FrameReader {
public:
    explicit FrameReader(const std::vector<uint8_t>& body);
    MsgType type() const { return type_; }
    uint32_t u32();
    std::wstring str();
    bool ok() const { return ok_; }

private:
    const std::vector<uint8_t>& body_;
    size_t pos_ = 1;
    MsgType type_;
    bool ok_;
};

// One connected pipe instance, opened for overlapped I/O: a single thread
// reads, and any thread may send.
class PipeLink {
public:
    explicit PipeLink(HANDLE pipe);
    ~PipeLink();
    PipeLink(const PipeLink&) = delete;
    PipeLink& operator=(const PipeLink&) = delete;

    // Sends a frame; false once the pipe is closed or broken. Thread-safe.
    bool send(FrameWriter& frame);
    bool trace(const std::wstring& text);

    // Reading: start_read() issues a read, read_event() is signalled when
    // it completes, and finish_read() collects it and any whole frames,
    // false once the peer has gone. Only the reading thread calls these.
    bool start_read();
    HANDLE read_event() const { return read_ov_.hEvent; }
    bool finish_read(std::vector<std::vector<uint8_t>>& frames);

    // Ends I/O and closes the pipe; sends fail from then on.
    void close();

private:
    std::mutex send_mutex_;
    HANDLE pipe_;
    bool closed_ = false;
    OVERLAPPED read_ov_{};
    bool read_pending_ = false;
    uint8_t read_buf_[4096];
    std::vector<uint8_t> pending_;
};

}  // namespace wrds
