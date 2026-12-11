// ============================================================
// [ETUMMOD] FILE: plg_tcp_client.cpp
// BINARY: plugin_isle_positional.dll
// PURPOSE: TCP client implementation — connects to version.dll,
//          handles USERPRESENT → LINKED flow, background GETPOS polling.
//
// Notes:
//   Protocol:
//             USERPRESENT <hash>  →  LINKED <steam>\n  or  WAIT\n
//             GETCONFIG   <hash>  →  {json blob}\nEND\n
//             GETPOS      <hash>  →  APOS/CPOS/DIR/UP/STATE lines\nEND\n
//             HEARTBEAT           →  PONG\n
//             USERLEFT    <hash>  →  OK\n
//   Line protocol: \n-delimited, max 4096 bytes.
//   All calls from background thread — never from Mumble audio thread.
//   State machine:
//             STATE_DISCONNECTED → connect → STATE_CONNECTED
//             → send USERPRESENT → LINKED → STATE_POLLING
//             → poll GETPOS every getposPollMs
//             → on TCP error → STATE_DISCONNECTED → retry in 5 s
//   If WAIT: retry GETCONFIG every 2 s for up to ip_link_timeout_sec.
//   On Mumble server disconnect: send USERLEFT, set m_isLinked=false,
//   stay TCP-connected (game session may still be active).
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <thread>
#include <chrono>

#include "plg_tcp_client.h"
#include "plg_config.h"
#include "plg_positional.h"
#include "plg_channel.h"
#include "plg_logger.h"

#pragma comment(lib, "ws2_32.lib")

namespace plg {

TcpClient g_tcpClient;

// ── Construction / start / stop ───────────────────────────────────────────────

void TcpClient::start()
{
    if (m_running.exchange(true)) return;
    m_thread = std::thread(&TcpClient::threadFunc, this);
    PLG_LOG_BASIC("TcpClient background thread started");
}

void TcpClient::stop()
{
    m_running.store(false, std::memory_order_release);
    m_synced.store(true);  // wake any wait
    disconnectFromServer();
    if (m_thread.joinable()) m_thread.join();
    PLG_LOG_BASIC("TcpClient stopped");
}

void TcpClient::onMumbleSynced(const std::string& certHash, const std::string& username)
{
    auto sanitize = [](std::string s) {
        for (char& c : s) if (c == '\n' || c == '\r') c = ' ';
        return s;
        };
    {
        std::lock_guard<std::mutex> lk(m_certMtx);
        m_certHash = certHash;
        m_mumbleUsername = sanitize(username);
    }
    m_disconnected.store(false, std::memory_order_release);
    m_synced.store(true, std::memory_order_release);
    PLG_LOG_BASIC("Mumble synced — certHash=%s user='%s'",
        certHash.c_str(), username.c_str());
}

void TcpClient::onMumbleDisconnected()
{
    m_disconnected.store(true, std::memory_order_release);
    m_isLinked.store(false, std::memory_order_release);
    g_positional.invalidate();
    PLG_LOG_BASIC("Mumble disconnected — sent USERLEFT");
}

// ── Low-level helpers ─────────────────────────────────────────────────────────

bool TcpClient::connectToServer()
{
    disconnectFromServer();

    char host[256] = "127.0.0.1";
    uint16_t port  = 27020;
    {
        std::lock_guard<std::mutex> lk(g_configMtx);
        strncpy_s(host, g_plgConfig.serverHost, sizeof(host) - 1);
        port = g_plgConfig.tcpPort;
    }

    m_sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_sock == INVALID_SOCKET) {
        PLG_LOG_WARN("socket() failed: %d", WSAGetLastError());
        return false;
    }

    // 5-second connect timeout via non-blocking connect
    u_long mode = 1;
    ioctlsocket(m_sock, FIONBIO, &mode);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        // Try resolving as hostname
        struct addrinfo hints{}, *res = nullptr;
        hints.ai_family   = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        char portStr[8];
        _snprintf_s(portStr, sizeof(portStr), _TRUNCATE, "%u", (unsigned)port);
        if (getaddrinfo(host, portStr, &hints, &res) != 0) {
            PLG_LOG_WARN("Cannot resolve host '%s'", host);
            closesocket(m_sock);
            m_sock = INVALID_SOCKET;
            return false;
        }
        addr = *reinterpret_cast<const sockaddr_in*>(res->ai_addr);
        freeaddrinfo(res);
    }

    ::connect(m_sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));

    // Wait up to 5 s for connect
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(m_sock, &wfds);
    timeval tv{ 5, 0 };
    int rc = select(0, nullptr, &wfds, nullptr, &tv);

    // Restore blocking
    mode = 0;
    ioctlsocket(m_sock, FIONBIO, &mode);

    if (rc <= 0) {
        PLG_LOG_WARN("connect() to %s:%u timed out", host, (unsigned)port);
        closesocket(m_sock);
        m_sock = INVALID_SOCKET;
        return false;
    }

    // Check for error
    int err = 0;
    int errLen = sizeof(err);
    getsockopt(m_sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &errLen);
    if (err != 0) {
        PLG_LOG_WARN("connect() error %d to %s:%u", err, host, (unsigned)port);
        closesocket(m_sock);
        m_sock = INVALID_SOCKET;
        return false;
    }

    // Set receive timeout = 6 seconds (longer than heartbeat interval)
    int recvTimeout = 6000;
    setsockopt(m_sock, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&recvTimeout), sizeof(recvTimeout));

    m_recvBuf.clear();
    PLG_LOG_BASIC("TCP connected to %s:%u", host, (unsigned)port);
    return true;
}

void TcpClient::disconnectFromServer()
{
    if (m_sock != INVALID_SOCKET) {
        closesocket(m_sock);
        m_sock = INVALID_SOCKET;
    }
    m_recvBuf.clear();
}

void TcpClient::handleSocketError(const char* reason)
{
    PLG_LOG_WARN("TCP socket error (%s) — closing and forcing immediate reconnect", reason);
    disconnectFromServer();          // closes m_sock, sets it to INVALID_SOCKET
    m_isLinked.store(false, std::memory_order_release);
    g_positional.invalidate();
    // Zero this so the reconnect gate in threadFunc() doesn't wait out the
    // remainder of m_retryIntervalMs — we already know right now the
    // connection is dead, no reason to delay noticing that further.
    m_lastConnectAttemptMs = 0;
}

bool TcpClient::sendLine(const char* line)
{
    if (m_sock == INVALID_SOCKET || !line) return false;

    std::string msg = std::string(line) + "\n";
    int total = (int)msg.size();
    int sent = 0;
    while (sent < total) {
        int rc = ::send(m_sock, msg.c_str() + sent, total - sent, 0);
        if (rc <= 0) {
            int err = WSAGetLastError();
            PLG_LOG_DIAG("send('%s') error: %d", line, err);
            handleSocketError("send failure");
            return false;
        }
        sent += rc;
    }
    return true;
}

bool TcpClient::recvUntil(const char* terminator, char* outBuf, size_t outBufSize, int /*timeoutMs*/)
{
    if (m_sock == INVALID_SOCKET || !terminator || !outBuf) return false;

    size_t termLen = strlen(terminator);
    char rawBuf[4096];

    while (m_running.load(std::memory_order_relaxed))
    {
        size_t pos = m_recvBuf.find(terminator);
        if (pos != std::string::npos) {
            size_t copyLen = (pos < outBufSize - 1) ? pos : outBufSize - 1;
            memcpy(outBuf, m_recvBuf.c_str(), copyLen);
            outBuf[copyLen] = '\0';
            m_recvBuf.erase(0, pos + termLen);
            return true;
        }

        if (m_recvBuf.size() > 32768) {
            PLG_LOG_WARN("recvBuf overflow — discarding");
            m_recvBuf.clear();
            return false;
        }

        int rc = ::recv(m_sock, rawBuf, sizeof(rawBuf) - 1, 0);
        if (rc == 0) {
            // Peer closed the connection gracefully — this is the normal
            // shape of "the mod's TCP listener went away" (process
            // exit closes all its sockets, client sees a clean FIN).
            PLG_LOG_WARN("recvUntil: connection closed by peer while waiting for '%s'", terminator);
            handleSocketError("peer closed connection");
            return false;
        }
        if (rc < 0) {
            int err = WSAGetLastError();
            if (err == WSAETIMEDOUT) {
                // Not fatal — just means nothing arrived within SO_RCVTIMEO.
                // Socket stays open; caller decides whether to retry.
                PLG_LOG_DIAG("recvUntil: timeout waiting for '%s'", terminator);
                return false;
            }
            // WSAECONNRESET, WSAECONNABORTED, WSAENOTCONN, etc. — fatal.
            PLG_LOG_WARN("recvUntil: fatal recv error %d waiting for '%s'", err, terminator);
            handleSocketError("recv fatal error");
            return false;
        }
        m_recvBuf.append(rawBuf, (size_t)rc);
    }
    return false;
}

bool TcpClient::recvMultiLine(char* outBuf, size_t outBufSize, int timeoutMs)
{
    // Read until "END\n"
    return recvUntil("END\n", outBuf, outBufSize, timeoutMs);
}

// ── Protocol handlers ─────────────────────────────────────────────────────────

bool TcpClient::doUserPresent()
{
    std::string hash, user;
    {
        std::lock_guard<std::mutex> lk(m_certMtx);
        hash = m_certHash;
        user = m_mumbleUsername;
    }
    if (hash.empty()) return false;

    char cmd[768];
    if (!user.empty())
        _snprintf_s(cmd, sizeof(cmd), _TRUNCATE, "USERPRESENT %s %s", hash.c_str(), user.c_str());
    else
        _snprintf_s(cmd, sizeof(cmd), _TRUNCATE, "USERPRESENT %s", hash.c_str());

    if (!sendLine(cmd)) return false;

    char resp[256] = {};
    if (!recvUntil("\n", resp, sizeof(resp), 5000)) return false;

    size_t rLen = strlen(resp);
    if (rLen > 0 && resp[rLen - 1] == '\r') resp[--rLen] = '\0';

    PLG_LOG_DIAG("USERPRESENT response: '%s'", resp);

    if (strncmp(resp, "LINKED ", 7) == 0) {
        const char* steam = resp + 7;
        SetContextFromConfig(nullptr, steam);
        m_isLinked.store(true, std::memory_order_release);
        PLG_LOG_BASIC("TCP link established — steamId=%s", steam);
        return true;
    }
    else if (strcmp(resp, "WAIT") == 0) {
        PLG_LOG_DIAG("USERPRESENT -> WAIT (player not yet linkable)");
        return false;
    }
    else {
        PLG_LOG_WARN("Unexpected USERPRESENT response: '%s'", resp);
        return false;
    }
}

bool TcpClient::doGetConfig()
{
    std::string hash;
    {
        std::lock_guard<std::mutex> lk(m_certMtx);
        hash = m_certHash;
    }
    if (hash.empty()) return false;

    char cmd[512];
    _snprintf_s(cmd, sizeof(cmd), _TRUNCATE, "GETCONFIG %s", hash.c_str());
    if (!sendLine(cmd)) return false;

    char jsonBuf[4096] = {};
    if (!recvMultiLine(jsonBuf, sizeof(jsonBuf), 8000)) return false;

    bool linked = ParseGetConfigJson(jsonBuf, strlen(jsonBuf));
    if (linked) {
        // Update context/identity from parsed config
        std::lock_guard<std::mutex> lk(g_configMtx);
        SetContextFromConfig(g_plgConfig.contextStr, g_plgConfig.steamId64);
        m_isLinked.store(true, std::memory_order_release);
        PLG_LOG_BASIC("GETCONFIG received — linked=true steam=%s", g_plgConfig.steamId64);
    }
    else {
        PLG_LOG_DIAG("GETCONFIG received — not yet linked");
    }
    return linked;
}

void TcpClient::doGetPos()
{
    std::string hash;
    {
        std::lock_guard<std::mutex> lk(m_certMtx);
        hash = m_certHash;
    }
    if (hash.empty()) return;

    char cmd[512];
    _snprintf_s(cmd, sizeof(cmd), _TRUNCATE, "GETPOS %s", hash.c_str());
    if (!sendLine(cmd)) return;

    char posBuf[2048] = {};
    if (!recvMultiLine(posBuf, sizeof(posBuf), 3000)) return;

    // OFFLINE means the server no longer resolves our cert hash to a
    // connected player (evictNow() erases that mapping the moment the game
    // session ends — see mod_presence.cpp). Beyond the existing
    // updateFromGetPosResponse() handling (which already invalidates the
    // positional cache and stops channel routing on OFFLINE), also drop
    // m_isLinked here so threadFunc()'s main loop falls back to the
    // USERPRESENT/GETCONFIG relink phase instead of polling GETPOS forever
    // against a hash the server has already forgotten. If the same player
    // reconnects to the game later, this lets the existing relink flow pick
    // it back up normally instead of requiring a Mumble-side reconnect.
    if (strncmp(posBuf, "OFFLINE", 7) == 0) {
        if (m_isLinked.exchange(false, std::memory_order_acq_rel)) {
            PLG_LOG_BASIC("Server reports OFFLINE — game session ended; "
                          "returning to relink loop");
        }
    }

    g_positional.updateFromGetPosResponse(posBuf, strlen(posBuf));
}

void TcpClient::doHeartbeat()
{
    if (!sendLine("HEARTBEAT")) return;

    char resp[64] = {};
    recvUntil("\n", resp, sizeof(resp), 3000);
    // We don't need to validate PONG — the recv success is the keepalive proof
    PLG_LOG_EXCESSIVE("HEARTBEAT → '%s'", resp);
}

// ── Main thread loop ──────────────────────────────────────────────────────────

void TcpClient::threadFunc()
{
    using Clock = std::chrono::steady_clock;
    using Ms    = std::chrono::milliseconds;

    // Initialise Winsock for this thread's socket operations
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    PLG_LOG_BASIC("TcpClient thread running");

    while (m_running.load(std::memory_order_relaxed))
    {
        // Self-rate-limited internally (~1s) — safe to call every
        // iteration regardless of connection/sync state below, so the
        // admin's toggle takes effect even before this client has synced
        // with a Mumble server.
        plg::log::PollLogFlagFileIfDue();

        // ── Wait for Mumble to synchronise ───────────────────────────────────
        if (!m_synced.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(Ms(500));
            continue;
        }

        // If Mumble disconnected, handle and reset
        if (m_disconnected.exchange(false, std::memory_order_acq_rel)) {
            std::string hash;
            {
                std::lock_guard<std::mutex> lk(m_certMtx);
                hash = m_certHash;
            }
            if (!hash.empty() && m_sock != INVALID_SOCKET) {
                char cmd[512];
                _snprintf_s(cmd, sizeof(cmd), _TRUNCATE, "USERLEFT %s", hash.c_str());
                sendLine(cmd);
                char resp[64] = {};
                recvUntil("\n", resp, sizeof(resp), 2000);
            }
            m_isLinked.store(false, std::memory_order_release);
            m_synced.store(false, std::memory_order_release);
            g_positional.invalidate();
            PLG_LOG_BASIC("Mumble disconnect handled; awaiting re-sync");
            continue;
        }

        // ── Connect / reconnect ──────────────────────────────────────────────
        if (m_sock == INVALID_SOCKET) {
            uint64_t now = GetTickCount64();
            if (now - m_lastConnectAttemptMs < (uint64_t)m_retryIntervalMs) {
                std::this_thread::sleep_for(Ms(200));
                continue;
            }
            m_lastConnectAttemptMs = now;

            if (!connectToServer()) {
                std::this_thread::sleep_for(Ms(1000));
                continue;
            }
            m_isLinked.store(false, std::memory_order_release);
        }

        // ── USERPRESENT / wait-for-link phase ────────────────────────────────
        if (!m_isLinked.load(std::memory_order_acquire)) {
            // First try USERPRESENT; if WAIT, fall back to GETCONFIG polling
            bool linked = doUserPresent();
            if (!linked) {
                // Try GETCONFIG — may return linked=true if server already knows us
                linked = doGetConfig();
            }

            if (!linked) {
                // Not yet on server — poll GETCONFIG every 2 s
                std::this_thread::sleep_for(Ms(2000));

                // Check for TCP error during sleep
                if (m_sock == INVALID_SOCKET) continue;

                // Do a heartbeat to keep connection alive during wait
                doHeartbeat();
                if (m_sock == INVALID_SOCKET) continue;

                continue;
            }
            // If linked=true, fall through to polling
        }

        // ── GETPOS polling phase ──────────────────────────────────────────────
        // Read poll interval from config
        float pollMs = 50.0f;
        {
            std::lock_guard<std::mutex> lk(g_configMtx);
            pollMs = g_plgConfig.getposPollMs;
        }
        if (pollMs < 20.0f)   pollMs = 20.0f;
        if (pollMs > 2000.0f) pollMs = 2000.0f;

        auto loopStart = Clock::now();

        doGetPos();

        if (m_sock == INVALID_SOCKET) {
            PLG_LOG_WARN("TCP lost during GETPOS — reconnecting");
            m_isLinked.store(false, std::memory_order_release);
            g_positional.invalidate();
            m_lastConnectAttemptMs = GetTickCount64();
            continue;
        }

        // Periodic heartbeat (every 10 s) — handled implicitly:
        // The server has a 30 s idle timeout; our 50 ms GETPOS polls keep it alive.
        // We only need explicit HEARTBEAT if polling were paused.

        // Sleep remainder of poll interval
        auto elapsed = std::chrono::duration_cast<Ms>(Clock::now() - loopStart).count();
        long long remain = (long long)pollMs - elapsed;
        if (remain > 0)
            std::this_thread::sleep_for(Ms(remain));
    }

    // Shutdown: send USERLEFT if still connected
    if (m_sock != INVALID_SOCKET && m_isLinked.load()) {
        std::string hash;
        {
            std::lock_guard<std::mutex> lk(m_certMtx);
            hash = m_certHash;
        }
        if (!hash.empty()) {
            char cmd[512];
            _snprintf_s(cmd, sizeof(cmd), _TRUNCATE, "USERLEFT %s", hash.c_str());
            sendLine(cmd);
        }
    }

    disconnectFromServer();
    WSACleanup();
    PLG_LOG_BASIC("TcpClient thread exited");
}

} // namespace plg
