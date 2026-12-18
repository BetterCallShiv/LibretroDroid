/*
 *     Copyright (C) 2019  Filippo Scognamiglio
 *
 *     This program is free software: you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation, either version 3 of the License, or
 *     (at your option) any later version.
 *
 *     This program is distributed in the hope that it will be useful,
 *     but WITHOUT ANY WARRANTY; without even the implied warranty of
 *     MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *     GNU General Public License for more details.
 *
 *     You should have received a copy of the GNU General Public License
 *     along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef LIBRETRODROID_LOG_H
#define LIBRETRODROID_LOG_H

#define MODULE_NAME "libretrodroid"

#include <android/log.h>
#include <atomic>
#include <cstdarg>
#include <string>

namespace libretrodroid {

namespace NativeLog {

namespace detail {
inline std::atomic<bool> debugEnabled { false };
inline std::atomic<bool> verboseEnabled { false };
inline std::atomic<bool> glesDebugEnabled { false };
inline std::atomic<bool> fileLoggingEnabled { false };
}

inline bool isDebugEnabled() {
    return detail::debugEnabled.load(std::memory_order_relaxed);
}

inline bool isVerboseEnabled() {
    return detail::verboseEnabled.load(std::memory_order_relaxed);
}

inline bool isGlesDebugEnabled() {
    return detail::glesDebugEnabled.load(std::memory_order_relaxed);
}

inline bool isFileLoggingEnabled() {
    return detail::fileLoggingEnabled.load(std::memory_order_relaxed);
}

void configure(
    const std::string& logFilePath,
    bool debugEnabled,
    bool verboseEnabled,
    bool glesDebugEnabled
);

void flush();

void logWrite(int priority, const char* tag, const char* message);

void appendToFile(int priority, const char* tag, const char* message);

void logVPrint(int priority, const char* tag, const char* fmt, va_list args);

void logPrint(int priority, const char* tag, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));

}

bool initializeGLESLogCallbackIfNeeded();

}

#define LOGV(...) do { \
    if (::libretrodroid::NativeLog::isVerboseEnabled()) { \
        ::libretrodroid::NativeLog::logPrint(ANDROID_LOG_VERBOSE, MODULE_NAME, __VA_ARGS__); \
    } \
} while (0)

#define LOGD(...) do { \
    if (::libretrodroid::NativeLog::isDebugEnabled()) { \
        ::libretrodroid::NativeLog::logPrint(ANDROID_LOG_DEBUG, MODULE_NAME, __VA_ARGS__); \
    } \
} while (0)

#define LOGI(...) ::libretrodroid::NativeLog::logPrint(ANDROID_LOG_INFO, MODULE_NAME, __VA_ARGS__)
#define LOGW(...) ::libretrodroid::NativeLog::logPrint(ANDROID_LOG_WARN, MODULE_NAME, __VA_ARGS__)
#define LOGE(...) ::libretrodroid::NativeLog::logPrint(ANDROID_LOG_ERROR, MODULE_NAME, __VA_ARGS__)
#define LOGF(...) ::libretrodroid::NativeLog::logPrint(ANDROID_LOG_FATAL, MODULE_NAME, __VA_ARGS__)

#endif //LIBRETRODROID_LOG_H
