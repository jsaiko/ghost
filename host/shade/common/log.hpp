// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// The logger every C++ program of the Windows host shares. One line per
// message on stderr, written whole under a lock so threads never
// interleave, with a local HH:MM:SS.mmm timestamp and the source file's
// base name. The SHADE_LOG_* macros are the call-site interface.
#pragma once

#include <sal.h>

#include <cstddef>
#include <string>

namespace shade {

enum class LogLevel {
	Error = 1,
	Info = 2,
	Debug = 3,
};

// Sets the threshold: messages above it are dropped. Messages logged before
// init are written at the default, Info.
void log_init(LogLevel level);

bool log_enabled(LogLevel level);

// The last lines written (about kLogRecentBytes of them), oldest first: what
// a support report (shade --report) includes of this process's log,
// which goes wherever its stderr does.
constexpr size_t kLogRecentBytes = 256 * 1024;
std::string log_recent();

void log_write(LogLevel level, const char *file, int line, _Printf_format_string_ const char *fmt, ...);

} // namespace shade

#define SHADE_LOG(level, ...)                                                                                \
	do {                                                                                                     \
		if (::shade::log_enabled(level))                                                                     \
			::shade::log_write(level, __FILE__, __LINE__, __VA_ARGS__);                                      \
	} while (0)

#define SHADE_LOG_ERROR(...) SHADE_LOG(::shade::LogLevel::Error, __VA_ARGS__)
#define SHADE_LOG_INFO(...) SHADE_LOG(::shade::LogLevel::Info, __VA_ARGS__)
#define SHADE_LOG_DEBUG(...) SHADE_LOG(::shade::LogLevel::Debug, __VA_ARGS__)
