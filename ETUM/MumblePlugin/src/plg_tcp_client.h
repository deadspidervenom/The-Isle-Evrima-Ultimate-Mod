#pragma once
// ============================================================
// [ETUMMOD] FILE: plg_tcp_client.h
// BINARY: plugin_isle_positional.dll
// PURPOSE: TCP client — connects to version.dll's TCP server, handles the
//          USERPRESENT/GETCONFIG/GETPOS polling loop in a background thread.
//
// Notes:
//   Protocol flow:
//   1. Connect to serverHost:tcpPort
//   2. On mumble_onServerSynchronized: USERPRESENT <certHash>
//              → LINKED <steamId64> (link complete, start GETPOS polling)
//              → WAIT  (retry GETCONFIG every 2 s until LINKED)
//   3. Background thread: GETPOS <certHash> every getposPollMs
//              → parse APOS/CPOS/DIR/UP/STATE into PositionalSystem
//              → OFFLINE → invalidate cache, stay connected
//   4. HEARTBEAT every 10 s to keep connection alive
//   5. On Mumble server disconnect: USERLEFT <certHash>
//
//   All sends/receives are on the background thread.
//   mumble callbacks only set atomic flags / write to m_certHash.
//   NEVER call Winsock from the Mumble audio thread.
//
//   On TCP disconnect: wait 5 s, reconnect, re-send USERPRESENT.
//   The server state is preserved (PlayerRecord stays in presence
//   registry for up to 180 s), so linking re-establishes quickly.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <WinSock2.h>
#include <Windows.h>
#include <cstdint>
#include <string>
#include <atomic>
#include <thread>
#include <mutex>

namespace plg {

// ── TcpClient ─────────────────────────────────────────────────────────────────
class TcpClient {
public:
    TcpClient()  = default;
    ~TcpClient() { stop(); }

    TcpClient(const TcpClient&)            = delete;
    TcpClient& operator=(const TcpClient&) = delete;

    // Start background poll thread. host/port come from g_plgConfig.
    void start();

    // Signal shutdown and join.
    void stop();

    // Called from mumble_onServerSynchronized — sets the cert hash + current
        // Mumble display name and signals the background thread to send
        // USERPRESENT. username may be empty (older Mumble API failure) — the
        // no-IP fallback link simply won't be available for that session.
    void onMumbleSynced(const std::string& certHash, const std::string& username);

    // Called from mumble_onServerDisconnected — sends USERLEFT and clears link.
    void onMumbleDisconnected();

    // True once LINKED response has been received from the server.
    bool isLinked() const { return m_isLinked.load(std::memory_order_relaxed); }

    bool isRunning() const { return m_running.load(std::memory_order_relaxed); }

private:
    // Background thread main function.
    void threadFunc();

    // Low-level helpers.
    bool connectToServer();
    void disconnectFromServer();
    bool sendLine(const char* line);
    bool recvUntil(const char* terminator, char* outBuf, size_t outBufSize, int timeoutMs = 5000);
    bool recvMultiLine(char* outBuf, size_t outBufSize, int timeoutMs = 5000);
    void handleSocketError(const char* reason);

    // Protocol message handlers.
    bool doUserPresent();       // send USERPRESENT, handle LINKED/WAIT
    bool doGetConfig();         // send GETCONFIG, parse JSON blob
    void doGetPos();            // send GETPOS, update positional cache
    void doHeartbeat();         // send HEARTBEAT, receive PONG

    SOCKET      m_sock      = INVALID_SOCKET;
    std::string m_certHash;         // set from mumble_onServerSynchronized
    std::string m_mumbleUsername;   // guarded by m_certMtx alongside m_certHash
    std::string m_recvBuf;          // partial-line accumulator

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_isLinked{false};
    std::atomic<bool> m_synced{false};       // set when cert hash is ready
    std::atomic<bool> m_disconnected{false}; // mumble server disconnected
    std::mutex        m_certMtx;

    std::thread m_thread;

    // Reconnect state
    uint64_t m_lastConnectAttemptMs = 0;
    int      m_retryIntervalMs      = 5000;
};

// ── Global client instance ────────────────────────────────────────────────────
extern TcpClient g_tcpClient;

} // namespace plg
