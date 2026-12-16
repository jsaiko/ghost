// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "wrds_log.hpp"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <mutex>

namespace wrds {

namespace {

std::mutex g_mutex;
HANDLE g_file = INVALID_HANDLE_VALUE;
bool g_tried = false;

void open_locked()
{
    g_tried = true;
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"ProgramData", path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 32) {
        wcscpy_s(path, L"C:\\ProgramData");
    }
    wcscat_s(path, L"\\ghost\\wrds\\wrds.log");
    g_file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

}  // namespace

void log(const wchar_t* fmt, ...)
{
    wchar_t msg[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _TRUNCATE, fmt, ap);
    va_end(ap);

    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t line[2200];
    _snwprintf_s(line, _TRUNCATE, L"%04u-%02u-%02u %02u:%02u:%02u.%03u [%lu] %s\r\n", t.wYear, t.wMonth, t.wDay,
                 t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId(), msg);
    OutputDebugStringW(line);

    char utf8[6600];
    int len = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof utf8, nullptr, nullptr);
    if (len <= 1) {
        return;
    }
    std::lock_guard lock(g_mutex);
    if (!g_tried) {
        open_locked();
    }
    if (g_file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(g_file, utf8, static_cast<DWORD>(len - 1), &written, nullptr);
    }
}

const wchar_t* hr_text(long hr, wchar_t* buf, unsigned buf_len)
{
    wchar_t text[512] = L"";
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(hr), 0,
                   text, 512, nullptr);
    for (size_t i = wcslen(text); i > 0 && (text[i - 1] == L'\r' || text[i - 1] == L'\n' || text[i - 1] == L' ');
         --i) {
        text[i - 1] = 0;
    }
    _snwprintf_s(buf, buf_len, _TRUNCATE, L"0x%08lx%s%s", static_cast<unsigned long>(hr), text[0] ? L" " : L"",
                 text);
    return buf;
}

}  // namespace wrds
