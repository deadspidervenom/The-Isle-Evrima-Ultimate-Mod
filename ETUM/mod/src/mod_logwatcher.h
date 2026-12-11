#pragma once
// ============================================================
// PURPOSE: Tails TheIsle.log to detect player joins AND disconnects faster
//          than the 15-second heartbeat refresh.
//
// Notes:
//   Disconnect log line format:
//   [date][frame]LogTheIsleJoinData: [HH:MM] Name(nick) [SteamID64]
//             Left The Server while [not ]being safelogged,
//             Was playing as: Tyrannosaurus, Gender: Male, Growth: 0.456612
//
//   Join log line format (confirmed from live server output):
//   [date][frame]LogTheIsleJoinData: [HH:MM] Name(nick) [SteamID64]
//             Joined The Server. Save file found Dino: BP_Tyrannosaurus_C,
//             Gender: Male, Growth: 0.250000
//   This fires BEFORE SetAdminCred. Used as an advance-warning signal
//   and a cross-check to confirm our hook pipeline is alive.
//
//   "Disconnect Detection (Dual Mechanism)":
//   logwatcher is the secondary / fast-path eviction trigger.
//   Primary eviction path is GetControllerBySteamId (heartbeat thread).
//
//   threadFunc has two phases:
//   Phase 1 — wait-for-file: polls every 2 s. ERROR_FILE_NOT_FOUND /
//             ERROR_PATH_NOT_FOUND are expected during server startup (~30–90 s
//             after version.dll loads). stop() during Phase 1 exits cleanly.
//   Phase 2 — tail: seeks to EOF (skips historical lines), reads new
//             bytes every 200 ms until stop() is called.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <string>
#include <functional>
#include <thread>
#include <atomic>
#include <mutex>

namespace ETUM {

// ── DisconnectInfo ────────────────────────────────────────────────────────────
// Populated by parsing a "Left The Server" log line.
// String fields are empty when the corresponding section was absent from the line.
struct DisconnectInfo {
    std::wstring steamId;        // 17-digit SteamID64 wide string
    std::string  species;        // e.g. "Tyrannosaurus"
    std::string  gender;         // e.g. "Male"
    float        growth     = 0.0f;
    bool         safeLogged = false;
};

// Callback fired on the logwatcher thread. Must return quickly — no blocking I/O.
// Capture by value; do not hold references that could be evicted.
using DisconnectCallback = std::function<void(const DisconnectInfo&)>;

// ── JoinInfo ──────────────────────────────────────────────────────────────────
// Populated by parsing a "Joined The Server" log line.
// Fired before SetAdminCred — used as an advance-warning / pipeline cross-check.
//
// Confirmed log format:
//   [date][frame]LogTheIsleJoinData: [HH:MM] Name(nick) [SteamID64]
//     Joined The Server. Save file found Dino: BP_Tyrannosaurus_C,
//     Gender: Male, Growth: 0.250000
struct JoinInfo {
    std::wstring steamId;     // 17-digit SteamID64 wide string
    std::string  dinoClass;   // e.g. "BP_Tyrannosaurus_C" (from "Save file found Dino: ")
    std::string  gender;      // e.g. "Male"
    float        growth = 0.0f;
};

// ── KillInfo ──────────────────────────────────────────────────────────────────
// Populated by parsing a "LogTheIsleKillData" line — the game's OWN kill log.
//
// WHY THE LOG AND NOT A HOOK: every death-path UFunction tried has failed.
// PrintDeathLog, SpecialDeathFromServer, CallPrintDeathLog and OnPawnDeath
// resolve and install but are never invoked (they are called C++-to-C++,
// bypassing the script thunk these hooks sit on); OnDeath fires per tick and
// is not a death event; ApplyDamage fires only for some AI attack paths, so
// attribution built on it silently misses real AI kills. The log line, by
// contrast, is written unconditionally for every death and carries more
// than any of those hooks would have.
//
// Confirmed format:
//   [date][frame]LogTheIsleKillData: [timestamp]  Dino: Omniraptor, Female,
//     1.000000 - Killed the following player: Name(nick), [76561198XXXXXXXXX],
//     Dino: Tyrannosaurus, Gender: Male, Growth: 0.250000,
//     at: X=59441.589 Y=-39022.834 Z=38418.111
//
// The killer's bracket pair is EMPTY for an AI and holds a SteamID64 for a
// player — that one detail is the whole player-vs-AI distinction, and it
// comes free.
struct KillInfo {
    // Killer. killerSteamId is empty when the killer is an AI dinosaur.
    std::wstring killerSteamId;
    std::string  killerSpecies;
    std::string  killerGender;
    float        killerGrowth = 0.0f;

    // Victim. Always a player — the game only logs player deaths here.
    std::wstring victimSteamId;
    std::string  victimName;      // display name as the game wrote it, e.g. "Name(nick)"
    std::string  victimSpecies;
    std::string  victimGender;
    float        victimGrowth = 0.0f;

    double x = 0.0, y = 0.0, z = 0.0;
};

// Callback fired on the logwatcher thread. Must return quickly — no blocking I/O.
using KillCallback = std::function<void(const KillInfo&)>;

// Callback fired on the logwatcher thread. Must return quickly — no blocking I/O.
using JoinCallback = std::function<void(const JoinInfo&)>;

// ── LogWatcher ────────────────────────────────────────────────────────────────
// Tails a log file on a background thread. When a disconnect or join line is
// detected it fires the registered callback.
//
// Thread model: one background std::thread (m_thread).
// All public methods are safe to call from any thread.
class LogWatcher {
public:
    LogWatcher()  = default;
    ~LogWatcher() { stop(); }

    LogWatcher(const LogWatcher&)            = delete;
    LogWatcher& operator=(const LogWatcher&) = delete;

    // Register callbacks BEFORE calling start(). Thread-safe.
    void setCallback(DisconnectCallback cb);
    void setJoinCallback(JoinCallback cb);
    void setKillCallback(KillCallback cb);

    // Begin watching logPath. If already running returns immediately (no-op).
    // logPath may point to a file that does not yet exist — the background thread
    // waits up to the process lifetime for it to appear.
    // Returns false only when logPath is empty.
    bool start(const std::wstring& logPath);

    // Stop watching. Blocks until the background thread exits.
    // Safe to call multiple times or when never started.
    void stop();

    bool isRunning() const { return m_running.load(std::memory_order_relaxed); }

private:
    void threadFunc(std::wstring logPath);

    // Returns true and populates 'out' when 'line' contains a disconnect event.
    static bool parseDisconnectLine(const std::string& line, DisconnectInfo& out);

    // Returns true and populates 'out' when 'line' contains a join event.
    static bool parseJoinLine(const std::string& line, JoinInfo& out);

    // Returns true and populates 'out' when 'line' is a kill record.
    static bool parseKillLine(const std::string& line, KillInfo& out);

    std::thread          m_thread;
    std::atomic<bool>    m_running{ false };
    std::mutex           m_cbMtx;
    DisconnectCallback   m_callback;
    JoinCallback         m_joinCallback;
    KillCallback         m_killCallback;
};

// ── Global instance ───────────────────────────────────────────────────────────
// Defined in mod_logwatcher.cpp. Accessed by mod_main.cpp during startup/shutdown.
extern LogWatcher g_logWatcher;

} // namespace ETUM
