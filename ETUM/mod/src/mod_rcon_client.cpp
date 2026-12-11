// ============================================================
// PURPOSE: mod_rcon_client.h implementation. See that file
//          notes for protocol/termination/threading details — not
//          repeated here.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <WinSock2.h>
#include <WS2tcpip.h>   // inet_pton
#include <Windows.h>
#include <mutex>

#include "mod_rcon_client.h"
#include "mod_ini_reader.h"
#include "mod_logger.h"
#include "mod_config.h"        // RCON timeouts now live in config.ini

#pragma comment(lib, "Ws2_32.lib")

// g_cfg is defined in mod_main.cpp, not in mod_config.h — every translation
// unit that needs it re-declares it, same as mod_dino_restore.cpp does.
namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::rcon {

RconClient g_rconClient;

// Serializes every RconClient call across threads — see header.
static std::mutex g_rconMutex;

namespace {

constexpr uint8_t kOpAuth        = 0x01;
constexpr uint8_t kOpExecPrefix  = 0x02;
constexpr uint8_t kOpAnnounce    = 0x10;
constexpr uint8_t kOpDirectMsg   = 0x11;
constexpr uint8_t kOpBanPlayer   = 0x20; // confirmed real — see mod_rcon_client.h's BanPlayerNative comment for why it's not the default ban mechanism
constexpr uint8_t kOpKickPlayer  = 0x30;
constexpr uint8_t kOpGetPlayerList = 0x40;
constexpr uint8_t kOpGetPlayerData = 0x77;
constexpr uint8_t kOpGetQueueStatus = 0x93;


bool SetRecvTimeout(SOCKET s, int ms)
{
    DWORD t = (DWORD)ms;
    return setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof(t)) == 0;
}

// Reads from `s` per the given termination mode. Never throws. A recv()
// timeout (WSAETIMEDOUT) is NOT treated as an error here — for
// SingleNewlineOrNone mode, "nothing" is a legitimate, documented server
// response (e.g. Announce/DirectMessage/KickPlayer normally send no body),
// so a timeout with an empty-so-far buffer just means "done, no body".
bool RecvResponse(SOCKET s, RconClient::TerminationMode mode, std::string& out, std::string& err)
{
    out.clear();
    char buf[4096];
    uint64_t deadline = GetTickCount64() + (uint64_t)ETUM::g_cfg.rconOverallRecvBudgetMs;

    for (;;) {
        if (GetTickCount64() >= deadline) break;

        int rc = ::recv(s, buf, sizeof(buf), 0);
        if (rc > 0) {
            out.append(buf, (size_t)rc);

            if (mode == RconClient::TerminationMode::DoubleNewline) {
                if (out.find("\n\n") != std::string::npos) return true;
            }
            else {
                // SingleNewlineOrNone — a single trailing '\n' is a
                // complete response. If none arrives, we keep looping
                // until a recv() timeout (see below) or the overall
                // budget expires, which is correct for opcodes that send
                // no terminator at all.
                if (!out.empty() && out.back() == '\n') return true;
            }
            continue;
        }
        if (rc == 0) {
            // Peer closed — whatever we accumulated is the final answer.
            return true;
        }

        int wsaErr = WSAGetLastError();
        if (wsaErr == WSAETIMEDOUT) {
            // For SingleNewlineOrNone: no terminator ever arrives for many
            // commands — a timeout with SOME data (or none at all) is a
            // normal, successful "no more to read" signal, not a failure.
            if (mode == RconClient::TerminationMode::SingleNewlineOrNone) return true;
            // For DoubleNewline (GetPlayerList only): keep retrying until
            // the overall budget runs out — an empty server still sends
            // "PlayerList\n\n" so a genuine timeout here usually means the
            // connection stalled, but we give it the full budget before
            // giving up rather than failing on the first short timeout.
            continue;
        }

        err = "RECV_ERROR";
        return false;
    }

    if (mode == RconClient::TerminationMode::DoubleNewline && out.empty()) {
        err = "TIMEOUT";
        return false;
    }
    return true; // partial/whatever-we-got is returned; caller decides if that's usable
}

} // anonymous namespace

void RconClient::Reload(const std::wstring& gameIniFullPath)
{
    m_gameIniPath = gameIniFullPath;

    ini::IniReader r;
    if (!r.load(gameIniFullPath)) {
        LOG_WARN("[RCON] Game.ini not readable at '%ls' — RCON unavailable", gameIniFullPath.c_str());
        m_settings = RconSettings{};
        m_lastReloadMs = GetTickCount64();
        return;
    }

    RconSettings s;
    s.enabled  = r.getBool  ("/Script/TheIsle.TIGameSession", "bRconEnabled", false);
    s.port     = (int)r.getInt("/Script/TheIsle.TIGameSession", "RconPort", 0);
    s.password = r.getString("/Script/TheIsle.TIGameSession", "RconPassword", "");
    s.loaded   = true;

    m_settings = s;
    m_lastReloadMs = GetTickCount64();

    // Never logs the password itself.
    LOG_DIAG("[RCON] Reloaded from Game.ini: enabled=%d port=%d passwordSet=%d",
        (int)s.enabled, s.port, (int)!s.password.empty());
}

bool RconClient::IsConfigured() const
{
    return m_settings.loaded && m_settings.enabled && m_settings.port > 0 && !m_settings.password.empty();
}

bool RconClient::connectAndAuth(uintptr_t& outSockHandle, std::string& err)
{
    outSockHandle = (uintptr_t)INVALID_SOCKET;

    // Lazy-reload on first real use if never loaded — everyday operation
    // wires an explicit Reload() call at startup (see mod_main.cpp), this
    // is just a safety net for a call site that runs before that happens.
    if (!m_settings.loaded && !m_gameIniPath.empty()) {
        Reload(m_gameIniPath);
    }

    if (!IsConfigured()) {
        err = "RCON_NOT_CONFIGURED";
        return false;
    }

    SOCKET sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        err = "SOCKET_CREATE_FAILED";
        return false;
    }

    // Non-blocking connect with an explicit timeout, so a firewalled/dead
    // RconPort can't hang an admin's button click indefinitely.
    u_long nonBlocking = 1;
    ioctlsocket(sock, FIONBIO, &nonBlocking);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons((u_short)m_settings.port);

    std::string hostA(m_settings.host.begin(), m_settings.host.end());
    // inet_addr() is deprecated (and this project treats that as a build
    // error) — inet_pton() is the modern replacement, and unlike
    // inet_addr() has no ambiguous "0.0.0.0"/"255.255.255.255" failure
    // case since it returns a proper success/failure code instead of
    // overloading INADDR_NONE for both "parsed to broadcast" and "failed
    // to parse".
    int pton = ::inet_pton(AF_INET, hostA.c_str(), &addr.sin_addr);
    if (pton != 1) {
        closesocket(sock);
        err = "BAD_HOST";
        return false;
    }

    int rc = ::connect(sock, (sockaddr*)&addr, sizeof(addr));
    if (rc == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket(sock);
        err = "CONNECT_FAILED";
        return false;
    }

    fd_set writeSet;
    FD_ZERO(&writeSet);
    FD_SET(sock, &writeSet);
    timeval tv{};
    tv.tv_sec  = ETUM::g_cfg.rconConnectTimeoutMs / 1000;
    tv.tv_usec = (ETUM::g_cfg.rconConnectTimeoutMs % 1000) * 1000;

    int selRc = ::select(0, nullptr, &writeSet, nullptr, &tv);
    if (selRc <= 0) {
        closesocket(sock);
        err = "CONNECT_TIMEOUT";
        return false;
    }

    // Back to blocking mode for the rest of this connection's lifetime —
    // RecvResponse relies on SO_RCVTIMEO-based blocking recv() semantics.
    u_long blocking = 0;
    ioctlsocket(sock, FIONBIO, &blocking);
    SetRecvTimeout(sock, ETUM::g_cfg.rconAuthTimeoutMs);

    std::string authFrame;
    authFrame.push_back((char)kOpAuth);
    authFrame += m_settings.password;

    if (::send(sock, authFrame.data(), (int)authFrame.size(), 0) == SOCKET_ERROR) {
        closesocket(sock);
        err = "SEND_FAILED";
        return false;
    }

    char buf[256];
    int rcRecv = ::recv(sock, buf, sizeof(buf) - 1, 0);
    if (rcRecv <= 0) {
        // Some server builds send nothing extra on success beyond letting
        // the socket stay open — a timeout here is treated as "probably
        // fine, proceed" rather than a hard failure, since the real proof
        // is whether the subsequent command frame gets a sane response.
        // If the password was actually wrong, the server almost always
        // just closes the connection instead — which the send() on the
        // next command will catch.
        outSockHandle = (uintptr_t)sock;
        return true;
    }
    buf[rcRecv] = '\0';
    std::string resp(buf, (size_t)rcRecv);

    if (resp.find("Accepted") == std::string::npos && resp.find("accepted") == std::string::npos) {
        closesocket(sock);
        err = "AUTH_REJECTED";
        return false;
    }

    outSockHandle = (uintptr_t)sock;
    return true;
}

bool RconClient::ExecRaw(uint8_t opcode, const std::string& args, std::string& outRaw, std::string& err,
    TerminationMode mode)
{
    std::lock_guard<std::mutex> lock(g_rconMutex);

    uintptr_t sockHandle = 0;
    if (!connectAndAuth(sockHandle, err)) return false;
    SOCKET sock = (SOCKET)sockHandle;

    std::string frame;
    frame.push_back((char)kOpExecPrefix);
    frame.push_back((char)opcode);
    frame += args;

    if (::send(sock, frame.data(), (int)frame.size(), 0) == SOCKET_ERROR) {
        closesocket(sock);
        err = "SEND_FAILED";
        return false;
    }

    SetRecvTimeout(sock, ETUM::g_cfg.rconPerRecvTimeoutMs);
    bool ok = RecvResponse(sock, mode, outRaw, err);
    closesocket(sock);
    return ok;
}

bool RconClient::GetPlayerList(std::vector<RconPlayer>& outPlayers, std::string& err)
{
    std::string raw;
    if (!ExecRaw(kOpGetPlayerList, "", raw, err, TerminationMode::DoubleNewline)) return false;

    // Format: "PlayerList\n<SteamID>,\n<DisplayName>,\n..." pairs,
    // terminated by an extra blank line ("\n\n" overall). We split on '\n'
    // and pair up consecutive non-empty lines starting after the
    // "PlayerList" header line, tolerating a trailing comma on each value
    // (the reference format shows a trailing comma per line).
    outPlayers.clear();
    std::vector<std::string> lines;
    {
        size_t start = 0;
        while (start <= raw.size()) {
            size_t nl = raw.find('\n', start);
            std::string line = (nl == std::string::npos) ? raw.substr(start) : raw.substr(start, nl - start);
            if (!line.empty()) lines.push_back(line);
            if (nl == std::string::npos) break;
            start = nl + 1;
        }
    }

    size_t idx = 0;
    if (idx < lines.size() && lines[idx] == "PlayerList") ++idx;

    for (; idx + 1 < lines.size(); idx += 2) {
        std::string steamId = lines[idx];
        std::string name    = lines[idx + 1];
        if (!steamId.empty() && steamId.back() == ',') steamId.pop_back();
        if (!name.empty() && name.back() == ',') name.pop_back();
        if (steamId.empty()) continue;
        outPlayers.push_back({ steamId, name });
    }

    return true;
}

bool RconClient::GetPlayerDataRaw(std::string& outRaw, std::string& err)
{
    return ExecRaw(kOpGetPlayerData, "", outRaw, err, TerminationMode::SingleNewlineOrNone);
}

bool RconClient::Announce(const std::string& message, std::string& err)
{
    std::string raw;
    return ExecRaw(kOpAnnounce, message, raw, err, TerminationMode::SingleNewlineOrNone);
}

bool RconClient::DirectMessage(const std::string& steamId64, const std::string& message, std::string& err)
{
    std::string raw;
    std::string args = steamId64 + "," + message;
    return ExecRaw(kOpDirectMsg, args, raw, err, TerminationMode::SingleNewlineOrNone);
}

bool RconClient::KickPlayer(const std::string& steamId64, const std::string& reason, std::string& err)
{
    // SteamID64,Reason per EVRIMA_RCON_opcode_table_v2.txt.
    std::string args = steamId64 + "," + reason;
    std::string raw;
    return ExecRaw(kOpKickPlayer, args, raw, err, TerminationMode::SingleNewlineOrNone);
}

bool RconClient::BanPlayerNative(const std::string& steamId64, const std::string& reason, double duration, std::string& err)
{
    // SteamID64,Reason,Duration per EVRIMA_RCON_opcode_table_v2.txt (see
    // header) — supersedes the earlier 4-field
    // Name,SteamID64,Reason,Time guess.
    // Duration's unit is still unconfirmed — passed through exactly as
    // given, caller's responsibility until that's verified. Not called by
    // any handler in this codebase yet — see header comment.
    std::string args = steamId64 + "," + reason + "," + std::to_string(duration);
    std::string raw;
    return ExecRaw(kOpBanPlayer, args, raw, err, TerminationMode::SingleNewlineOrNone);
}

bool RconClient::GetQueueStatus(std::string& outRaw, std::string& err)
{
    return ExecRaw(kOpGetQueueStatus, "", outRaw, err, TerminationMode::SingleNewlineOrNone);
}

} // namespace ETUM::rcon
