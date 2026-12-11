#pragma once
// ============================================================
// PURPOSE: HeartbeatThread — 15s presence validation + 50ms position snapshot poll.
//
// Notes:
//   Design (heartbeat) and (position poll).
//   Two intervals in one thread:
//   - 50ms: snapshot positions for all linked players (high frequency)
//   - 15s:  queue GetControllerBySteamId via g_callQueue for eviction check
//   Position reads are in-process memory; safe from this thread.
//   UFunction calls (GetControllerBySteamId) must run on game thread
//   — queued via g_callQueue (see mod_hooks.h), drained by HookedProcessEvent.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <thread>
#include <atomic>
#include <chrono>
#include <functional>

namespace ETUM {

class HeartbeatThread {
public:
    HeartbeatThread()  = default;
    ~HeartbeatThread() { stop(); }

    HeartbeatThread(const HeartbeatThread&)            = delete;
    HeartbeatThread& operator=(const HeartbeatThread&) = delete;

    // Start the heartbeat thread. positionPollMs = position snapshot interval.
    // presenceRefreshSec = how often to queue presence-check UFunction calls.
    void start(int positionPollMs = 50, int presenceRefreshSec = 15);

    // Signal shutdown and block until thread exits.
    void stop();

    bool isRunning() const { return m_running.load(std::memory_order_relaxed); }

private:
    void threadFunc(int positionPollMs, int presenceRefreshSec);

    // Poll one player's position into g_snapshots.
    // Called from heartbeat thread. Returns false if controller/pawn is invalid.
    void pollSinglePlayer(const std::wstring& steamId, uintptr_t controllerAddr, int configuredPollMs);

    std::thread       m_thread;
    std::atomic<bool> m_running{false};
};

// Single global instance.
extern HeartbeatThread g_heartbeat;

} // namespace ETUM
