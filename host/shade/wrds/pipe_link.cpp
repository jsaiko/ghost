// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "pipe_link.hpp"

#include "wrds_log.hpp"

namespace wrds {

namespace {

std::string to_utf8(const std::wstring& s)
{
    if (s.empty()) {
        return {};
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring from_utf8(const uint8_t* p, size_t len)
{
    if (len == 0) {
        return {};
    }
    const char* s = reinterpret_cast<const char*>(p);
    int n = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(len), out.data(), n);
    return out;
}

void put_u32(std::vector<uint8_t>& b, uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        b.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
}

uint32_t get_u32(const uint8_t* p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

}  // namespace

FrameWriter::FrameWriter(MsgType type)
{
    buf_.assign(4, 0);
    buf_.push_back(type);
}

FrameWriter& FrameWriter::u32(uint32_t v)
{
    put_u32(buf_, v);
    return *this;
}

FrameWriter& FrameWriter::str(const std::wstring& s)
{
    std::string u = to_utf8(s);
    put_u32(buf_, static_cast<uint32_t>(u.size()));
    buf_.insert(buf_.end(), u.begin(), u.end());
    SecureZeroMemory(u.data(), u.size());
    return *this;
}

const std::vector<uint8_t>& FrameWriter::bytes()
{
    uint32_t len = static_cast<uint32_t>(buf_.size() - 4);
    for (int i = 0; i < 4; ++i) {
        buf_[i] = static_cast<uint8_t>(len >> (8 * i));
    }
    return buf_;
}

FrameReader::FrameReader(const std::vector<uint8_t>& body)
    : body_(body), type_(body.empty() ? MsgType(0) : MsgType(body[0])), ok_(!body.empty())
{
}

uint32_t FrameReader::u32()
{
    if (!ok_ || body_.size() - pos_ < 4) {
        ok_ = false;
        return 0;
    }
    uint32_t v = get_u32(&body_[pos_]);
    pos_ += 4;
    return v;
}

std::wstring FrameReader::str()
{
    uint32_t len = u32();
    if (!ok_ || body_.size() - pos_ < len) {
        ok_ = false;
        return {};
    }
    std::wstring s = from_utf8(body_.data() + pos_, len);
    pos_ += len;
    return s;
}

PipeLink::PipeLink(HANDLE pipe) : pipe_(pipe)
{
    read_ov_.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

PipeLink::~PipeLink()
{
    close();
    CloseHandle(read_ov_.hEvent);
    SecureZeroMemory(read_buf_, sizeof read_buf_);
    SecureZeroMemory(pending_.data(), pending_.size());
}

bool PipeLink::send(FrameWriter& frame)
{
    const std::vector<uint8_t>& b = frame.bytes();
    std::lock_guard lock(send_mutex_);
    if (closed_) {
        return false;
    }
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD n = 0;
    bool ok = WriteFile(pipe_, b.data(), static_cast<DWORD>(b.size()), nullptr, &ov) != 0;
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        // A ghostd.exe that stops reading must not stall TermService's
        // threads, which send most events.
        if (WaitForSingleObject(ov.hEvent, 5000) != WAIT_OBJECT_0) {
            CancelIoEx(pipe_, &ov);
        }
        ok = GetOverlappedResult(pipe_, &ov, &n, TRUE) != 0;
    } else if (ok) {
        ok = GetOverlappedResult(pipe_, &ov, &n, TRUE) != 0;
    }
    CloseHandle(ov.hEvent);
    return ok && n == b.size();
}

bool PipeLink::trace(const std::wstring& text)
{
    FrameWriter f(kTrace);
    f.str(text);
    return send(f);
}

bool PipeLink::start_read()
{
    if (read_pending_) {
        return true;
    }
    ResetEvent(read_ov_.hEvent);
    if (!ReadFile(pipe_, read_buf_, sizeof read_buf_, nullptr, &read_ov_)) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            return false;
        }
    }
    // Pending or done at once: either way the event is (or will be) set.
    read_pending_ = true;
    return true;
}

bool PipeLink::finish_read(std::vector<std::vector<uint8_t>>& frames)
{
    if (!read_pending_) {
        return false;
    }
    DWORD n = 0;
    BOOL ok = GetOverlappedResult(pipe_, &read_ov_, &n, FALSE);
    if (!ok && GetLastError() == ERROR_IO_INCOMPLETE) {
        return true;
    }
    read_pending_ = false;
    if (!ok || n == 0) {
        return false;
    }
    pending_.insert(pending_.end(), read_buf_, read_buf_ + n);
    while (pending_.size() >= 4) {
        uint32_t len = get_u32(pending_.data());
        if (len == 0 || len > kMaxFrame) {
            WRDS_LOG(L"pipe: bad frame length %u", len);
            return false;
        }
        if (pending_.size() - 4 < len) {
            break;
        }
        frames.emplace_back(pending_.begin() + 4, pending_.begin() + 4 + len);
        SecureZeroMemory(pending_.data(), 4 + len);
        pending_.erase(pending_.begin(), pending_.begin() + 4 + len);
    }
    return true;
}

void PipeLink::close()
{
    std::lock_guard lock(send_mutex_);
    if (closed_) {
        return;
    }
    closed_ = true;
    if (read_pending_) {
        CancelIoEx(pipe_, &read_ov_);
        DWORD n = 0;
        GetOverlappedResult(pipe_, &read_ov_, &n, TRUE);
        read_pending_ = false;
    }
    // Only closed, not DisconnectNamedPipe'd: that would discard what
    // ghostd.exe hasn't read yet, often the last word (FAILED, CLOSED). It
    // reads that, then the end of the pipe.
    CloseHandle(pipe_);
    pipe_ = INVALID_HANDLE_VALUE;
}

}  // namespace wrds
