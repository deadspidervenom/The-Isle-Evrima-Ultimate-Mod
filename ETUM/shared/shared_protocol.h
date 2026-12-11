#pragma once
// shared_protocol.h — IsleETUM TCP protocol string constants
// Used by both version.dll (mod/server) and plugin_isle_positional.dll (client).
// Text-based, line-delimited (\n), UTF-8. Default port 27020.

namespace ETUM::proto {

    // ── Commands: Plugin → mod ──────────────────────────────────────────
    // USERPRESENT <certHash>\n
    //   Sent immediately after Mumble server synchronize.
    //   certHash = Mumble certificate hash from getUserHash().
    inline constexpr const char* CMD_USERPRESENT = "USERPRESENT";

    // USERLEFT <certHash>\n
    //   Sent on Mumble server disconnect.
    inline constexpr const char* CMD_USERLEFT    = "USERLEFT";

    // GETCONFIG <certHash>\n
    //   Request full server config blob.
    inline constexpr const char* CMD_GETCONFIG   = "GETCONFIG";

    // GETPOS <certHash>\n
    //   Request position snapshot for this linked player.
    inline constexpr const char* CMD_GETPOS      = "GETPOS";

    // HEARTBEAT\n
    //   Keep-alive; resets connection timeout.
    inline constexpr const char* CMD_HEARTBEAT   = "HEARTBEAT";

    // ── Responses: mod → Plugin ─────────────────────────────────────────
    // USERPRESENT responses:
    inline constexpr const char* RSP_LINKED      = "LINKED";  // LINKED <steamId64>\n
    inline constexpr const char* RSP_WAIT        = "WAIT";    // WAIT\n — retry in 2 s

    // USERLEFT response:
    inline constexpr const char* RSP_OK          = "OK";      // OK\n

    // GETPOS response lines:
    inline constexpr const char* RSP_APOS        = "APOS";    // APOS <x> <y> <z>\n
    inline constexpr const char* RSP_CPOS        = "CPOS";    // CPOS <x> <y> <z>\n
    inline constexpr const char* RSP_DIR         = "DIR";     // DIR  <x> <y> <z>\n
    inline constexpr const char* RSP_UP          = "UP";      // UP   <x> <y> <z>\n
    inline constexpr const char* RSP_STATE       = "STATE";   // STATE <alive:0/1> <groupId> <growth> <isAdminFreeCam:0/1>\n
    // isAdminFreeCam appended as a 4th trailing field. Backward
    // compatible: a plugin build predating this field simply stops parsing
    // after growth (sscanf_s does not choke on trailing unparsed text).
    inline constexpr const char* RSP_OFFLINE     = "OFFLINE"; // OFFLINE\n — no pawn / not linked
    inline constexpr const char* RSP_END         = "END";     // END\n — terminates multi-line response

    // HEARTBEAT response:
    inline constexpr const char* RSP_PONG        = "PONG";    // PONG\n

    // ── Protocol constants ────────────────────────────────────────────────────
    inline constexpr uint16_t    DEFAULT_PORT    = 27020;
    inline constexpr int         MAX_LINE_BYTES  = 4096;  // maximum bytes in one command line
    inline constexpr const char* LINE_END        = "\n";

    // USERPRESENT <certHash>[ <mumbleUsername>]\n
    //   Sent immediately after Mumble server synchronize.
    //   certHash        = Mumble certificate hash from getUserHash().
    //   mumbleUsername  = OPTIONAL, current Mumble display name (may contain
    //                     spaces — takes the rest of the line). Used only as
    //                     a linking fallback: if the server-side game connection
    //                     has no usable IP, a display name equal to the
    //                     player's SteamID64 completes the link. Safe to omit
    //                     (older clients) — falls back to IP-only/pending.
    inline constexpr const char* CMD_USERPRESENT = "USERPRESENT";

} // namespace ETUM::proto
