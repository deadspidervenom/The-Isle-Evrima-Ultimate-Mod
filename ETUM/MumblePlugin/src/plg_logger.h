#pragma once
// ============================================================
// [ETUMMOD] FILE: plg_logger.h
// BINARY: plugin_isle_positional.dll
// PURPOSE: Lightweight logging for the Mumble client plugin.
//
// Notes:
//   Mirror of mod_logger.h in spirit, but independent — no shared code.
//   Level 0 means NO log file is created. File is opened on first write.
//   Delivered debug_level comes from GETCONFIG response; until then, uses
//   PLG_DEFAULT_LOG_LEVEL (1) if a file path is known.
//   Plugin log file: %APPDATA%\Mumble\Plugins\plg_ETUM.log
//   Rotate at 10 MB.
//   Thread-safe: single mutex around all writes.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <mutex>
#include <string>

namespace plg::log {

    // ── State ─────────────────────────────────────────────────────────────────
    extern int         g_level;      // 0 = OFF, 1..5 = BASIC..EXCESSIVE
    extern HANDLE      g_file;       // INVALID_HANDLE_VALUE until first write
    extern std::mutex  g_mtx;
    extern wchar_t     g_path[MAX_PATH];

    // ── Init / shutdown ───────────────────────────────────────────────────────
    void init(int level, const wchar_t* path = nullptr);
    void setLevel(int level);
    void shutdown();

    // ── Runtime toggle (companion app admin control) ────────────────────────────
    // Lets the desktop Companion App's Plugin Log Stream panel
    // enable/disable this plugin's logging at runtime, no Mumble restart
    // required. Polls a small flag file the companion app writes
    // (PluginLogControlService.cs) at %APPDATA%\Mumble\Mumble\Plugins\
    // plugin_log_enabled.flag — the same folder this plugin already writes
    // plg_ETUM.log to. Self-rate-limited internally (checks the file at
    // most once per ~1s of wall-clock time via GetTickCount64), so it's
    // safe to call this every iteration of TcpClient::threadFunc's loop
    // even though that loop can spin as fast as ~20ms during active GETPOS
    // polling.
    //
    // This is admin DYNAMIC logging only — a way to turn
    // diagnostics on for one player without a rebuild. It must never be
    // able to turn logging OFF for a build where a developer hardcoded a
    // non-zero PLG_HARDCODED_LOG_LEVEL: init() latches g_hardcodedLoggingActive
    // when that's the case, and this function is a no-op for the rest of
    // the plugin's life whenever that latch is set — the flag file is
    // never even read. Previously the very first poll (g_flagStateKnown
    // still false) always ran and forced level 0 the instant no flag file
    // existed on that machine, silently clobbering any hardcoded level —
    // that was the actual reason logs worked on one machine and not
    // others with the same hardcoded define.
    void PollLogFlagFileIfDue();

    // ── Core ──────────────────────────────────────────────────────────────────
    void write(int level, const char* func, const char* fmt, ...);
    void warn (const char* func, const char* fmt, ...);
    void error(const char* func, const char* fmt, ...);

    namespace detail {
        void utcTimestamp(char* buf, size_t len);
        void ensureOpen();
        void writeLine(const char* line, DWORD len);
    }

} // namespace plg::log

// ── Macros ────────────────────────────────────────────────────────────────────
#define PLG_LOG_BASIC(fmt, ...)     ::plg::log::write(1, __func__, fmt, ##__VA_ARGS__)
#define PLG_LOG_DIAG(fmt, ...)      ::plg::log::write(2, __func__, fmt, ##__VA_ARGS__)
#define PLG_LOG_VERBOSE(fmt, ...)   ::plg::log::write(3, __func__, fmt, ##__VA_ARGS__)
#define PLG_LOG_TRACE(fmt, ...)     ::plg::log::write(4, __func__, fmt, ##__VA_ARGS__)
#define PLG_LOG_EXCESSIVE(fmt, ...) ::plg::log::write(5, __func__, fmt, ##__VA_ARGS__)
#define PLG_LOG_WARN(fmt, ...)      ::plg::log::warn(__func__, fmt, ##__VA_ARGS__)
#define PLG_LOG_ERR(fmt, ...)       ::plg::log::error(__func__, fmt, ##__VA_ARGS__)

// ── Implementation (define PLG_LOGGER_IMPL in exactly one .cpp) ──────────────
#ifdef PLG_LOGGER_IMPL

namespace plg::log {

int        g_level = 0;
HANDLE     g_file  = INVALID_HANDLE_VALUE;
std::mutex g_mtx;
wchar_t    g_path[MAX_PATH] = {};

// Set once, in init(), from whatever level this binary was
// actually built with (PLG_HARDCODED_LOG_LEVEL, passed in by plg_main.cpp's
// initLogger — never re-derived from g_level later, since setLevel() itself
// would otherwise make this latch meaningless the first time anything called
// it). See PollLogFlagFileIfDue's own comment for why this exists: a non-zero
// hardcoded level must survive for the plugin's entire life, never overwritten
// by the companion app's dynamic per-player flag file.
bool       g_hardcodedLoggingActive = false;

void init(int level, const wchar_t* path)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    g_level = level;
    g_hardcodedLoggingActive = (level > 0);
    if (path && path[0])
        wcscpy_s(g_path, path);
}

void setLevel(int level)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    g_level = level;
}

namespace {
    // Reasonable default level once toggled on — DIAG (2) matches this
    // plugin's own tag scheme (BASIC/DIAG/VERBOSE/TRACE/EXCESSIVE), giving
    // useful diagnostic detail without EXCESSIVE's volume.
    constexpr int kToggleOnLogLevel      = 2;
    constexpr int kFlagPollIntervalMs    = 1000;

    uint64_t g_lastFlagPollTick = 0;
    bool     g_lastFlagState    = false;
    bool     g_flagStateKnown   = false;

    bool buildFlagFilePath(wchar_t* out, size_t outLen)
    {
        wchar_t appData[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH) == 0) return false;
        // Same folder plg_ETUM.log itself lives in (see plg_main.cpp's
        // initLogger) — the companion app writes the flag file here
        // (PluginLogControlService.cs) since it's a location both
        // processes can independently resolve via %APPDATA%.
        _snwprintf_s(out, outLen, _TRUNCATE,
            L"%s\\Mumble\\Mumble\\Plugins\\plugin_log_enabled.flag", appData);
        return true;
    }
} // namespace

void PollLogFlagFileIfDue()
{
    // Hardcoded logging (a non-zero PLG_HARDCODED_LOG_LEVEL baked into this
    // build) always wins — the companion app's dynamic flag is for turning
    // diagnostics on when the build shipped with logging OFF, not for
    // overriding a level a developer deliberately set. Skip even the
    // rate-limit bookkeeping below; this check must stay cheap since it's
    // called every TcpClient::threadFunc loop iteration for the rest of
    // the plugin's life once latched.
    if (g_hardcodedLoggingActive) return;

    uint64_t now = GetTickCount64();
    if (g_flagStateKnown && (now - g_lastFlagPollTick) < (uint64_t)kFlagPollIntervalMs)
        return;
    g_lastFlagPollTick = now;

    wchar_t flagPath[MAX_PATH] = {};
    if (!buildFlagFilePath(flagPath, MAX_PATH)) return;

    // Same sharing-flag reasoning used throughout this codebase for
    // cross-process file reads (e.g. LogRelayTailer server-side): read
    // alongside whatever wrote this — a different process — without
    // blocking or being blocked by it.
    HANDLE h = CreateFileW(flagPath, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    // Missing file (toggle never touched yet) == disabled, same default
    // as PluginLogControlService.TryReadFlag's own "File.Exists false ->
    // false" behavior on the writing side.
    bool enabled = false;
    if (h != INVALID_HANDLE_VALUE)
    {
        char buf[8] = {};
        DWORD bytesRead = 0;
        ReadFile(h, buf, sizeof(buf) - 1, &bytesRead, nullptr);
        CloseHandle(h);
        enabled = (bytesRead > 0 && buf[0] == '1');
    }

    // Only touch g_level on an actual state change — avoids taking g_mtx
    // every single poll once steady-state, and avoids log noise from
    // setLevel calls that would be no-ops anyway.
    if (!g_flagStateKnown || enabled != g_lastFlagState)
    {
        setLevel(enabled ? kToggleOnLogLevel : 0);
        g_lastFlagState  = enabled;
        g_flagStateKnown = true;
    }
}

void shutdown()
{
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_file != INVALID_HANDLE_VALUE)
    {
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
    }
}

namespace detail {

void utcTimestamp(char* buf, size_t len)
{
    SYSTEMTIME st;
    GetSystemTime(&st);
    _snprintf_s(buf, len, _TRUNCATE,
        "%04d-%02d-%02dT%02d:%02d:%02dZ",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond);
}

void ensureOpen()
{
    if (g_file != INVALID_HANDLE_VALUE || !g_path[0]) return;

    g_file = CreateFileW(g_path, GENERIC_WRITE, FILE_SHARE_READ,
                         nullptr, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                         nullptr);
    if (g_file != INVALID_HANDLE_VALUE)
        SetFilePointer(g_file, 0, nullptr, FILE_END);

    // Rotate at 10 MB
    if (g_file != INVALID_HANDLE_VALUE)
    {
        LARGE_INTEGER sz{};
        if (GetFileSizeEx(g_file, &sz) && sz.QuadPart > 10LL * 1024 * 1024)
        {
            CloseHandle(g_file);
            // Simple truncate: close and reopen with TRUNCATE_EXISTING
            g_file = CreateFileW(g_path, GENERIC_WRITE, FILE_SHARE_READ,
                                 nullptr, TRUNCATE_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                                 nullptr);
        }
    }
}

void writeLine(const char* line, DWORD len)
{
    ensureOpen();
    if (g_file != INVALID_HANDLE_VALUE)
    {
        DWORD w = 0;
        WriteFile(g_file, line, len, &w, nullptr);
    }
#ifdef _DEBUG
    OutputDebugStringA(line);
#endif
}

} // namespace detail

static void doWrite(int level, const char* tag, const char* func,
                    const char* fmt, va_list ap)
{
    if (g_level == 0) return;
    if (level > 0 && level > g_level) return;

    char ts[32];
    detail::utcTimestamp(ts, sizeof(ts));

    char msg[2048];
    _vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, ap);

    char line[2176];
    int n = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "[%s] [%s] [%s] %s\n", ts, tag, func, msg);

    if (n < 0) n = (int)sizeof(line) - 1;
    std::lock_guard<std::mutex> lk(g_mtx);
    detail::writeLine(line, (DWORD)n);
}

void write(int level, const char* func, const char* fmt, ...)
{
    if (g_level == 0 || level > g_level) return;
    const char* tags[] = { "?      ","BASIC  ","DIAG   ","VERBOSE","TRACE  ","EXCESS " };
    int ti = (level >= 1 && level <= 5) ? level : 0;
    va_list ap; va_start(ap, fmt);
    doWrite(level, tags[ti], func, fmt, ap);
    va_end(ap);
}

void warn(const char* func, const char* fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    doWrite(-1, "WARN   ", func, fmt, ap);
    va_end(ap);
}

void error(const char* func, const char* fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    doWrite(-1, "ERROR  ", func, fmt, ap);
    va_end(ap);
}

} // namespace plg::log

#endif // PLG_LOGGER_IMPL
