// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// SHIM: mp::Log (declared in the copied Log.h) to logcat, under the app's own tag, so the
// Library's files (3dgs_common/browser/) log next to main.cpp's lines. Debug lines only
// with the system property debug.dxr.gs.log_debug set to 1.
#include "Log.h"

#include <android/log.h>
#include <sys/system_properties.h>

#include <cstdarg>
#include <cstring>

namespace mp {

void Log(LogLevel level, const char* fmt, ...) {
    if (level == LogLevel::Debug) {
        static const bool debug = [] {
            char prop[PROP_VALUE_MAX] = {};
            return __system_property_get("debug.dxr.gs.log_debug", prop) > 0 && prop[0] == '1';
        }();
        if (!debug) return;
    }
    const int prio = level == LogLevel::Error  ? ANDROID_LOG_ERROR
                     : level == LogLevel::Warn ? ANDROID_LOG_WARN
                     : level == LogLevel::Info ? ANDROID_LOG_INFO
                                               : ANDROID_LOG_DEBUG;
    va_list args;
    va_start(args, fmt);
    __android_log_vprint(prio, "gausssplat_vk_android", fmt, args);
    va_end(args);
}

}  // namespace mp
