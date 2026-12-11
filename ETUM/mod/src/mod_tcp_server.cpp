// ============================================================
// PURPOSE: IOCP TCP server implementation — handles all Mumble plugin connections.
//
// Notes:
//   Architecture:
//   m_listenSock created with WSASocket + SO_REUSEADDR.
//   acceptThread() blocks on accept() (simple — IOCP overkill for accept).
//   Each accepted client gets a dedicated recvThread and sendThread.
//   sweepThread() closes idle connections every 10 s.
//
//   Command parsing: lines are \n-delimited. The recvBuf accumulates bytes
//   until a \n is found, then the complete line is dispatched.
//   Max line length = 4096 bytes; longer lines are discarded.
//
//   GETCONFIG response is JSON. It embeds server config from g_cfg plus the
//   player's linked state and steamId from g_presence. All on one line,
//   terminated with \nEND\n.
//
//   GETPOS response: APOS/CPOS/DIR/UP/STATE/END lines. All floats printed
//   with 4 decimal places. OFFLINE\nEND\n when not in snapshot store.
//
//   Session lifetime: ~1–2 threads per client (recvThread always runs;
//   sendThread runs until sendQueue drains after closeSession). At 500 players
//   this is ~1000 threads peak — within Windows per-process limit (10k+).
//   The notes a thread-pool optimisation path if needed.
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
#include <string>
#include <sstream>
#include <algorithm>
#include <chrono>

#include "mod_tcp_server.h"
#include "mod_logger.h"
#include "mod_config.h"
#include "mod_presence.h"
#include "mod_snapshot.h"
#include "mod_ice_channel_bootstrap.h"
#include "mod_group_channel_prefs.h"
#include "mod_features.h"

#pragma comment(lib, "ws2_32.lib")

namespace ETUM {

TcpServer g_tcpServer;

// Forward-declare global config (defined in mod_main.cpp)
extern ETUM::InjConfig g_cfg;

// ── Session key helper ─────────────────────────────────────────────────────────
static std::string makeSessionKey(const std::string& ip, SOCKET s)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%s:%llu", ip.c_str(), (unsigned long long)s);
    return std::string(buf);
}

// ── Local/private network address check (TEST-ONLY normalization) ────────────
// Treats any RFC1918 private range, loopback, and link-local (APIPA) as
// "this is effectively the same machine/LAN, not a real internet peer" and
// maps it to server_external_ip. This is a same-host/same-LAN testing
// convenience — it is NOT appropriate for production, where a genuine LAN
// player (e.g. two players on the host's home network) would incorrectly
// collapse to the same identity. Gate/remove this before going live.
static bool IsLocalNetworkAddress(const std::string& ip)
{
    if (ip == "127.0.0.1" || ip == "::1" || ip == "localhost") return true;
    if (ip.rfind("127.", 0) == 0)      return true;   // 127.0.0.0/8
    if (ip.rfind("169.254.", 0) == 0)  return true;   // 169.254.0.0/16 (APIPA)
    if (ip.rfind("192.168.", 0) == 0)  return true;   // 192.168.0.0/16
    if (ip.rfind("10.", 0) == 0)       return true;   // 10.0.0.0/8

    // 172.16.0.0/12 — must check the second octet range (16-31)
    if (ip.rfind("172.", 0) == 0) {
        auto dot1 = ip.find('.', 4);
        if (dot1 != std::string::npos) {
            int octet2 = atoi(ip.c_str() + 4);
            if (octet2 >= 16 && octet2 <= 31) return true;
        }
    }
    return false;
}

static std::string NormalizeTestIp(const std::string& ip, const std::string& externalIp)
{
    if (!externalIp.empty() && IsLocalNetworkAddress(ip)) {
        LOG_DIAG("[IP-Normalize] '%s' is local/private — substituting external '%s'",
            ip.c_str(), externalIp.c_str());
        return externalIp;
    }
    return ip;
}

// ── Send-thread implementation ─────────────────────────────────────────────────
void TcpServer::sendThreadFunc(std::shared_ptr<ClientSession> sess)
{
    while (sess->sendRunning.load(std::memory_order_relaxed))
    {
        std::unique_lock<std::mutex> lk(sess->sendMtx);
        sess->sendCv.wait_for(lk, std::chrono::milliseconds(100),
                              [&]{ return !sess->sendQueue.empty()
                                          || !sess->sendRunning.load(); });

        while (!sess->sendQueue.empty())
        {
            std::string msg = std::move(sess->sendQueue.front());
            sess->sendQueue.pop();
            lk.unlock();

            // Blocking send with retry
            int total = (int)msg.size();
            int sent  = 0;
            while (sent < total)
            {
                int rc = ::send(sess->sock, msg.c_str() + sent, total - sent, 0);
                if (rc == SOCKET_ERROR) {
                    int err = WSAGetLastError();
                    if (err == WSAEINTR) continue;
                    LOG_DIAG("[TCP] send() error %d on %s — closing session",
                             err, sess->peerIp.c_str());
                    goto send_exit;
                }
                sent += rc;
            }

            lk.lock();
        }
    }
send_exit:
    return;
}

// ── Enqueue response ──────────────────────────────────────────────────────────
void TcpServer::enqueueResponse(std::shared_ptr<ClientSession> sess, std::string msg)
{
    if (!msg.empty()) {
        std::lock_guard<std::mutex> lk(sess->sendMtx);
        sess->sendQueue.push(std::move(msg));
        sess->sendCv.notify_one();
    }
}

// ── Command dispatch ──────────────────────────────────────────────────────────
void TcpServer::dispatchCommand(std::shared_ptr<ClientSession> sess,
                                const std::string& line)
{
    sess->lastActivityMs = GetTickCount64();

    if (line.empty()) return;

    // Parse: "COMMAND [arg]\n" — arg is everything after the space
    auto sp = line.find(' ');
    std::string cmd = (sp == std::string::npos) ? line : line.substr(0, sp);
    std::string arg = (sp == std::string::npos) ? "" : line.substr(sp + 1);

    // Normalise command to uppercase for resilience
    for (char& c : cmd) c = (char)toupper((unsigned char)c);

    LOG_TRACE("[TCP][%s] cmd=%s arg=%s", sess->peerIp.c_str(), cmd.c_str(), arg.c_str());

    if (cmd == "USERPRESENT")  handleUserPresent(sess, arg);
    else if (cmd == "USERLEFT")     handleUserLeft   (sess, arg);
    else if (cmd == "GETCONFIG")    handleGetConfig  (sess, arg);
    else if (cmd == "GETPOS")       handleGetPos     (sess, arg);
    else if (cmd == "HEARTBEAT")    handleHeartbeat  (sess);
    else {
        LOG_DIAG("[TCP][%s] Unknown command: %s", sess->peerIp.c_str(), cmd.c_str());
    }
}

// ── USERPRESENT ───────────────────────────────────────────────────────────────
// arg format: "<certHash>[ <mumbleUsername>]" — username is everything after
// the first space (so it may itself contain spaces).
void TcpServer::handleUserPresent(std::shared_ptr<ClientSession> sess,
    const std::string& arg)
{
    std::string certHash, username;
    {
        size_t sp = arg.find(' ');
        if (sp == std::string::npos) {
            certHash = arg;
        }
        else {
            certHash = arg.substr(0, sp);
            username = arg.substr(sp + 1);
        }
    }

    if (certHash.empty()) {
        enqueueResponse(sess, "WAIT\n");
        return;
    }

    sess->certHash = certHash;
    sess->mumbleUsername = username;

    // Previously unconditional despite this function's
    // own header comment flagging it as "TEST-ONLY... Gate/remove this
    // before going live" — found during the full config-externalization
    // audit. Now gated by config.ini's [tcp] normalize_local_test_ips
    // (default true, preserving prior behavior on upgrade). Set to false
    // for a production deployment where two real players might
    // legitimately share a LAN/NAT and should NOT be collapsed to the
    // same identity.
    std::string linkIp = g_cfg.tcpNormalizeLocalTestIps
        ? NormalizeTestIp(sess->peerIp, g_cfg.serverExternalIp)
        : sess->peerIp;

    auto res = g_presence.onMumblePresent(certHash, linkIp, username,
        g_cfg.ipLinkTimeoutSec);
    if (res.success)
    {
        sess->isLinked = true;
        std::string steam;
        steam.reserve(res.steamId64.size());
        for (wchar_t c : res.steamId64) steam.push_back((char)(c & 0x7F));

        std::string resp = "LINKED " + steam + "\n";
        enqueueResponse(sess, resp);
        LOG_DIAG("[TCP][%s] USERPRESENT -> LINKED %s (via %s, user='%s')",
            sess->peerIp.c_str(), steam.c_str(), res.method.c_str(),
            username.c_str());
    }
    else
    {
        enqueueResponse(sess, "WAIT\n");
        LOG_DIAG("[TCP][%s] USERPRESENT -> WAIT (hash=%s, user='%s', not yet linked)",
            sess->peerIp.c_str(), certHash.c_str(), username.c_str());
    }
}

// ── USERLEFT ─────────────────────────────────────────────────────────────────
void TcpServer::handleUserLeft(std::shared_ptr<ClientSession> sess,
                                const std::string& certHash)
{
    g_presence.onMumbleLeft(certHash.empty() ? sess->certHash : certHash);
    sess->isLinked = false;
    enqueueResponse(sess, "OK\n");
    LOG_DIAG("[TCP][%s] USERLEFT hash=%s", sess->peerIp.c_str(),
              (certHash.empty() ? sess->certHash : certHash).c_str());
}

// ── GETCONFIG ────────────────────────────────────────────────────────────────
void TcpServer::handleGetConfig(std::shared_ptr<ClientSession> sess,
                                 const std::string& certHash)
{
    const std::string& hash = certHash.empty() ? sess->certHash : certHash;
    bool linked = false;
    std::string steamNarrow;

    auto steamId = g_presence.findByHash(hash);
    if (steamId.has_value()) {
        linked = true;
        for (wchar_t c : *steamId) steamNarrow.push_back((char)(c & 0x7F));
    }

    std::string json = buildConfigJson(linked, steamNarrow, hash);
    enqueueResponse(sess, json + "\nEND\n");
    LOG_DIAG("[TCP][%s] GETCONFIG → linked=%d steam=%s",
             sess->peerIp.c_str(), (int)linked, steamNarrow.c_str());
}

// ── GETPOS ───────────────────────────────────────────────────────────────────
void TcpServer::handleGetPos(std::shared_ptr<ClientSession> sess,
                              const std::string& certHash)
{
    // This is the actual positional-audio data path —
    // APOS/CPOS/DIR/UP/STATE below is what makes VOIP positional audio
    // work at all — and until now nothing anywhere checked
    // FeatureId::VOIP. An operator setting voip=false in
    // feature_toggle.ini correctly propagated through g_features.Resolve()
    // (see mod_main.cpp) but nothing downstream ever asked it the
    // question. Same "OFFLINE\nEND\n" response already used below for
    // "no data available" — no protocol change needed, older plugin
    // builds already handle this response.
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::VOIP)) {
        enqueueResponse(sess, "OFFLINE\nEND\n");
        return;
    }

    const std::string& hash = certHash.empty() ? sess->certHash : certHash;

    auto steamId = g_presence.findByHash(hash);
    if (!steamId.has_value()) {
        enqueueResponse(sess, "OFFLINE\nEND\n");
        return;
    }

    auto snap = g_snapshots.get(*steamId);
    if (!snap.has_value() || !snap->hasValidPawn) {
        enqueueResponse(sess, "OFFLINE\nEND\n");
        return;
    }

    char buf[512];
    int n = snprintf(buf, sizeof(buf),
        "APOS %.4f %.4f %.4f\n"
        "CPOS %.4f %.4f %.4f\n"
        "DIR  %.4f %.4f %.4f\n"
        "UP   %.4f %.4f %.4f\n"
        "STATE %d %d %.4f %d %d\n"
        "END\n",
        snap->avatarPosX, snap->avatarPosY, snap->avatarPosZ,
        snap->cameraPosX, snap->cameraPosY, snap->cameraPosZ,
        snap->fwdX,       snap->fwdY,       snap->fwdZ,
        snap->topX,       snap->topY,       snap->topZ,
        snap->isAlive ? 1 : 0,
        snap->groupId,
        snap->growth,
        // Trailing 4th field, added after groupId/growth — a plugin
        // build predating this change simply won't read it (sscanf_s just
        // stops after its format specifiers are satisfied), so this is
        // backward compatible with any client still running the 3-field parser.
        snap->isAdminFreeCam ? 1 : 0,
        // 5th field, same
        // backward-compatibility reasoning as the 4th — whether THIS
        // player has asked (via the companion app's join/leave button) to
        // be routed into their group's Mumble channel. Session-only, see
        // mod_group_channel_prefs.h; defaults to false for anyone who
        // hasn't touched the button, including immediately after login.
        ETUM::group_channel_prefs::GetWantsGroupChannel(*steamId) ? 1 : 0
    );
    if (n > 0 && n < (int)sizeof(buf))
        enqueueResponse(sess, std::string(buf, (size_t)n));
    else
        enqueueResponse(sess, "OFFLINE\nEND\n");
}

// ── HEARTBEAT ────────────────────────────────────────────────────────────────
void TcpServer::handleHeartbeat(std::shared_ptr<ClientSession> sess)
{
    enqueueResponse(sess, "PONG\n");
}

// ── buildConfigJson ───────────────────────────────────────────────────────────
std::string TcpServer::buildConfigJson(bool isLinked,
                                        const std::string& steamId64,
                                        const std::string& certHash) const
{
    // Build context string: "evrima:<server_ip>:<game_port>"
    char ctx[300];
    snprintf(ctx, sizeof(ctx), "evrima:%s:%d",
             g_cfg.serverExternalIp.c_str(), g_cfg.gamePort);

    // Build channel names as JSON-escaped strings
    auto jsesc = [](const std::string& s) -> std::string {
        std::string out;
        out.reserve(s.size() + 4);
        for (unsigned char c : s) {
            if (c == '"')  { out += "\\\""; }
            else if (c == '\\') { out += "\\\\"; }
            else           { out += (char)c; }
        }
        return out;
    };

    // Channel passwords are included in this JSON blob exactly like
    // any other channel setting the plugin needs — the blob travels over the
    // existing local TCP connection to the player's own machine, same trust
    // boundary as every other GETCONFIG field. They are never written to any
    // log line (see mod_config.cpp's loader, which also never logs them).
    //
    // Dead/Global/Group passwords now go through
    // mod_ice_channel_bootstrap.cpp's resolved values instead of the raw
    // config fields directly — that's where the
    // dead_channel_password/global_channel_password/group_channel_password
    // > channel_password > auto-generated precedence actually gets
    // resolved (see channel_bootstrap.h). Falls back to the raw config
    // field if bootstrap hasn't produced a result yet (e.g. Ice not
    // connected) — same value that used to be sent unconditionally, so
    // nothing regresses for a player who connects before the first
    // successful bootstrap.
    auto boot = ETUM::ice::channel_bootstrap::GetLastResult();
    const std::string deadPassword   = boot.deadChannelPasswordOverride.value_or(g_cfg.deadChannelPassword);
    const std::string globalPassword = boot.globalChannelPasswordOverride.value_or(g_cfg.globalChannelPassword);
    const std::string groupPassword  = !boot.groupChannelPassword.empty()
        ? boot.groupChannelPassword : g_cfg.groupChannelPassword;

    char buf[1536];
    int n = snprintf(buf, sizeof(buf),
        "{\"linked\":%s,\"steam_id\":\"%s\","
        "\"pa_min_dist\":%.2f,\"pa_max_dist\":%.2f,\"pa_bloom\":%.3f,"
        "\"alive_channel\":\"%s\",\"dead_channel\":\"%s\","
        "\"global_channel\":\"%s\",\"group_channel_prefix\":\"%s\","
        "\"channel_password\":\"%s\",\"alive_channel_password\":\"%s\","
        "\"dead_channel_password\":\"%s\",\"global_channel_password\":\"%s\","
        "\"group_channel_password\":\"%s\","
        "\"channel_routing\":%s,\"routing_interval_sec\":%.2f,"
        "\"context\":\"%s\","
        "\"getpos_poll_ms\":%.1f,\"debug_level\":0}",
        isLinked ? "true" : "false",
        steamId64.c_str(),
        g_cfg.paMinDist, g_cfg.paMaxDist, g_cfg.paBloom,
        jsesc(g_cfg.aliveChannel).c_str(),
        jsesc(g_cfg.deadChannel).c_str(),
        jsesc(g_cfg.globalChannel).c_str(),
        jsesc(g_cfg.groupChannelPrefix).c_str(),
        jsesc(g_cfg.channelPassword).c_str(),
        jsesc(g_cfg.aliveChannelPassword).c_str(),
        jsesc(deadPassword).c_str(),
        jsesc(globalPassword).c_str(),
        jsesc(groupPassword).c_str(),
        // IsEnabled(FeatureId::ChannelRouting), not the
        // raw g_cfg.routingEnabled — same bug VOIP had: the raw legacy
        // config flag was reported here directly, bypassing
        // feature_toggle.ini's override entirely. The plugin decides
        // whether to actually move the player between channels based on
        // this one JSON field, so this is the ENTIRE server-side gate for
        // channel routing — there's no other call site to fix.
        ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::ChannelRouting) ? "true" : "false",
        g_cfg.routingIntervalSec,
        ctx,
        (double)g_cfg.positionPollMs
    );

    return (n > 0 && n < (int)sizeof(buf)) ? std::string(buf) : "{\"linked\":false}";
}

// ── Per-client receive thread ─────────────────────────────────────────────────
void TcpServer::recvThread(std::shared_ptr<ClientSession> sess)
{
    char rawBuf[4096];
    while (m_running.load(std::memory_order_relaxed))
    {
        int rc = ::recv(sess->sock, rawBuf, sizeof(rawBuf) - 1, 0);
        if (rc <= 0) {
            if (rc == 0)
                LOG_DIAG("[TCP][%s] Connection closed by client", sess->peerIp.c_str());
            else
                LOG_DIAG("[TCP][%s] recv() error %d", sess->peerIp.c_str(), WSAGetLastError());
            break;
        }

        rawBuf[rc] = '\0';
        sess->recvBuf.append(rawBuf, (size_t)rc);

        // Guard against unbounded buffer growth
        if (sess->recvBuf.size() > 8192) {
            LOG_WARN("[TCP][%s] recv buffer overflow — discarding", sess->peerIp.c_str());
            sess->recvBuf.clear();
            continue;
        }

        // Dispatch all complete lines
        size_t pos;
        while ((pos = sess->recvBuf.find('\n')) != std::string::npos)
        {
            std::string line = sess->recvBuf.substr(0, pos);
            sess->recvBuf.erase(0, pos + 1);

            // Strip trailing \r
            if (!line.empty() && line.back() == '\r')
                line.pop_back();

            dispatchCommand(sess, line);
        }
    }

    // Cleanup: drain send queue, close socket
    {
        sess->sendRunning.store(false, std::memory_order_release);
        sess->sendCv.notify_all();
    }
    if (sess->sendThread.joinable()) sess->sendThread.join();

    // Remove from map
    std::string key = makeSessionKey(sess->peerIp, sess->sock);
    closeSession(key, "recv thread exiting");
}

// ── closeSession ──────────────────────────────────────────────────────────────
void TcpServer::closeSession(const std::string& key, const char* reason)
{
    std::shared_ptr<ClientSession> sess;
    {
        std::unique_lock<std::shared_mutex> wl(m_sessionsMtx);
        auto it = m_sessions.find(key);
        if (it == m_sessions.end()) return;
        sess = it->second;
        m_sessions.erase(it);
    }

    if (!sess->certHash.empty())
        g_presence.onMumbleLeft(sess->certHash);

    ::closesocket(sess->sock);
    sess->sock = INVALID_SOCKET;

    LOG_DIAG("[TCP][%s] Session closed: %s", sess->peerIp.c_str(), reason);
}

// ── Accept thread ─────────────────────────────────────────────────────────────
void TcpServer::acceptThread()
{
    LOG_DIAG("[TCP] Listening on port %d (max %d connections)",
              /* port stored in listen sock's bound port — derive from config */
              g_cfg.tcpPort, m_maxConns);

    while (m_running.load(std::memory_order_relaxed))
    {
        sockaddr_in clientAddr{};
        int addrLen = (int)sizeof(clientAddr);
        SOCKET clientSock = ::accept(m_listenSock,
                                     reinterpret_cast<sockaddr*>(&clientAddr),
                                     &addrLen);
        if (clientSock == INVALID_SOCKET) {
            if (m_running.load()) {
                int err = WSAGetLastError();
                if (err != WSAEINTR)
                    LOG_WARN("[TCP] accept() error %d", err);
            }
            continue;
        }

        // Client IP string
        char ipBuf[INET_ADDRSTRLEN] = "unknown";
        inet_ntop(AF_INET, &clientAddr.sin_addr, ipBuf, sizeof(ipBuf));
        std::string peerIp = ipBuf;

        // Connection limit check
        {
            std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
            if ((int)m_sessions.size() >= m_maxConns) {
                LOG_WARN("[TCP] Max connections (%d) reached — rejecting %s",
                         m_maxConns, peerIp.c_str());
                ::closesocket(clientSock);
                continue;
            }
        }

        auto sess             = std::make_shared<ClientSession>();
        sess->sock            = clientSock;
        sess->peerIp          = peerIp;
        sess->lastActivityMs  = GetTickCount64();

        std::string key = makeSessionKey(peerIp, clientSock);

        // Start send thread
        sess->sendRunning.store(true, std::memory_order_release);
        sess->sendThread = std::thread(&TcpServer::sendThreadFunc, this, sess);

        // Insert into map
        {
            std::unique_lock<std::shared_mutex> wl(m_sessionsMtx);
            m_sessions[key] = sess;
        }

        // Start per-client receive thread (detached — self-cleaning)
        std::thread recvT(&TcpServer::recvThread, this, sess);
        recvT.detach();

        LOG_DIAG("[TCP] Client connected: %s (total: %zu)",
                  peerIp.c_str(), m_sessions.size());
    }
}

// ── Timeout sweeper ───────────────────────────────────────────────────────────
void TcpServer::sweepThread()
{
    while (m_running.load(std::memory_order_relaxed))
    {
        // Was hardcoded `std::chrono::seconds(10)` with
        // no config key at all — found during the full
        // config-externalization audit. Clamp defensively since this value
        // gates a sleep_for() on a background thread; a zero/negative
        // config value would busy-loop.
        int sweepSec = g_cfg.tcpSweepIntervalSec > 0 ? g_cfg.tcpSweepIntervalSec : 10;
        std::this_thread::sleep_for(std::chrono::seconds(sweepSec));

        uint64_t now    = GetTickCount64();
        uint64_t limit  = (uint64_t)m_timeoutSec * 1000ULL;

        std::vector<std::string> toClose;
        {
            std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
            for (const auto& kv : m_sessions) {
                if (now - kv.second->lastActivityMs > limit)
                    toClose.push_back(kv.first);
            }
        }

        for (const auto& key : toClose) {
            LOG_DIAG("[TCP] Idle timeout: closing %s", key.c_str());
            closeSession(key, "idle timeout");
        }
    }
}

// ── Public: start ─────────────────────────────────────────────────────────────
bool TcpServer::start(const std::string& bindAddr, uint16_t port,
                       int maxConns, int timeoutSec)
{
    m_maxConns   = maxConns;
    m_timeoutSec = timeoutSec;

    m_listenSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listenSock == INVALID_SOCKET) {
        LOG_ERR("[TCP] socket() failed: %d", WSAGetLastError());
        return false;
    }

    // SO_REUSEADDR so we can restart quickly
    int optval = 1;
    ::setsockopt(m_listenSock, SOL_SOCKET, SO_REUSEADDR,
                 reinterpret_cast<const char*>(&optval), sizeof(optval));

    sockaddr_in srvAddr{};
    srvAddr.sin_family = AF_INET;
    srvAddr.sin_port   = htons(port);
    if (inet_pton(AF_INET, bindAddr.c_str(), &srvAddr.sin_addr) != 1)
        srvAddr.sin_addr.s_addr = INADDR_ANY;

    if (::bind(m_listenSock, reinterpret_cast<sockaddr*>(&srvAddr),
               (int)sizeof(srvAddr)) == SOCKET_ERROR) {
        LOG_ERR("[TCP] bind() failed on port %u: %d", port, WSAGetLastError());
        ::closesocket(m_listenSock);
        m_listenSock = INVALID_SOCKET;
        return false;
    }

    if (::listen(m_listenSock, SOMAXCONN) == SOCKET_ERROR) {
        LOG_ERR("[TCP] listen() failed: %d", WSAGetLastError());
        ::closesocket(m_listenSock);
        m_listenSock = INVALID_SOCKET;
        return false;
    }

    m_running.store(true, std::memory_order_release);
    m_acceptThread = std::thread(&TcpServer::acceptThread, this);
    m_sweepThread  = std::thread(&TcpServer::sweepThread,  this);

    LOG_DIAG("[TCP] Server started on %s:%u", bindAddr.c_str(), port);
    return true;
}

// ── Public: stop ─────────────────────────────────────────────────────────────
void TcpServer::stop()
{
    if (!m_running.exchange(false)) return;

    // Interrupt accept() by closing the listen socket
    if (m_listenSock != INVALID_SOCKET) {
        ::closesocket(m_listenSock);
        m_listenSock = INVALID_SOCKET;
    }

    if (m_acceptThread.joinable()) m_acceptThread.join();
    if (m_sweepThread.joinable())  m_sweepThread.join();

    // Close all sessions
    std::vector<std::string> keys;
    {
        std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
        for (const auto& kv : m_sessions) keys.push_back(kv.first);
    }
    for (const auto& k : keys) closeSession(k, "server shutdown");

    LOG_DIAG("[TCP] Server stopped");
}

// ── Public: broadcast ─────────────────────────────────────────────────────────
void TcpServer::broadcast(const std::string& msg)
{
    std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
    for (const auto& kv : m_sessions)
        enqueueResponse(kv.second, msg);
}

} // namespace ETUM
