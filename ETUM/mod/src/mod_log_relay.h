#pragma once
// mod_log_relay.h — Server Log / Mod Log / Mixed Log
//
// PURPOSE: Tails a log file for new complete lines and relays each one to
// every currently-connected admin companion session as a LOG_LINE push.
// Deliberately separate from LogWatcher (mod_logwatcher.h), which is
// specialized to parse ONLY "Joined"/"Left" lines for connect/disconnect
// detection — other features (playtime accrual, presence) depend on that
// class's specific behavior, so extending it for unrelated generic
// raw-line relay risked destabilizing it. This is a new, independent,
// narrowly-scoped class instead, used twice (once per file) rather than
// LogWatcher being asked to do two unrelated jobs.
//
// Byte-position tailing (not line-based), same reasoning as the companion
// APP's own client-side tail (IsleCompanion.App's PluginLogStreamViewModel):
// tracks exactly how many bytes have been consumed, handles rotation
// (file size shrinks = start over from 0) rather than seeking past EOF or
// missing post-rotation content.

#include <Windows.h>
#include <string>
#include <thread>
#include <atomic>
#include <cstdint>

namespace ETUM::companion {

class LogRelayTailer {
public:
    // source is included in every pushed line's JSON ("server" or "mod"),
    // letting the client (and the Mixed Log panel specifically) tell them
    // apart without needing separate push command names for each file.
    void start(const std::wstring& filePath, std::string source, int pollIntervalMs = 1000);
    void stop();

private:
    void threadFunc();

    std::wstring m_filePath;
    std::string  m_source;
    int          m_pollIntervalMs = 1000;
    int64_t      m_lastReadPosition = 0;

    std::atomic<bool> m_running{ false };
    std::thread       m_thread;
};

} // namespace ETUM::companion
