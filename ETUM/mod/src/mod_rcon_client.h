#pragma once
// ============================================================
// PURPOSE: RCON client for the game server's OWN RCON interface (Game.ini's
//          bRconEnabled/RconPort/RconPassword). This is the "Game" side of
//          The app's two RCON sub-panels — NOT Murmur/Mumble's Ice
//          interface (that's mod_ice_client.h, still a stub).
//
// Notes:
//   Frame format and opcode table are per
//   cross-confirmed against
//   the provided (live-probed
//   0x00-0xFF sweep against a running server — the more
//   authoritative of the two sources where they overlap, which
//   they do exactly everywhere this file relies on them):
//             Auth:     0x01 + <password bytes, UTF-8, no null terminator>
//             Commands: 0x02 + <opcode byte> + <args as UTF-8>
//   The 0x02 ExecCommand prefix is mandatory on every non-auth
//   frame — omitting it causes silent rejection per both sources.
//   also confirms KickPlayer (0x30) is a
//   no-op when self-targeted (server accepts the frame, no
//   effect) — not a bug in this client, just don't expect a kick
//   button to work against the admin's own connected character.
//   Kick/Ban argument format — RESOLVED by the project owner directly
//   (source of EVRIMA_RCON_opcode_table_v2.txt, confirmed as their
//   own capture, explicitly designated "the full proper rcon
//   usages"). Current, correct formats:
//             KickPlayer (0x30): SteamID64,Reason
//             BanPlayer  (0x20): SteamID64,Reason,Duration (NOT the
//               earlier-assumed Name,SteamID64,Reason,Time shape from
//               that shape is superseded)
//   Duration's unit is still not nailed down (seconds vs minutes
//   vs something else) — that part of (original, now
//   resolved-except-for-this) remains open. BanPlayerNative is
//   STILL not wired into the default one-click Ban button even
//   though the argument format is now trusted — that's a
//   SEPARATE, still-open problem (no confirmed RCON "unban"
//   opcode, so BanRegistry's own Unban couldn't undo a native
//   ban), not an argument-format one. Don't wire it in without
//   also resolving that.
//   EVRIMA_RCON_console_commands.txt is real tested RCON client
//   output (per the project owner: captured from an actual RCON client's
//   `help` command, with the getplayerdata/serverdetails/
//   playerlist examples at the bottom added by the project owner from
//   their own live testing) — NOT a separate local-console
//   interface as an earlier revision of this note incorrectly
//   guessed. Its verb-style names (`kick`, `ban`, `playerlist`,
//   `directmessage`) are that particular RCON client's own
//   display/help layer over the same binary protocol, and its
//   note that targets accept "EOS or Steam ID or Name" (not just
//   SteamID64) is worth relying on if a future raw-command UI
//   wants to accept pasted-in display names. Its pretty-printed
//   response bodies ("Online players (N):\n  Name(alias)  -  ID")
//   may still be that client's own formatting rather than raw
//   wire bytes — GetPlayerList()/RecvResponse() below still parse
//   only the hex-verified "PlayerList\n...\n\n" shape from
//   which remains the wire-format source
//   of truth until/unless a raw byte capture says otherwise.
//   — Three Different Behaviors"):
//             Auth              -> no terminator, "Password Accepted", 500ms read
//             0x40 GetPlayerList -> terminated by "\n\n" (empty server still
//                                   sends "PlayerList\n\n")
//             everything else    -> single '\n' or nothing at all — reading
//                                   for "\n\n" on these will hang forever.
//   RecvResponse() below takes an explicit TerminationMode per call
//   site rather than trying to infer it from the opcode, so a
//   future opcode addition can't silently pick the wrong mode.
//   Connects fresh per command rather than holding one long-lived
//   socket. This project's admin RCON usage is inherently
//   low-frequency (button clicks in the companion app, not a
//   streaming feed), and's own "RCON Rate Limiting" note
//   recommends <1 cmd/sec for admin-style usage anyway — a
//   persistent connection buys nothing here and avoids having to
//   detect/recover a half-dead long-lived socket. g_rconMutex
//   serializes calls so two admin clicks in flight at once don't
//   interleave frames on top of each other (this client is NOT
//   reentrant across concurrent calls from multiple threads).
//   Never call from the game thread — this does blocking socket
//   I/O (loopback, but still real I/O). All CompanionTcpServer
//   handlers already run on a per-session recv thread, not the
//   game thread, so this is safe to call directly from
//   mod_companion_server.cpp handlers. mod_hooks.cpp's connect-time
//   ban check (HookedSetAdminCred) is the one call site that DOES
//   run on the game thread — see mod_companion_bans.h's own note
//   on why that call is dispatched onto a worker thread instead of
//   calling RconClient directly inline.
//   0x60 Pause is confirmed broken (stub, times out) — not
//   exposed here at all, deliberately no wrapper for it.
// ============================================================
#include <cstdint>
#include <string>
#include <vector>

namespace ETUM::rcon {

struct RconPlayer {
    std::string steamId;
    std::string displayName;
};

// Loaded from Game.ini ([/Script/TheIsle.TIGameSession]: bRconEnabled,
// RconPort, RconPassword) — see mod_rcon_client.cpp's Reload(). Never
// sourced from companion.ini and never sent to the companion app client
// .
struct RconSettings {
    bool        enabled  = false;
    std::wstring host    = L"127.0.0.1"; // the game server's own RCON always binds loopback-reachable for this project's deployment model
    int         port     = 0;
    std::string password;
    bool        loaded   = false;
};

class RconClient {
public:
    // Re-reads bRconEnabled/RconPort/RconPassword from the Game.ini path
    // already resolved by CompanionConfig (g_companionCfg.gameIniFullPath)
    // — same file AdminRegistry reads AdminsSteamIDs from, just different
    // keys. Cheap; safe to call from a heartbeat timer (mod_heartbeat.cpp)
    // on the same cadence as AdminRegistry::Reload(), or lazily on first
    // use — current wiring does the latter, see .cpp.
    void Reload(const std::wstring& gameIniFullPath);

    bool IsConfigured() const;

    // High-level wrappers — each opens its own short-lived connection.
    // Return false + fills `err` on any failure (not configured, connect
    // failed, auth rejected, timeout). A false return should never crash
    // or throw — callers (mod_companion_server.cpp handlers) surface `err`
    // back to the admin client as the response's error detail.
    bool GetPlayerList(std::vector<RconPlayer>& outPlayers, std::string& err);
    bool GetPlayerDataRaw(std::string& outRaw, std::string& err); // 0x77 — richest single source, not parsed here
    bool Announce(const std::string& message, std::string& err);          // 0x10
    bool DirectMessage(const std::string& steamId64, const std::string& message, std::string& err); // 0x11
    // 0x30 KickPlayer — SteamID64,Reason (per EVRIMA_RCON_opcode_table_v2.txt,
    // confirmed by the project owner as authoritativeb). `reason`
    // defaults to empty; the trailing comma is still sent even when empty
    // since the arg format is positional (SteamID64,Reason), not
    // key-value. Also the mechanism BanRegistry uses to enforce a ban
    // immediately.
    bool KickPlayer(const std::string& steamId64, const std::string& reason, std::string& err);

    // 0x20 BanPlayer — SteamID64,Reason,Duration. CONFIRMED REAL
    // and this argument shape is now trusted (b — supersedes the
    // earlier 4-field Name,SteamID64,Reason,Time guess). Still
    // deliberately NOT called by handleAdminRconBanPlayer's default
    // one-click Ban flow (mod_companion_server.cpp) — that's gated on a
    // SEPARATE, still-open problem, not this one:
    //   1. Duration's unit (seconds/minutes/other) is still unverified —
    //      a wrong unit could produce a ban far longer or shorter than
    //      intended.
    //   2. There is no confirmed RCON "unban" opcode. If this native ban
    //      persists server-side independent of BanRegistry (likely, since
    //      it's presumably the same mechanism the in-game admin ban UI
    //      uses), calling it means ADMIN_RCON_UNBAN_PLAYER — which only
    //      ever removes BanRegistry's OWN record — cannot actually lift
    //      it. That would make "Unban" lie about what it did.
    // Available for a future opt-in "native ban" action once both are
    // confirmed. Exposed today only via the existing raw ExecRaw/
    // ADMIN_RCON_EXEC passthrough for admins who want to use it manually,
    // eyes open.
    bool BanPlayerNative(const std::string& steamId64, const std::string& reason, double duration, std::string& err);

    bool GetQueueStatus(std::string& outRaw, std::string& err);           // 0x93

    // Raw passthrough for the companion app's "advanced use" raw command
    // entry. `args` is sent exactly as given. Caller supplies
    // the correct termination mode for the opcode they're sending — see
    // above. Defaults to SingleNewlineOrNone since that covers every
    // opcode except 0x40.
    enum class TerminationMode { DoubleNewline, SingleNewlineOrNone };
    bool ExecRaw(uint8_t opcode, const std::string& args, std::string& outRaw, std::string& err,
        TerminationMode mode = TerminationMode::SingleNewlineOrNone);

private:
    RconSettings m_settings;
    uint64_t     m_lastReloadMs = 0;
    std::wstring m_gameIniPath;

    // Returns INVALID_SOCKET (via out-param success flag) on failure.
    // Opens the socket, connects, sends the 0x01+password auth frame, and
    // reads the (unterminated, 500ms-timeout) auth response. Caller owns
    // the resulting socket and must closesocket() it when done — every
    // high-level wrapper above does exactly one command per connection
    // then closes, per.
    bool connectAndAuth(uintptr_t& outSockHandle, std::string& err);
};

extern RconClient g_rconClient;

} // namespace ETUM::rcon
