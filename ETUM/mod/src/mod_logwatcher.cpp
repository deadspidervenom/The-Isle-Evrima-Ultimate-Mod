// ============================================================
// PURPOSE: Tails TheIsle.log for "Joined The Server" and "Left The Server"
//          lines — fast-path join advance-warning + fast-path disconnect.
//
// Notes:
//   Disconnect log format and dual-mechanism description.
//   Confirmed log line formats (from live server output):
//
//     DISCONNECT:
//       [date][frame]LogTheIsleJoinData: [HH:MM] Name(nick) [SteamID64]
//         Left The Server while [not ]being safelogged,
//         Was playing as: Tyrannosaurus, Gender: Male, Growth: 0.456612
//
//     JOIN:
//       [date][frame]LogTheIsleJoinData: [HH:MM] Name(nick) [SteamID64]
//         Joined The Server. Save file found Dino: BP_Tyrannosaurus_C,
//         Gender: Male, Growth: 0.250000
//
//   threadFunc phase model:
//     Phase 1 — wait-for-file: polls every 2 s until TheIsle.log appears.
//       ERROR_FILE_NOT_FOUND (2) and ERROR_PATH_NOT_FOUND (3) are normal
//       for 30–90 s after version.dll loads. stop() during Phase 1 exits cleanly.
//     Phase 2 — tail: seeks to EOF (skips historical lines), reads new bytes
//       every 200 ms until stop() is called.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdio>   // sscanf_s in parseKillLine
#include <string>
#include <cctype>
#include <cstdlib>
#include <thread>
#include <chrono>

#include "mod_logwatcher.h"
#include "mod_logger.h"
#include "mod_config.h"          // log patterns come from config.ini [log_patterns]

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM {

// ── Global instance ─────────────────────────────────────────────────────────────
LogWatcher g_logWatcher;

// ── Public API ──────────────────────────────────────────────────────────────────

void LogWatcher::setCallback(DisconnectCallback cb)
{
    std::lock_guard<std::mutex> lk(m_cbMtx);
    m_callback = std::move(cb);
}

void LogWatcher::setJoinCallback(JoinCallback cb)
{
    std::lock_guard<std::mutex> lk(m_cbMtx);
    m_joinCallback = std::move(cb);
}

void LogWatcher::setKillCallback(KillCallback cb)
{
    std::lock_guard<std::mutex> lk(m_cbMtx);
    m_killCallback = std::move(cb);
}

bool LogWatcher::start(const std::wstring& logPath)
{
    if (m_running.load(std::memory_order_relaxed)) return true;
    if (logPath.empty()) return false;

    m_running.store(true, std::memory_order_release);
    m_thread = std::thread(&LogWatcher::threadFunc, this, logPath);
    LOG_DIAG("LogWatcher: started — will tail: %ls", logPath.c_str());
    return true;
}

void LogWatcher::stop()
{
    m_running.store(false, std::memory_order_release);
    if (m_thread.joinable()) m_thread.join();
}

// ── Internal parsing helpers ─────────────────────────────────────────────────────

// Extract the text following `key` up to the next ',' or end-of-string.
// Returns empty string when `key` is not found.
static std::string extractField(const std::string& line, const char* key)
{
    auto pos = line.find(key);
    if (pos == std::string::npos) return {};
    pos += strlen(key);

    auto end = line.find(',', pos);
    std::string val = (end == std::string::npos)
                      ? line.substr(pos)
                      : line.substr(pos, end - pos);

    // Trim leading/trailing whitespace
    size_t first = val.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    size_t last  = val.find_last_not_of(" \t\r\n");
    return val.substr(first, last - first + 1);
}

// Trim surrounding whitespace. extractField already trims; these are for the
// substrings parseKillLine slices out by hand.
static std::string trimCopy(const std::string& v)
{
    size_t first = v.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    size_t last = v.find_last_not_of(" \t\r\n");
    return v.substr(first, last - first + 1);
}

// strtof that yields 0.0f rather than throwing on a malformed field — a
// mangled growth value should cost that one number, not the whole line.
static float strtofSafe(const std::string& v)
{
    try { return v.empty() ? 0.0f : std::strtof(v.c_str(), nullptr); }
    catch (...) { return 0.0f; }
}

// Extract a 17-digit SteamID64 from the pattern "[76561198XXXXXXXXX]".
// Returns empty wstring when not found.
static std::wstring extractSteamId(const std::string& line)
{
    // Scan for '[' followed by exactly 17 decimal digits starting with "7656",
    // then ']'.
    for (size_t i = 0; i + 18 < line.size(); ++i)
    {
        if (line[i] != '[') continue;
        if (line[i + 1] != '7' || line[i + 2] != '6' ||
            line[i + 3] != '5' || line[i + 4] != '6') continue;

        bool allDigits = true;
        for (int d = 1; d <= 17 && allDigits; ++d)
            if (!std::isdigit(static_cast<unsigned char>(line[i + d])))
                allDigits = false;

        if (!allDigits)            continue;
        if (line[i + 18] != ']')   continue;

        // Found — convert the 17 ASCII digits to a wide string.
        std::wstring id;
        id.reserve(17);
        for (int d = 1; d <= 17; ++d)
            id.push_back(static_cast<wchar_t>(line[i + d]));
        return id;
    }
    return {};
}

// ── parseKillLine ─────────────────────────────────────────────────────────────
// See KillInfo in the header for the format and for why the log is the
// source of truth here rather than any UFunction hook.
//
// The line splits cleanly on " - Killed the following player: " into a
// killer half and a victim half, which matters because both halves contain
// a "Dino: " and a "Gender: ". Splitting first means each half can then be
// scanned with the existing extractField/extractSteamId helpers without
// either one picking up the other's values.
bool LogWatcher::parseKillLine(const std::string& line, KillInfo& out)
{
    if (line.find(ETUM::g_cfg.killLogMarker) == std::string::npos) return false;

    const std::string& kSep = ETUM::g_cfg.killSeparator;   // values are trimmed, so spaces are handled below
    auto sep = line.find(kSep);
    if (sep == std::string::npos) return false;

    std::string killerPart = line.substr(0, sep);
    while (!killerPart.empty() && killerPart.back() == ' ') killerPart.pop_back();
    size_t victimStart = sep + kSep.size();
    while (victimStart < line.size() && line[victimStart] == ' ') ++victimStart;
    const std::string victimPart = line.substr(victimStart);

    out = KillInfo{};

    // ── Killer ────────────────────────────────────────────────────────────
    // "…Dino: Omniraptor, Female, 1.000000"  (empty brackets => AI)
    // "…[76561198…] Dino: Rex, Male, 0.900000"  (populated => player)
    out.killerSteamId = extractSteamId(killerPart);
    {
        auto dpos = killerPart.rfind("Dino: ");
        if (dpos != std::string::npos) {
            // Three comma-separated values follow: species, gender, growth.
            const std::string tail = killerPart.substr(dpos + 6);
            size_t c1 = tail.find(',');
            if (c1 != std::string::npos) {
                out.killerSpecies = trimCopy(tail.substr(0, c1));
                size_t c2 = tail.find(',', c1 + 1);
                if (c2 != std::string::npos) {
                    out.killerGender = trimCopy(tail.substr(c1 + 1, c2 - c1 - 1));
                    out.killerGrowth = strtofSafe(tail.substr(c2 + 1));
                }
            }
        }
    }

    // ── Victim ────────────────────────────────────────────────────────────
    // "Name(nick), [76561198…], Dino: Tyrannosaurus, Gender: Male,
    //  Growth: 0.250000, at: X=… Y=… Z=…"
    out.victimSteamId = extractSteamId(victimPart);
    if (out.victimSteamId.empty()) return false;   // no victim id => unusable

    {
        auto b = victimPart.find(", [");
        if (b != std::string::npos) out.victimName = trimCopy(victimPart.substr(0, b));
    }
    out.victimSpecies = extractField(victimPart, "Dino: ");
    out.victimGender  = extractField(victimPart, "Gender: ");
    out.victimGrowth  = strtofSafe(extractField(victimPart, "Growth: "));

    // Location is space-separated rather than comma-separated, so
    // extractField (which stops at a comma) would swallow all three.
    auto atPos = victimPart.find("at: ");
    if (atPos != std::string::npos) {
        const std::string loc = victimPart.substr(atPos + 4);
        // sscanf_s, not sscanf: this project builds with MSVC's
        // deprecation warnings as errors. No size arguments are needed
        // because every conversion here is numeric.
        sscanf_s(loc.c_str(), "X=%lf Y=%lf Z=%lf", &out.x, &out.y, &out.z);
    }

    return true;
}

// ── parseJoinLine ─────────────────────────────────────────────────────────────
// Returns true and populates 'out' when 'line' is a "Joined The Server" entry.
// Only ONE definition — the duplicate that caused the compile error is gone.

// static
bool LogWatcher::parseJoinLine(const std::string& line, JoinInfo& out)
{
    // Both sentinel strings must be present.
    if (line.find(ETUM::g_cfg.joinLogMarker) == std::string::npos) return false;
    if (line.find(ETUM::g_cfg.joinText)      == std::string::npos) return false;

    out = {};

    out.steamId = extractSteamId(line);
    if (out.steamId.empty()) return false;

    // "Save file found Dino: BP_Tyrannosaurus_C, ..."
    out.dinoClass = extractField(line, "Save file found Dino: ");

    // "Gender: Male, ..."
    out.gender = extractField(line, "Gender: ");

    // "Growth: 0.250000"
    std::string growthStr = extractField(line, "Growth: ");
    if (!growthStr.empty())
    {
        try   { out.growth = std::stof(growthStr); }
        catch (...) { out.growth = 0.0f; }
    }

    return true;
}

// ── parseDisconnectLine ───────────────────────────────────────────────────────
// Returns true and populates 'out' when 'line' is a "Left The Server" entry.

// static
bool LogWatcher::parseDisconnectLine(const std::string& line, DisconnectInfo& out)
{
    // Both sentinel strings must be present.
    if (line.find(ETUM::g_cfg.joinLogMarker) == std::string::npos) return false;
    if (line.find(ETUM::g_cfg.leaveText)     == std::string::npos) return false;

    out = {};

    // SteamID64 appears in brackets before "Left The Server".
    out.steamId = extractSteamId(line);
    if (out.steamId.empty()) return false;

    // "while not being safelogged" → safeLogged = false
    // "while being safelogged"     → safeLogged = true
    out.safeLogged = (line.find(ETUM::g_cfg.notSafeloggedText) == std::string::npos);

    // "Was playing as: Tyrannosaurus, ..."
    out.species = extractField(line, "Was playing as: ");

    // "Gender: Male, ..."
    out.gender = extractField(line, "Gender: ");

    // "Growth: 0.456612"
    std::string growthStr = extractField(line, "Growth: ");
    if (!growthStr.empty())
    {
        try   { out.growth = std::stof(growthStr); }
        catch (...) { out.growth = 0.0f; }
    }

    return true;
}

// ── Background thread ────────────────────────────────────────────────────────────

void LogWatcher::threadFunc(std::wstring logPath)
{
    // ── Phase 1: wait for the log file to appear ──────────────────────────────
    // The dedicated server creates TheIsle.log during engine startup, which can
    // take 30–90 s after version.dll loads. We poll every 2 s. ERROR_FILE_NOT_FOUND
    // and ERROR_PATH_NOT_FOUND are expected and not fatal — we keep retrying.
    HANDLE hFile     = INVALID_HANDLE_VALUE;
    int    waitedSec = 0;

    while (m_running.load(std::memory_order_relaxed))
    {
        hFile = CreateFileW(
            logPath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );

        if (hFile != INVALID_HANDLE_VALUE)
            break; // File exists — proceed to tail phase.

        DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
        {
            // Unexpected error (e.g. access denied) — log and keep retrying.
            LOG_WARN("LogWatcher: Unexpected open error %lu for %ls — retrying",
                     err, logPath.c_str());
        }
        else if (waitedSec == 0)
        {
            // Log once on the first miss so we know we're waiting.
            LOG_DIAG("LogWatcher: Log not yet present — waiting: %ls", logPath.c_str());
        }

        std::this_thread::sleep_for(std::chrono::seconds(2));
        waitedSec += 2;
    }

    if (hFile == INVALID_HANDLE_VALUE)
    {
        // stop() was called before the file appeared — exit cleanly.
        LOG_DIAG("LogWatcher: Thread exited (stop called before log appeared)");
        return;
    }

    LOG_DIAG("LogWatcher: Log file found after ~%ds — tailing from EOF: %ls",
              waitedSec, logPath.c_str());

    // ── Phase 2: seek to EOF, then tail for new lines ─────────────────────────
    // Seek to the end so we only process lines written from this moment forward.
    // Historical lines (previous server run or startup noise) are irrelevant.
    SetFilePointer(hFile, 0, nullptr, FILE_END);

    std::string lineBuf;
    lineBuf.reserve(512);

    constexpr DWORD kReadBufSize = 4096;
    char readBuf[kReadBufSize];

    LOG_DIAG("LogWatcher: Tailing from EOF — watching for join/disconnect events");

    while (m_running.load(std::memory_order_relaxed))
    {
        DWORD bytesRead = 0;
        BOOL  ok        = ReadFile(hFile, readBuf, kReadBufSize, &bytesRead, nullptr);

        if (!ok || bytesRead == 0)
        {
            // No new data available — sleep 200 ms and try again.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }

        // Process each byte, assembling complete lines.
        for (DWORD i = 0; i < bytesRead; ++i)
        {
            char c = readBuf[i];

            if (c == '\n')
            {
                // Complete line — strip trailing CR if present.
                if (!lineBuf.empty() && lineBuf.back() == '\r')
                    lineBuf.pop_back();

                if (!lineBuf.empty())
                {
                    // ── Kill detection ────────────────────────────────────
                    // Checked first and independently: kill lines carry
                    // "LogTheIsleKillData", not "LogTheIsleJoinData", so
                    // they can never collide with the join/disconnect pair
                    // below. Ordered first purely so the cheap tag check
                    // short-circuits before the join parse runs.
                    KillInfo killInfo;
                    const bool wasKill = parseKillLine(lineBuf, killInfo);
                    if (wasKill)
                    {
                        LOG_DIAG("LogWatcher: KILL detected — victim=%ls (%s, %s, %.4f) "
                                  "killer=%ls (%s, %s, %.4f) at X=%.1f Y=%.1f Z=%.1f",
                                  killInfo.victimSteamId.c_str(),
                                  killInfo.victimSpecies.c_str(),
                                  killInfo.victimGender.c_str(),
                                  killInfo.victimGrowth,
                                  killInfo.killerSteamId.empty()
                                      ? L"(AI)" : killInfo.killerSteamId.c_str(),
                                  killInfo.killerSpecies.c_str(),
                                  killInfo.killerGender.c_str(),
                                  killInfo.killerGrowth,
                                  killInfo.x, killInfo.y, killInfo.z);

                        KillCallback kcb;
                        {
                            std::lock_guard<std::mutex> lk(m_cbMtx);
                            kcb = m_killCallback;
                        }
                        if (kcb) kcb(killInfo);
                    }

                    // ── Join detection ────────────────────────────────────
                    // Try join BEFORE disconnect — both carry
                    // "LogTheIsleJoinData", so ordering guards against a
                    // line that somehow contained both.
                    //
                    // Gated on !wasKill rather than an early `continue`:
                    // this is the middle of a byte loop, and lineBuf.clear()
                    // happens AFTER this block. Skipping out would leave the
                    // kill line in the buffer for the next line to append
                    // onto.
                    JoinInfo joinInfo;
                    if (!wasKill && parseJoinLine(lineBuf, joinInfo))
                    {
                        LOG_DIAG("LogWatcher: JOIN detected — steam=%ls dino=%s "
                                  "gender=%s growth=%.4f | "
                                  "SetAdminCred hook should fire within seconds",
                                  joinInfo.steamId.c_str(),
                                  joinInfo.dinoClass.c_str(),
                                  joinInfo.gender.c_str(),
                                  joinInfo.growth);

                        JoinCallback jcb;
                        {
                            std::lock_guard<std::mutex> lk(m_cbMtx);
                            jcb = m_joinCallback;
                        }
                        if (jcb) jcb(joinInfo);
                    }
                    else if (!wasKill)
                    {
                        // ── Disconnect detection ──────────────────────────────
                        // Only attempt disconnect parse if join parse did NOT
                        // match (avoids double-processing the same line).
                        DisconnectInfo info;
                        if (parseDisconnectLine(lineBuf, info))
                        {
                            LOG_DIAG("LogWatcher: DISCONNECT detected — "
                                      "steam=%ls species=%s gender=%s "
                                      "growth=%.4f safelogged=%d",
                                      info.steamId.c_str(),
                                      info.species.c_str(),
                                      info.gender.c_str(),
                                      info.growth,
                                      static_cast<int>(info.safeLogged));

                            DisconnectCallback cb;
                            {
                                std::lock_guard<std::mutex> lk(m_cbMtx);
                                cb = m_callback;
                            }
                            if (cb) cb(info);
                        }
                    }
                }

                lineBuf.clear();
            }
            else
            {
                lineBuf.push_back(c);

                // Guard against runaway lines — server log lines are never > 4 KB.
                if (lineBuf.size() > 4096)
                {
                    LOG_WARN("LogWatcher: Line exceeded 4 KB — discarding");
                    lineBuf.clear();
                }
            }
        }
        // No explicit sleep here when data IS flowing — the ReadFile loop above
        // provides natural pacing. The 200 ms sleep only fires when no new data
        // is available, keeping CPU usage negligible during idle periods.
    }

    CloseHandle(hFile);
    LOG_DIAG("LogWatcher: Thread exited");
}

} // namespace ETUM
