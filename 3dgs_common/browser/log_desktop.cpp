// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// SHIM: mp::Log (declared in the copied Log.h) for the desktop legs, so the copied browser
// files log next to the app's own lines: on Windows into the app's log file (displayxr-
// common's logging.h, which windows/main.cpp opens), on macOS and Linux to stdout / stderr
// in the apps' own "[INFO]  ..." form. Debug lines only with DXR_GS_LOG_DEBUG=1.
#include "Log.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>

#if defined(_WIN32)
// displayxr-common's logging.h (linked through displayxr::common), declared here so this
// file does not pull in its LOG_* macros, which share the copied Log.h's names.
void Log(const char *level, const char *format, ...);
#endif

namespace mp {

void Log(LogLevel level, const char *fmt, ...)
{
	if (level == LogLevel::Debug) {
		static const bool debug = [] {
			const char *v = std::getenv("DXR_GS_LOG_DEBUG");
			return v != nullptr && v[0] == '1';
		}();
		if (!debug) return;
	}
	char line[1024];
	va_list args;
	va_start(args, fmt);
	std::vsnprintf(line, sizeof(line), fmt, args);
	va_end(args);
	const char *tag = level == LogLevel::Error  ? "ERROR"
	                  : level == LogLevel::Warn ? "WARN"
	                  : level == LogLevel::Info ? "INFO"
	                                            : "DEBUG";
#if defined(_WIN32)
	::Log(tag, "%s", line);
#else
	std::fprintf(level == LogLevel::Info || level == LogLevel::Debug ? stdout : stderr, "[%s]%s %s\n", tag,
	             level == LogLevel::Error ? "" : (level == LogLevel::Debug ? "" : " "), line);
#endif
}

} // namespace mp
