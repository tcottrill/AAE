/* =============================================================================
 * File: sys_log.cpp
 * Component: Asynchronous logging (threaded, non-blocking)
 *
 * Overview
 * --------
 * Messages are formatted on the calling thread into one finished line and
 * pushed on a queue; one writer thread owns all file and console I/O.
 *
 * Threading Model
 * ---------------
 * - lifecycle mutex: serializes open(), close() and flush(). It is held through
 *   the writer's join, so those three can never interleave.
 * - queue mutex: protects the queue, the counters and the 'running' flag. It is
 *   held only for queue operations, never during I/O.
 * - The writer waits on a condition variable, swaps the whole queue out under
 *   the lock, writes the batch with the lock released, and fflush()es once per
 *   batch. flush() waits on a second condition variable that the writer
 *   notifies after each batch.
 * - write() takes the queue mutex briefly to push; level filtering is one
 *   atomic load with no lock.
 *
 * See README.md for the behavior contract and sys_log.h for the API.
 *
 * ---------------------------------------------------------------------------
 * License (GPLv3):
 *   This file is part of the shared sys_log library.
 *
 *   sys_log is free software: you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation, either version 3 of the License, or
 *   (at your option) any later version.
 *
 *   sys_log is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with sys_log.  If not, see <https://www.gnu.org/licenses/>.
 *
 *   Copyright (C) 2012-2026  Tim Cottrill
 *   SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The master copy lives in C:\Source2026\shared\sys_log. Programs vendor a copy
 * of sys_log.h and sys_log.cpp and keep it in sync with that master.
 * ============================================================================= */

#include "sys_log.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <share.h>
#else
#include <unistd.h>
#endif

namespace {

// Messages logged before open() (or after close() or a failed open) wait in the
// queue for a writer. Cap them so a log that never opens - a read-only data
// folder, say - cannot grow memory without limit.
constexpr std::size_t kMaxQueuedWithoutWriter = 4096;
constexpr std::size_t kDefaultMaxQueuedWithWriter = 65536;

constexpr std::size_t kStackBufferSize = 1024;
// A message longer than this is cut. Large enough for a dumped structure or a
// long path list, small enough that one bad call cannot allocate without bound.
constexpr std::size_t kMaxMessageSize = 64 * 1024;
constexpr char kTruncatedSuffix[] = " ...[truncated]";

#ifdef LOG_WITH_TIMESTAMP
constexpr bool kTimestampsDefault = true;
#else
constexpr bool kTimestampsDefault = false;
#endif

struct QueuedMessage {
    Log::Level level;
    std::string text;   // the finished line, including the trailing newline
};

// All logger state. It is allocated once by state() and never freed: a
// function-local static object would be destroyed at exit in an unspecified
// order relative to other statics (a late LOG_* call from another static's
// destructor would touch a dead mutex), and destroying a joinable std::thread
// calls std::terminate.
struct State {
    // Serializes open(), close() and flush(); held through the writer's join.
    // Also guards 'writer' and 'file'.
    std::mutex lifecycle;

    // Guards everything in this block.
    std::mutex queueMutex;
    std::condition_variable queueCv;   // wakes the writer
    std::condition_variable flushCv;   // wakes flush() callers after a batch
    std::deque<QueuedMessage> queue;
    // 'running' is true from open() until stopWriter(). It is only ever changed
    // with queueMutex held. If it were set outside the lock, the writer could
    // check its wait predicate, then miss both the flag change and the
    // notification that follows it, and sleep forever while join() waits.
    bool running = false;
    std::size_t maxQueued = kDefaultMaxQueuedWithWriter;
    std::size_t droppedWithoutWriter = 0;   // dropped at the pre-open cap
    std::size_t droppedQueueFull = 0;       // dropped at the backlog cap
    std::uint64_t accepted = 0;   // messages ever pushed on the queue
    std::uint64_t written = 0;    // messages ever written and flushed

    std::thread writer;
    // Opened by open(), read by the writer thread, closed after the join. Never
    // touched concurrently, so it needs no lock of its own.
    std::FILE* file = nullptr;

    // Read on hot or cross-thread paths without a lock; relaxed ordering is
    // enough because they are independent settings and publish no other data.
    std::atomic<Log::Level> level{ Log::Level::Debug };
    std::atomic<bool> timestamps{ kTimestampsDefault };
    // Console mirroring is done only by the writer thread, so lines are never
    // duplicated or interleaved between threads.
    std::atomic<bool> consoleOutput{ true };
    std::atomic<bool> consoleColor{ false };

#ifdef _WIN32
    std::once_flag consoleInit;     // Windows console setup runs once
    bool consoleVtEnabled = false;  // written inside consoleInit, read after it
#endif
};

State& state() {
    static State* instance = new State;
    return *instance;
}

// ANSI SGR color codes, understood by Linux terminals and by Windows 10+
// consoles once ENABLE_VIRTUAL_TERMINAL_PROCESSING is enabled.
const char* levelToAnsi(Log::Level level) {
    switch (level) {
    case Log::Level::Debug: return "\x1b[90m";  // bright black (grey)
    case Log::Level::Info:  return "\x1b[97m";  // bright white
    case Log::Level::Warn:  return "\x1b[93m";  // bright yellow
    case Log::Level::Error: return "\x1b[91m";  // bright red
    default:                return "\x1b[37m";  // white
    }
}

constexpr char kAnsiReset[] = "\x1b[0m";

bool stdoutIsUsable();   // defined with the other console helpers below

const char* levelToString(Log::Level level) {
    switch (level) {
    case Log::Level::Debug: return "DEBUG";
    case Log::Level::Info:  return "INFO ";
    case Log::Level::Warn:  return "WARN ";
    case Log::Level::Error: return "ERROR";
    default:                return "UNKNOWN";
    }
}

const char* baseName(const char* path) {
    // __FILE__ uses '\' under MSVC and '/' under GCC/Clang; take whichever
    // separator comes last so Linux logs show the file name, not the full path.
    const char* back = std::strrchr(path, '\\');
    const char* forward = std::strrchr(path, '/');
    const char* slash = !back ? forward : (!forward ? back : (forward > back ? forward : back));
    return slash ? slash + 1 : path;
}

// Saves errno (and GetLastError on Windows) on entry and restores them on every
// exit path. Callers log right after a failing API and read the error code
// afterwards; the logger's own CRT and Win32 calls must not change it.
class ErrorStateGuard {
public:
    ErrorStateGuard()
        : savedErrno_(errno)
#ifdef _WIN32
        , savedLastError_(GetLastError())
#endif
    {}
    ~ErrorStateGuard() {
        errno = savedErrno_;
#ifdef _WIN32
        SetLastError(savedLastError_);
#endif
    }
    ErrorStateGuard(const ErrorStateGuard&) = delete;
    ErrorStateGuard& operator=(const ErrorStateGuard&) = delete;

private:
    int savedErrno_;
#ifdef _WIN32
    DWORD savedLastError_;
#endif
};

// Appends "[YYYY-MM-DD HH:MM:SS.mmm] " in local time.
void appendTimestamp(std::string& out) {
    using namespace std::chrono;
    const std::int64_t totalMs =
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    const std::time_t seconds = static_cast<std::time_t>(totalMs / 1000);
    const int millis = static_cast<int>(totalMs % 1000);

    std::tm local = {};
    // Both are the thread-safe variant, but the argument order is
    // REVERSED between them: MSVC's localtime_s(tm*, time_t*) vs POSIX's
    // localtime_r(time_t*, tm*). Swapping them compiles cleanly and
    // produces garbage, so this is worth spelling out.
#ifdef _WIN32
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    // Formatted by hand: MSVC's strftime aborts (invalid parameter handler) on
    // a tm it considers out of range, and a logger must not.
    char buffer[64];
    const int length = std::snprintf(buffer, sizeof buffer, "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
        local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
        local.tm_hour, local.tm_min, local.tm_sec, millis);
    if (length > 0)
        out.append(buffer, static_cast<std::size_t>(length));
}

// Formats into a 1 KB stack buffer; a longer result is re-formatted into a heap
// buffer of the exact size, up to kMaxMessageSize, and cut with a visible
// marker beyond that. A message is never silently truncated.
std::string formatMessage(const char* format, va_list args) {
    // args is consumed by the first vsnprintf; the retry needs its own copy.
    va_list retry;
    va_copy(retry, args);

    char stackBuffer[kStackBufferSize];
    const int needed = std::vsnprintf(stackBuffer, sizeof stackBuffer, format, args);
    if (needed < 0) {
        va_end(retry);
        return "(sys_log: format error)";
    }
    const std::size_t length = static_cast<std::size_t>(needed);
    if (length < sizeof stackBuffer) {
        va_end(retry);
        return std::string(stackBuffer, length);
    }

    const bool truncated = length > kMaxMessageSize;
    const std::size_t keep = truncated ? kMaxMessageSize : length;
    std::string text;
    try {
        text.resize(keep + 1);   // vsnprintf writes a terminating NUL
    } catch (...) {
        va_end(retry);
        throw;
    }
    const int written = std::vsnprintf(&text[0], text.size(), format, retry);
    va_end(retry);
    if (written < 0)
        return "(sys_log: format error)";
    text.resize(keep);
    if (truncated) {
        // Do not leave half of a multi-byte UTF-8 character at the cut: drop
        // trailing continuation bytes (10xxxxxx) and the lead byte they follow.
        std::size_t end = text.size();
        while (end > 0 && (static_cast<unsigned char>(text[end - 1]) & 0xC0) == 0x80)
            --end;
        if (end > 0 && static_cast<unsigned char>(text[end - 1]) >= 0xC0)
            --end;
        if (end < text.size() && text.size() - end <= 4)
            text.resize(end);
        text += kTruncatedSuffix;
    }
    return text;
}

// Appends one finished line to the queue. Never blocks on I/O.
void enqueue(State& s, Log::Level level, std::string&& line) {
    {
        std::lock_guard<std::mutex> lock(s.queueMutex);
        if (s.running) {
            if (s.queue.size() >= s.maxQueued) {
                ++s.droppedQueueFull;
                return;
            }
        } else if (s.queue.size() >= kMaxQueuedWithoutWriter) {
            ++s.droppedWithoutWriter;
            return;
        }
        s.queue.push_back({ level, std::move(line) });
        ++s.accepted;
    }
    s.queueCv.notify_one();
}

// Writes one line to the file and, if enabled, to the console.
void emit(std::FILE* file, bool console, bool color,
          Log::Level level, const char* data, std::size_t size) {
    std::fwrite(data, 1, size, file);
    if (!console)
        return;
    if (color)
        std::fputs(levelToAnsi(level), stdout);
    std::fwrite(data, 1, size, stdout);
    if (color)
        std::fputs(kAnsiReset, stdout);
}

void writerMain(State& s) {
    std::deque<QueuedMessage> batch;
    std::unique_lock<std::mutex> lock(s.queueMutex);
    for (;;) {
        s.queueCv.wait(lock, [&s] { return !s.queue.empty() || !s.running; });
        // Only reachable with an empty queue once stop was requested: everything
        // queued before close() is drained first.
        if (s.queue.empty())
            return;

        batch.swap(s.queue);
        const std::size_t droppedQueueFull = s.droppedQueueFull;
        s.droppedQueueFull = 0;
        lock.unlock();

        const bool console = s.consoleOutput.load(std::memory_order_relaxed) && stdoutIsUsable();
        const bool color = s.consoleColor.load(std::memory_order_relaxed);

        if (droppedQueueFull) {
            char notice[96];
            const int length = std::snprintf(notice, sizeof notice,
                "WARN  (sys_log) - %zu message(s) dropped: log queue full\n", droppedQueueFull);
            if (length > 0)
                emit(s.file, console, color, Log::Level::Warn, notice, static_cast<std::size_t>(length));
        }
        for (const QueuedMessage& message : batch)
            emit(s.file, console, color, message.level, message.text.data(), message.text.size());

        // One flush per batch, not per message.
        std::fflush(s.file);
        if (console)
            std::fflush(stdout);

        const std::uint64_t count = batch.size();
        batch.clear();
        lock.lock();
        s.written += count;
        s.flushCv.notify_all();
    }
}

// Stops the writer after it has drained the queue, then closes the file. The
// caller holds the lifecycle mutex.
void stopWriter(State& s) {
    {
        std::lock_guard<std::mutex> lock(s.queueMutex);
        s.running = false;
    }
    s.queueCv.notify_all();
    if (s.writer.joinable())
        s.writer.join();
    if (s.file) {
        std::fclose(s.file);
        s.file = nullptr;
    }
}

#ifdef _WIN32
bool isValidUtf8(const std::string& s) {
    const std::size_t n = s.size();
    for (std::size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t extra;
        if (c < 0x80) extra = 0;
        else if (c >= 0xC2 && c <= 0xDF) extra = 1;
        else if (c >= 0xE0 && c <= 0xEF) extra = 2;
        else if (c >= 0xF0 && c <= 0xF4) extra = 3;
        else return false;
        if (extra && i + extra >= n) return false;   // truncated sequence
        for (std::size_t k = 1; k <= extra; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += extra + 1;
    }
    return true;
}
#endif

// UTF-8 std::string -> std::filesystem::path without std::filesystem::u8path,
// which is deprecated in C++20.
//
// On Windows, a path that is NOT well-formed UTF-8 is taken as an ANSI-code-page
// string instead. Older callers build their paths with
// std::filesystem::path::string() (ANSI); with a non-ASCII folder those bytes
// are not valid UTF-8, and converting them as UTF-8 would throw. A conversion
// that fails either way gives an empty path, so open() reports failure rather
// than the program terminating.
std::filesystem::path makePath(const std::string& utf8) {
    try {
#ifdef _WIN32
        if (!isValidUtf8(utf8)) return std::filesystem::path(utf8);   // ANSI code page
#endif
#if defined(__cpp_lib_char8_t)
        const std::u8string u(utf8.begin(), utf8.end());
        return std::filesystem::path(u);
#else
        return std::filesystem::u8path(utf8);
#endif
    } catch (...) {
        return std::filesystem::path();
    }
}

std::FILE* openLogFile(const std::string& filename) {
    const std::filesystem::path path = makePath(filename);
    if (path.empty())
        return nullptr;
#ifdef _WIN32
    // _SH_DENYWR: other programs can read the log while it is open.
    return _wfsopen(path.c_str(), L"w", _SH_DENYWR);
#else
    return std::fopen(path.c_str(), "w");
#endif
}

#ifdef _WIN32
// A GUI-subsystem process has no console until it allocates one. Returns true
// if the stdout console now interprets ANSI escape codes.
bool setUpWindowsConsole() {
    if (GetConsoleWindow() == nullptr) {
        AllocConsole();
        FILE* reopened = nullptr;
        freopen_s(&reopened, "CONOUT$", "w", stdout);
        freopen_s(&reopened, "CONOUT$", "w", stderr);
    }
    // Supported since Windows 10 build 1511. If it fails, colors stay off:
    // raw escape sequences must never reach the screen.
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    return out != INVALID_HANDLE_VALUE && GetConsoleMode(out, &mode) &&
           SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
}

// A GUI-subsystem process with no console has no usable stdout (its file number
// is negative); writing to it only fails, once per line.
bool stdoutIsUsable() { return _fileno(stdout) >= 0; }
bool stdoutIsTerminal() { return stdoutIsUsable() && _isatty(_fileno(stdout)) != 0; }
#else
bool stdoutIsUsable() { return true; }
bool stdoutIsTerminal() { return isatty(fileno(stdout)) != 0; }
#endif

} // namespace

namespace Log {

bool open(const std::string& filename) {
    State& s = state();
    std::lock_guard<std::mutex> lifecycle(s.lifecycle);

    // A running writer drains its queue to the old file before the new one opens.
    stopWriter(s);

    std::FILE* file = openLogFile(filename);
    if (!file)
        return false;

    static std::once_flag exitHandler;
    std::call_once(exitHandler, [] { std::atexit(Log::close); });

    try {
        s.file = file;
        {
            std::lock_guard<std::mutex> lock(s.queueMutex);
            if (s.droppedWithoutWriter) {
                s.queue.push_back({ Level::Warn, "WARN  (sys_log) - " + std::to_string(s.droppedWithoutWriter) +
                    " earlier message(s) dropped while no log file was open\n" });
                ++s.accepted;
                s.droppedWithoutWriter = 0;
            }
            s.running = true;
        }
        s.writer = std::thread(writerMain, std::ref(s));
        return true;
    } catch (...) {
        // Out of memory or no thread available: leave the logger closed.
        {
            std::lock_guard<std::mutex> lock(s.queueMutex);
            s.running = false;
        }
        std::fclose(file);
        s.file = nullptr;
        return false;
    }
}

void close() {
    State& s = state();
    std::lock_guard<std::mutex> lifecycle(s.lifecycle);
    stopWriter(s);
}

void flush() {
    State& s = state();
    // Holding the lifecycle mutex keeps open()/close() from starting or
    // stopping the writer while we wait, so 'running' cannot change under us
    // and a running writer is guaranteed to reach 'target'.
    std::lock_guard<std::mutex> lifecycle(s.lifecycle);
    std::unique_lock<std::mutex> lock(s.queueMutex);
    if (!s.running)
        return;
    const std::uint64_t target = s.accepted;
    s.flushCv.wait(lock, [&s, target] { return s.written >= target; });
}

void write(Level level, const char* file, const char* function, int line, const char* format, ...) {
    // The filtered-out path is one atomic load: it touches no lock, no heap and
    // no error state, so a disabled LOG_DEBUG costs next to nothing.
    State& s = state();
    if (level < s.level.load(std::memory_order_relaxed) || level >= Level::Off)
        return;
    if (!format)
        return;

    ErrorStateGuard errorGuard;
    try {
        if (!file) file = "";
        if (!function) function = "";

        va_list args;
        va_start(args, format);
        std::string message;
        try {
            message = formatMessage(format, args);
        } catch (...) {
            va_end(args);
            throw;
        }
        va_end(args);

        const char* name = baseName(file);
        std::string text;
        text.reserve(message.size() + std::strlen(name) + std::strlen(function) + 64);
        if (s.timestamps.load(std::memory_order_relaxed))
            appendTimestamp(text);
        text += levelToString(level);
        text += " (";
        text += name;
        text += ':';
        text += std::to_string(line);
        text += ' ';
        text += function;
        text += ") - ";
        text += message;
        text += '\n';

        enqueue(s, level, std::move(text));
    } catch (...) {
        // A logger must never take the program down; the message is dropped.
    }
}

void setLevel(Level level) {
    state().level.store(level, std::memory_order_relaxed);
}

Level getLevel() {
    return state().level.load(std::memory_order_relaxed);
}

void setConsoleOutputEnabled(bool enabled) {
    State& s = state();
    if (!enabled) {
        s.consoleOutput = false;
        s.consoleColor = false;
        return;
    }
#ifdef _WIN32
    std::call_once(s.consoleInit, [&s] { s.consoleVtEnabled = setUpWindowsConsole(); });
    const bool colorCapable = s.consoleVtEnabled;
#else
    const bool colorCapable = true;
#endif
    // Checked after the Windows setup, which may have just attached a console.
    s.consoleColor = colorCapable && stdoutIsTerminal();
    s.consoleOutput = true;
}

void setTimestampsEnabled(bool enabled) {
    state().timestamps.store(enabled, std::memory_order_relaxed);
}

void setMaxQueuedMessages(std::size_t count) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.queueMutex);
    s.maxQueued = count ? count : 1;
}

} // namespace Log
