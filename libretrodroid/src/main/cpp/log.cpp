/*
 *     Copyright (C) 2026  AlphaLemuroid / LibretroDroid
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



#include "log.h"

#include <GLES2/gl2.h>
#include <EGL/egl.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace libretrodroid {

namespace {

constexpr uint64_t MAX_NATIVE_LOG_BYTES = 10ULL * 1024ULL * 1024ULL;
constexpr size_t MAX_LOG_TAG_LEN = 64;
constexpr GLenum LRD_GL_DEBUG_OUTPUT = 0x92E0;
constexpr GLenum LRD_GL_DEBUG_TYPE_ERROR = 0x824C;
constexpr GLenum LRD_GL_DEBUG_SEVERITY_HIGH = 0x9146;
constexpr GLenum LRD_GL_DEBUG_SEVERITY_MEDIUM = 0x9147;

std::mutex gLogFileMutex;
FILE* gLogFile = nullptr;
std::string gLogFilePath;
uint64_t gBytesWritten = 0;

[[maybe_unused]] const char* pickStrerrorText(int rc, const char* buf) {
    return (rc == 0 && buf != nullptr && buf[0] != '\0') ? buf : "unknown error";
}

[[maybe_unused]] const char* pickStrerrorText(const char* msg, const char* buf) {
    if (msg != nullptr && msg[0] != '\0') {
        return msg;
    }
    return (buf != nullptr && buf[0] != '\0') ? buf : "unknown error";
}

std::string formatErrno(int err) {
    char buf[128] {};
    return pickStrerrorText(::strerror_r(err, buf, sizeof(buf)), buf);
}

char priorityToChar(int priority) {
    switch (priority) {
        case ANDROID_LOG_VERBOSE: return 'V';
        case ANDROID_LOG_DEBUG: return 'D';
        case ANDROID_LOG_INFO: return 'I';
        case ANDROID_LOG_WARN: return 'W';
        case ANDROID_LOG_ERROR: return 'E';
        case ANDROID_LOG_FATAL: return 'F';
        default: return '?';
    }
}

void formatTimestamp(char* buffer, size_t size) {
    const auto now = std::chrono::system_clock::now();
    const auto millisTotal = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const auto wholeSeconds = millisTotal >= 0
        ? (millisTotal / 1000)
        : ((millisTotal - 999) / 1000);
    const std::time_t seconds = static_cast<std::time_t>(wholeSeconds);
    const int millis = static_cast<int>(millisTotal - wholeSeconds * 1000);

    std::tm tmLocal {};
    if (::localtime_r(&seconds, &tmLocal) == nullptr) {
        std::snprintf(buffer, size, "1970-01-01 00:00:00.000");
        return;
    }
    std::snprintf(
        buffer,
        size,
        "%04d-%02d-%02d %02d:%02d:%02d.%03d",
        tmLocal.tm_year + 1900,
        tmLocal.tm_mon + 1,
        tmLocal.tm_mday,
        tmLocal.tm_hour,
        tmLocal.tm_min,
        tmLocal.tm_sec,
        millis
    );
}

void closeLogFileLocked() {
    if (gLogFile != nullptr) {
        std::fflush(gLogFile);
        std::fclose(gLogFile);
        gLogFile = nullptr;
    }
    gBytesWritten = 0;
}

bool openLogFileLocked(const char* failureVerb) {
    const int fd = ::open(
        gLogFilePath.c_str(),
        O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
        0644
    );
    if (fd < 0) {
        const int err = errno;
        NativeLog::detail::fileLoggingEnabled.store(false, std::memory_order_release);
        __android_log_print(
            ANDROID_LOG_WARN,
            MODULE_NAME,
            "Failed to %s native log file %s: errno=%d (%s)",
            failureVerb,
            gLogFilePath.c_str(),
            err,
            formatErrno(err).c_str()
        );
        gBytesWritten = 0;
        return false;
    }

    gLogFile = ::fdopen(fd, "a");
    if (gLogFile == nullptr) {
        const int err = errno;
        ::close(fd);
        NativeLog::detail::fileLoggingEnabled.store(false, std::memory_order_release);
        __android_log_print(
            ANDROID_LOG_WARN,
            MODULE_NAME,
            "Failed to attach stream to native log file %s: errno=%d (%s)",
            gLogFilePath.c_str(),
            err,
            formatErrno(err).c_str()
        );
        gBytesWritten = 0;
        return false;
    }

    struct stat st {};
    if (::fstat(::fileno(gLogFile), &st) == 0 && st.st_size > 0) {
        gBytesWritten = static_cast<uint64_t>(st.st_size);
    } else {
        gBytesWritten = 0;
    }
    NativeLog::detail::fileLoggingEnabled.store(true, std::memory_order_release);
    return true;
}

bool isCurrentLogFileUnlinkedLocked() {
    if (gLogFile == nullptr) {
        return false;
    }
    struct stat st {};
    return ::fstat(::fileno(gLogFile), &st) == 0 && st.st_nlink == 0;
}

void rotateLogFileIfNeededLocked(size_t incomingBytes) {
    if (gLogFile == nullptr || gLogFilePath.empty()) {
        return;
    }
    if (gBytesWritten == 0 || gBytesWritten + incomingBytes <= MAX_NATIVE_LOG_BYTES) {
        return;
    }

    std::fflush(gLogFile);
    std::fclose(gLogFile);
    gLogFile = nullptr;

    const std::string rotatedPath = gLogFilePath + ".1";
    std::remove(rotatedPath.c_str());
    if (std::rename(gLogFilePath.c_str(), rotatedPath.c_str()) != 0 && errno != ENOENT) {
        const int err = errno;
        NativeLog::detail::fileLoggingEnabled.store(false, std::memory_order_release);
        __android_log_print(
            ANDROID_LOG_WARN,
            MODULE_NAME,
            "Failed to rotate native log %s: errno=%d (%s)",
            gLogFilePath.c_str(),
            err,
            formatErrno(err).c_str()
        );
        gBytesWritten = 0;
        return;
    }

    openLogFileLocked("reopen rotated");
}

void sanitizeTag(const char* tag, char* outTag, size_t outSize) {
    if (outSize == 0) {
        return;
    }
    const char* src = (tag != nullptr && tag[0] != '\0') ? tag : MODULE_NAME;
    size_t len = 0;
    while (src[len] != '\0' && len + 1 < outSize) {
        const char ch = src[len];
        outTag[len] = (ch == '\n' || ch == '\r') ? ' ' : ch;
        ++len;
    }
    outTag[len] = '\0';
}

bool writeSingleLineLocked(
    const char* prefix,
    size_t prefixLen,
    const char* lineStart,
    size_t lineLen
) {
    if (gLogFile == nullptr) {
        return false;
    }

    const size_t wrotePrefix = std::fwrite(prefix, 1, prefixLen, gLogFile);
    const size_t wroteLine = lineLen > 0 ? std::fwrite(lineStart, 1, lineLen, gLogFile) : 0;
    const size_t wroteNewline = std::fwrite("\n", 1, 1, gLogFile);
    gBytesWritten += wrotePrefix + wroteLine + wroteNewline;

    if (wrotePrefix != prefixLen || wroteLine != lineLen || wroteNewline != 1 || std::ferror(gLogFile) != 0) {
        closeLogFileLocked();
        NativeLog::detail::fileLoggingEnabled.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

void writeMessageToFile(int priority, const char* tag, const char* message) {
    if (!NativeLog::isFileLoggingEnabled()) {
        return;
    }

    char cleanTag[MAX_LOG_TAG_LEN + 1];
    sanitizeTag(tag, cleanTag, sizeof(cleanTag));
    const char* safeMsg = (message != nullptr) ? message : "";

    size_t msgLen = std::strlen(safeMsg);
    while (msgLen > 0 && (safeMsg[msgLen - 1] == '\n' || safeMsg[msgLen - 1] == '\r')) {
        msgLen--;
    }

    size_t lineCount = 1;
    for (size_t i = 0; i < msgLen; ++i) {
        if (safeMsg[i] == '\n') {
            ++lineCount;
        }
    }

    const int pid = static_cast<int>(::getpid());
    const long tid = static_cast<long>(::syscall(SYS_gettid));
    const char levelChar = priorityToChar(priority);

    std::lock_guard<std::mutex> lock(gLogFileMutex);
    if (gLogFile == nullptr) {
        return;
    }
    if (isCurrentLogFileUnlinkedLocked()) {
        closeLogFileLocked();
        if (!openLogFileLocked("reopen unlinked")) {
            return;
        }
    }

    char timestamp[32];
    formatTimestamp(timestamp, sizeof(timestamp));

    char prefix[192];
    const int prefixLenRaw = std::snprintf(
        prefix,
        sizeof(prefix),
        "%s %d-%ld %c/%s: ",
        timestamp,
        pid,
        tid,
        levelChar,
        cleanTag
    );
    if (prefixLenRaw <= 0) {
        return;
    }
    const size_t prefixLen = std::min(static_cast<size_t>(prefixLenRaw), sizeof(prefix) - 1);

    const size_t estimatedBytes = prefixLen * lineCount + msgLen + lineCount;
    rotateLogFileIfNeededLocked(estimatedBytes);
    if (gLogFile == nullptr) {
        return;
    }

    if (msgLen == 0) {
        writeSingleLineLocked(prefix, prefixLen, "", 0);
    } else {
        size_t start = 0;
        for (size_t i = 0; i <= msgLen; ++i) {
            if (i == msgLen || safeMsg[i] == '\n') {
                size_t segLen = i - start;
                if (segLen > 0 && safeMsg[start + segLen - 1] == '\r') {
                    segLen--;
                }
                if (!writeSingleLineLocked(prefix, prefixLen, safeMsg + start, segLen)) {
                    return;
                }
                start = i + 1;
            }
        }
    }

    if (gLogFile != nullptr && std::fflush(gLogFile) != 0) {
        closeLogFileLocked();
        NativeLog::detail::fileLoggingEnabled.store(false, std::memory_order_release);
    }
}

bool hasGlExtension(const char* extensions, const char* target) {
    if (extensions == nullptr || target == nullptr) {
        return false;
    }
    const size_t targetLen = std::strlen(target);
    const char* cursor = extensions;
    while (*cursor != '\0') {
        while (*cursor == ' ') {
            ++cursor;
        }
        if (*cursor == '\0') {
            break;
        }
        const char* end = cursor;
        while (*end != '\0' && *end != ' ') {
            ++end;
        }
        if (static_cast<size_t>(end - cursor) == targetLen &&
            std::strncmp(cursor, target, targetLen) == 0) {
            return true;
        }
        cursor = end;
    }
    return false;
}

bool isGles32OrNewer(const char* versionStr) {
    if (versionStr == nullptr) {
        return false;
    }
    const char* esPrefix = std::strstr(versionStr, "OpenGL ES ");
    if (esPrefix == nullptr) {
        return false;
    }
    int major = 0;
    int minor = 0;
    if (std::sscanf(esPrefix, "OpenGL ES %d.%d", &major, &minor) != 2) {
        return false;
    }
    return major > 3 || (major == 3 && minor >= 2);
}

void GL_APIENTRY glesDebugMessageCallback(
    GLenum source,
    GLenum type,
    GLuint id,
    GLenum severity,
    GLsizei length,
    const GLchar* message,
    const void* userParam
) {
    const char* safeMsg = (message != nullptr) ? message : "";
    const int msgLen = (length >= 0) ? length : static_cast<int>(std::strlen(safeMsg));
    if (type == LRD_GL_DEBUG_TYPE_ERROR) {
        LOGE(
            "GL CALLBACK: ** GL ERROR ** id=0x%x severity=0x%x message=%.*s",
            id,
            severity,
            msgLen,
            safeMsg
        );
    } else if (severity == LRD_GL_DEBUG_SEVERITY_HIGH || severity == LRD_GL_DEBUG_SEVERITY_MEDIUM) {
        LOGW(
            "GL CALLBACK: type=0x%x id=0x%x severity=0x%x message=%.*s",
            type,
            id,
            severity,
            msgLen,
            safeMsg
        );
    }
}

}

namespace NativeLog {

void configure(
    const std::string& logFilePath,
    bool debugEnabled,
    bool verboseEnabled,
    bool glesDebugEnabled
) {
    detail::debugEnabled.store(debugEnabled || verboseEnabled, std::memory_order_release);
    detail::verboseEnabled.store(verboseEnabled, std::memory_order_release);
    detail::glesDebugEnabled.store(glesDebugEnabled, std::memory_order_release);

    std::lock_guard<std::mutex> lock(gLogFileMutex);
    if (logFilePath.empty()) {
        closeLogFileLocked();
        gLogFilePath.clear();
        detail::fileLoggingEnabled.store(false, std::memory_order_release);
        return;
    }

    const bool unlinked = isCurrentLogFileUnlinkedLocked();
    const bool pathChanged = (logFilePath != gLogFilePath) || (gLogFile == nullptr) || unlinked;
    if (pathChanged) {
        closeLogFileLocked();
        gLogFilePath = logFilePath;
        if (!openLogFileLocked("open")) {
            return;
        }
    }

    char timestamp[32];
    formatTimestamp(timestamp, sizeof(timestamp));
    char prefix[192];
    const int pid = static_cast<int>(::getpid());
    const long tid = static_cast<long>(::syscall(SYS_gettid));
    const int prefixLenRaw = std::snprintf(
        prefix,
        sizeof(prefix),
        "%s %d-%ld I/%s: ",
        timestamp,
        pid,
        tid,
        MODULE_NAME
    );
    char banner[256];
    const int bannerLenRaw = std::snprintf(
        banner,
        sizeof(banner),
        "--- LibretroDroid native logger %s (pid=%d, debug=%d, verbose=%d, gles=%d) ---",
        pathChanged ? "attached" : "updated",
        pid,
        debugEnabled ? 1 : 0,
        verboseEnabled ? 1 : 0,
        glesDebugEnabled ? 1 : 0
    );
    if (prefixLenRaw > 0 && bannerLenRaw > 0) {
        const size_t prefixLen = std::min(static_cast<size_t>(prefixLenRaw), sizeof(prefix) - 1);
        const size_t bannerLen = std::min(static_cast<size_t>(bannerLenRaw), sizeof(banner) - 1);
        rotateLogFileIfNeededLocked(prefixLen + bannerLen + 1);
        if (writeSingleLineLocked(prefix, prefixLen, banner, bannerLen) && gLogFile != nullptr) {
            std::fflush(gLogFile);
        }
    }
}

void flush() {
    std::lock_guard<std::mutex> lock(gLogFileMutex);
    if (gLogFile != nullptr) {
        std::fflush(gLogFile);
    }
}

void logWrite(int priority, const char* tag, const char* message) {
    const char* safeTag = (tag != nullptr && tag[0] != '\0') ? tag : MODULE_NAME;
    const char* safeMsg = (message != nullptr) ? message : "";
    __android_log_write(priority, safeTag, safeMsg);
    writeMessageToFile(priority, safeTag, safeMsg);
}

void appendToFile(int priority, const char* tag, const char* message) {
    const char* safeTag = (tag != nullptr && tag[0] != '\0') ? tag : MODULE_NAME;
    const char* safeMsg = (message != nullptr) ? message : "";
    writeMessageToFile(priority, safeTag, safeMsg);
}

void logVPrint(int priority, const char* tag, const char* fmt, va_list args) {
    if (fmt == nullptr) {
        logWrite(priority, tag, "");
        return;
    }

    va_list argsCopy;
    va_copy(argsCopy, args);

    char stackBuf[2048];
    int needed = std::vsnprintf(stackBuf, sizeof(stackBuf), fmt, args);
    if (needed < 0) {
        va_end(argsCopy);
        logWrite(priority, tag, fmt);
        return;
    }

    if (static_cast<size_t>(needed) < sizeof(stackBuf)) {
        va_end(argsCopy);
        logWrite(priority, tag, stackBuf);
        return;
    }

    std::string heapBuf(static_cast<size_t>(needed) + 1, '\0');
    std::vsnprintf(heapBuf.data(), heapBuf.size(), fmt, argsCopy);
    va_end(argsCopy);
    logWrite(priority, tag, heapBuf.c_str());
}

void logPrint(int priority, const char* tag, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logVPrint(priority, tag, fmt, args);
    va_end(args);
}

}

bool initializeGLESLogCallbackIfNeeded() {
    if (!NativeLog::isGlesDebugEnabled()) {
        return false;
    }

    const char* versionStr = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    const char* extStr = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    const bool coreDebugSupported = isGles32OrNewer(versionStr);
    const bool extDebugSupported = hasGlExtension(extStr, "GL_KHR_debug");
    if (!coreDebugSupported && !extDebugSupported) {
        LOGW("GLES debug callback requested but neither OpenGL ES 3.2 nor GL_KHR_debug is supported");
        return false;
    }

    using DebugProc = void (GL_APIENTRY *)(
        GLenum,
        GLenum,
        GLuint,
        GLenum,
        GLsizei,
        const GLchar*,
        const void*
    );
    using DebugCallbackFn = void (GL_APIENTRY *)(DebugProc, const void*);

    DebugCallbackFn debugCallback = nullptr;
    if (coreDebugSupported) {
        debugCallback = reinterpret_cast<DebugCallbackFn>(eglGetProcAddress("glDebugMessageCallback"));
    }
    if (debugCallback == nullptr) {
        debugCallback = reinterpret_cast<DebugCallbackFn>(eglGetProcAddress("glDebugMessageCallbackKHR"));
    }
    if (debugCallback == nullptr) {
        debugCallback = reinterpret_cast<DebugCallbackFn>(eglGetProcAddress("glDebugMessageCallback"));
    }
    if (debugCallback == nullptr) {
        LOGW("GLES debug callback requested but glDebugMessageCallback is unavailable");
        return false;
    }

    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {
    }
    glEnable(LRD_GL_DEBUG_OUTPUT);
    debugCallback(glesDebugMessageCallback, nullptr);
    const GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        glDisable(LRD_GL_DEBUG_OUTPUT);
        for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {
        }
        LOGW("Failed to enable GLES debug message callback (glError=0x%x)", err);
        return false;
    }

    LOGI("Enabled GLES debug message callback");
    return true;
}

}
