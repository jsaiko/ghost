// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "audio_log.hpp"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <mutex>

namespace ghost_audio {

namespace {

std::mutex g_mutex;
HANDLE g_file = INVALID_HANDLE_VALUE;
bool g_tried = false;
wchar_t g_process[64] = L"?";

void open_locked()
{
    g_tried = true;
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"ProgramData", path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 32) {
        wcscpy_s(path, L"C:\\ProgramData");
    }
    wcscat_s(path, L"\\ghost\\audio\\audio.log");
    g_file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    wchar_t exe[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        const wchar_t* base = wcsrchr(exe, L'\\');
        wcsncpy_s(g_process, base ? base + 1 : exe, _TRUNCATE);
    }
}

}  // namespace

void log(const wchar_t* fmt, ...)
{
    wchar_t msg[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _TRUNCATE, fmt, ap);
    va_end(ap);

    std::lock_guard lock(g_mutex);
    if (!g_tried) {
        open_locked();
    }
    if (g_file == INVALID_HANDLE_VALUE) {
        return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    wchar_t line[1280];
    int len = _snwprintf_s(line, _TRUNCATE, L"%04u-%02u-%02u %02u:%02u:%02u.%03u [%lu %s s%lu %lu] %s\r\n", t.wYear,
                           t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId(),
                           g_process, session, GetCurrentThreadId(), msg);
    if (len < 0) {
        len = static_cast<int>(wcslen(line));
    }
    char utf8[4096];
    int n = WideCharToMultiByte(CP_UTF8, 0, line, len, utf8, sizeof utf8, nullptr, nullptr);
    DWORD written = 0;
    WriteFile(g_file, utf8, static_cast<DWORD>(n), &written, nullptr);
}

}  // namespace ghost_audio
