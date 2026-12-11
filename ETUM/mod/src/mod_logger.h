#pragma once
// mod_logger.h — IsleETUM mod logging system
//
// LEVELS
//   0  OFF      — no log file created at all
//   1  BASIC    — human-readable ops events (connect, link, disconnect)
//   2  DIAG     — per-event technical data (SteamIDs, addresses, results)
//   3  VERBOSE  — per-poll data (positions, TCP transactions, heartbeats)
//   4  TRACE    — every pointer read, every branch, raw values
//   5  EXCESSIVE — absolute maximum; produces enormous files
//
// LOG_WARN and LOG_ERR always emit regardless of level.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdio>
#include <cstdarg>
#include <ctime>
#include <mutex>
#include <string>

#include "mod_build_id.h"

namespace ETUM::log {

    // ── State ─────────────────────────────────────────────────────────────────
    extern int         g_debugLevel;   // set from config; 0 = no file, no writes
    extern HANDLE      g_logFile;      // INVALID_HANDLE_VALUE until first write
    extern std::mutex  g_logMtx;
    extern wchar_t     g_logPath[MAX_PATH]; // absolute path, set during init

    // ── Initialise ───────────────────────────────────────────────────────────
    // Called from mod_main.cpp after config is loaded.
    // level > 0 creates the directory and sets g_logPath; the file itself is
    // created on the first actual write (avoids empty files when level = 0).
    void init(int level, const wchar_t* logPath);

    // ── Shutdown ─────────────────────────────────────────────────────────────
    void shutdown();

    // ── Core write functions ─────────────────────────────────────────────────
    // write() is filtered by level; warn/error always emit.
    void write(int level, const char* func, const char* fmt, ...);
    void warn (const char* func, const char* fmt, ...);
    void error(const char* func, const char* fmt, ...);

    // ── Internal helpers ─────────────────────────────────────────────────────
    namespace detail {
        // Formats a UTC ISO-8601 timestamp into buf (at least 24 chars).
        inline void utcTimestamp(char* buf, size_t bufLen)
        {
            SYSTEMTIME st;
            GetSystemTime(&st);
            _snprintf_s(buf, bufLen, _TRUNCATE,
                "%04d-%02d-%02dT%02d:%02d:%02dZ",
                st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond);
        }

        const char* levelStr(int level);

        // Open the log file on first write.
        // g_logMtx must be held by the caller.
        void ensureFileOpen();

        // Write a pre-formatted line to the file (and optionally OutputDebugStringA).
        // g_logMtx must be held by the caller.
        void writeLine(const char* line, DWORD len);
    }

} // namespace ETUM::log


// ── Convenience macros ────────────────────────────────────────────────────────
// Usage: LOG_BASIC("Player %ls connected", wideStr);
//        LOG_ERR("safeRead failed at 0x%llX", addr);

#define LOG_BASIC(fmt, ...)     ::ETUM::log::write(1, __func__, fmt, ##__VA_ARGS__)
#define LOG_DIAG(fmt, ...)      ::ETUM::log::write(2, __func__, fmt, ##__VA_ARGS__)
#define LOG_VERBOSE(fmt, ...)   ::ETUM::log::write(3, __func__, fmt, ##__VA_ARGS__)
#define LOG_TRACE(fmt, ...)     ::ETUM::log::write(4, __func__, fmt, ##__VA_ARGS__)
#define LOG_EXCESSIVE(fmt, ...) ::ETUM::log::write(5, __func__, fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)      ::ETUM::log::warn (__func__, fmt, ##__VA_ARGS__)
#define LOG_ERR(fmt, ...)       ::ETUM::log::error(__func__, fmt, ##__VA_ARGS__)


// ── Implementation (header-only for single compilation unit) ──────────────────
#ifdef ISLE_LOGGER_IMPL

namespace ETUM::log {

    int        g_debugLevel = 0;
    HANDLE     g_logFile    = INVALID_HANDLE_VALUE;
    std::mutex g_logMtx;
    wchar_t    g_logPath[MAX_PATH] = {};

    void init(int level, const wchar_t* logPath)
    {
        std::lock_guard<std::mutex> lk(g_logMtx);
        g_debugLevel = level;
        if (level > 0 && logPath && logPath[0])
            wcscpy_s(g_logPath, logPath);
    }

    void shutdown()
    {
        std::lock_guard<std::mutex> lk(g_logMtx);
        if (g_logFile != INVALID_HANDLE_VALUE) {
            CloseHandle(g_logFile);
            g_logFile = INVALID_HANDLE_VALUE;
        }
    }

    namespace detail {

        const char* levelStr(int level)
        {
            switch (level) {
            case 1:  return "BASIC  ";
            case 2:  return "DIAG   ";
            case 3:  return "VERBOSE";
            case 4:  return "TRACE  ";
            case 5:  return "EXCESS ";
            default: return "?      ";
            }
        }

        void ensureFileOpen()
        {
            // Caller holds g_logMtx.
            if (g_logFile != INVALID_HANDLE_VALUE) return;
            if (!g_logPath[0]) return;

            g_logFile = CreateFileW(
                g_logPath,
                GENERIC_WRITE,
                FILE_SHARE_READ,
                nullptr,
                OPEN_ALWAYS,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                nullptr
            );
            if (g_logFile != INVALID_HANDLE_VALUE) {
                // Seek to end so we append to existing log across restarts.
                SetFilePointer(g_logFile, 0, nullptr, FILE_END);
            }
        }

        void writeLine(const char* line, DWORD len)
        {
            // Caller holds g_logMtx.
            ensureFileOpen();
            if (g_logFile != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                WriteFile(g_logFile, line, len, &written, nullptr);
            }
#ifdef _DEBUG
            OutputDebugStringA(line);
#endif
        }

    } // namespace detail

    static void formatAndWrite(int level, const char* tag,
                               const char* func, const char* fmt, va_list ap)
    {
        // Guard: level 0 means no writes at all.
        if (g_debugLevel == 0) return;
        // Filtered levels must be within the active range (errors/warns bypass).
        if (level > 0 && level > g_debugLevel) return;

        char ts[32];
        detail::utcTimestamp(ts, sizeof(ts));

        char msg[4096];
        _vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, ap);

        char line[4352];
        int len = _snprintf_s(line, sizeof(line), _TRUNCATE,
            "[%s] [%s] [%s] %s\n", ts, tag, func, msg);

        if (len < 0) len = static_cast<int>(sizeof(line) - 1);
        std::lock_guard<std::mutex> lk(g_logMtx);
        detail::writeLine(line, static_cast<DWORD>(len));
    }

    void write(int level, const char* func, const char* fmt, ...)
    {
        if (g_debugLevel == 0 || level > g_debugLevel) return;
        va_list ap; va_start(ap, fmt);
        formatAndWrite(level, detail::levelStr(level), func, fmt, ap);
        va_end(ap);
    }

    void warn(const char* func, const char* fmt, ...)
    {
        va_list ap; va_start(ap, fmt);
        formatAndWrite(-1, "WARN   ", func, fmt, ap);
        va_end(ap);
    }

    void error(const char* func, const char* fmt, ...)
    {
        va_list ap; va_start(ap, fmt);
        formatAndWrite(-1, "ERROR  ", func, fmt, ap);
        va_end(ap);
    }

} // namespace ETUM::log

#endif // ISLE_LOGGER_IMPL
