/* =============================================================================
 * File: sys_log.h
 * Component: Asynchronous logging (public API)
 *
 * Overview
 * --------
 * Public interface of the shared sys_log library: a small, thread-safe,
 * non-blocking logger. Messages are formatted on the calling thread and written
 * to a file (and optionally mirrored to the console) by one background thread.
 *
 * Key Types & Macros
 * ------------------
 *   enum class Log::Level { Debug, Info, Warn, Error, Off };
 *     Minimum severity filter. Off suppresses everything.
 *
 *   bool Log::open(const std::string& filename);
 *     Opens (truncates) the log file, UTF-8 path, and starts the writer thread.
 *     Reopening a running logger drains the old file first.
 *
 *   void Log::close();
 *     Drains the queue, flushes and closes the file. Idempotent. Also runs
 *     automatically at normal process exit once open() has succeeded.
 *
 *   void Log::flush();
 *     Blocks until every message accepted before the call is on disk. Call it
 *     before a deliberate abort/_exit/crash handler: the writer flushes once
 *     per batch, so a hard process death can lose the newest messages.
 *
 *   void Log::write(Level, const char* file, const char* function, int line,
 *                   const char* format, ...);
 *     Low-level entry point; prefer the macros so file/function/line are tagged.
 *
 *   Log::setLevel / getLevel, setConsoleOutputEnabled, setTimestampsEnabled,
 *   setMaxQueuedMessages: runtime configuration (see below).
 *
 *   // Convenience macros (source-tagged)
 *   LogOpen(f)   -> Log::open(f)
 *   LogClose()   -> Log::close()
 *   LOG_DEBUG(), LOG_INFO(), LOG_WARN(), LOG_ERROR()
 *
 * Timestamps
 * ----------
 *   Off by default; switch them at run time with Log::setTimestampsEnabled().
 *   A build that compiles sys_log.cpp with the macro LOG_WITH_TIMESTAMP defined
 *   (a compiler option such as /DLOG_WITH_TIMESTAMP) starts with them on.
 *   Older copies of this library told callers to define LOG_WITH_TIMESTAMP
 *   before including this header. That never worked: the macro is only read
 *   while compiling sys_log.cpp, so defining it in a caller's translation unit
 *   had no effect.
 *
 * Unit tests
 * ----------
 *   Tests that do not link sys_log.cpp can supply a stub with exactly this
 *   signature (this header has no inline code that calls other Log functions):
 *       void Log::write(Level, const char*, const char*, int, const char*, ...) {}
 *
 * Usage (minimal)
 * ---------------
 *   #include "sys_log.h"
 *   LogOpen("app.log");
 *   LOG_INFO("Build %s ready", GIT_SHA1);
 *   LogClose();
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

#pragma once
#ifndef SYS_LOG_H
#define SYS_LOG_H

#include <cstddef>
#include <string>

// MSVC cannot check printf-style arguments the way GCC/Clang do, but its SAL
// annotation lets /analyze (and the IDE) check the format string.
#if defined(_MSC_VER)
#include <sal.h>
#define SYS_LOG_FORMAT_STRING _Printf_format_string_
#else
#define SYS_LOG_FORMAT_STRING
#endif

namespace Log {

    enum class Level {
        Debug = 0,
        Info = 1,
        Warn = 2,
        Error = 3,
        Off = 4
    };

    // Opens (truncates) the log file and starts the writer thread. The path is
    // UTF-8; on Windows a path that is not well-formed UTF-8 is read as an
    // ANSI-code-page string. Returns false if the file could not be opened;
    // the logger is then closed and later messages wait in the pre-open queue.
    bool open(const std::string& filename);

    // Drains everything queued, flushes and closes the file. Idempotent.
    void close();

    // Blocks until every message accepted before this call has been written and
    // flushed to the file. Returns at once if no writer is running.
    void flush();

    // Formats on the calling thread and queues one line. Never blocks on I/O,
    // never throws, and preserves the caller's errno (and GetLastError on
    // Windows).
    //
    // The format attribute makes GCC and Clang type-check every LOG_* call the
    // way they check printf, so a format/argument mismatch is a build warning
    // instead of garbage in the log. format is parameter 5, the varargs start
    // at 6.
#if defined(__GNUC__) || defined(__clang__)
    void write(Level level, const char* file, const char* function, int line,
               SYS_LOG_FORMAT_STRING const char* format, ...)
        __attribute__((format(printf, 5, 6)));
#else
    void write(Level level, const char* file, const char* function, int line,
               SYS_LOG_FORMAT_STRING const char* format, ...);
#endif

    // Minimum level to log (default Debug).
    void setLevel(Level level);
    Level getLevel();

    // Mirror every line to stdout (default on, plain text). Enabling it also
    // turns on per-level colors if stdout is a terminal; on Windows the first
    // enable allocates a console when the process has none.
    void setConsoleOutputEnabled(bool enabled);

    // Prefix each line with "[YYYY-MM-DD HH:MM:SS.mmm] " in local time, taken
    // on the calling thread (default off, see "Timestamps" above).
    void setTimestampsEnabled(bool enabled);

    // Backlog cap while a writer is running (default 65536, 0 is treated as 1).
    // Further messages are dropped and counted, never blocking the caller.
    void setMaxQueuedMessages(std::size_t count);
}

// Logging macros - safe, fast, and non-blocking.
#define LogOpen(f) Log::open(f)
#define LogClose() Log::close()
#define LOG_DEBUG(fmt, ...) Log::write(Log::Level::Debug, __FILE__, __func__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_INFO(fmt, ...)  Log::write(Log::Level::Info,  __FILE__, __func__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) Log::write(Log::Level::Error, __FILE__, __func__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)  Log::write(Log::Level::Warn,  __FILE__, __func__, __LINE__, fmt, ##__VA_ARGS__)

#endif // SYS_LOG_H
