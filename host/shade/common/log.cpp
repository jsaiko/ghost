// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "common/log.hpp"

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace shade {

namespace {

std::atomic<int> g_level{(int)LogLevel::Info};
std::mutex g_write_mutex;

const char *base_name(const char *path) {
	const char *base = path;
	for (const char *p = path; *p; ++p) {
		if (*p == '/' || *p == '\\') {
			base = p + 1;
		}
	}
	return base;
}

const char *level_tag(LogLevel level) {
	switch (level) {
	case LogLevel::Error:
		return "E";
	case LogLevel::Info:
		return "I";
	case LogLevel::Debug:
		return "D";
	}
	return "?";
}

} // namespace

void log_init(LogLevel level) {
	g_level.store((int)level);
}

bool log_enabled(LogLevel level) {
	return (int)level <= g_level.load(std::memory_order_relaxed);
}

void log_write(LogLevel level, const char *file, int line, const char *fmt, ...) {
	char message[2048];
	va_list args;
	va_start(args, fmt);
	vsnprintf(message, sizeof message, fmt, args);
	va_end(args);

	SYSTEMTIME now;
	GetLocalTime(&now);
	char out[2300];
	snprintf(out, sizeof out, "%02u:%02u:%02u.%03u %s %s:%d: %s\n", now.wHour, now.wMinute, now.wSecond,
		now.wMilliseconds, level_tag(level), base_name(file), line, message);

	std::lock_guard<std::mutex> lock(g_write_mutex);
	fputs(out, stderr);
	fflush(stderr);
}

} // namespace shade
