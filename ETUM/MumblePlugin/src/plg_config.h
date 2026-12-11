#pragma once
// ============================================================
// [ETUMMOD] FILE: plg_config.h
// BINARY: plugin_isle_positional.dll
// PURPOSE: Plugin configuration struct with fully hardcoded defaults.
//
// Notes:
//   Per user request, there is NO plugin_config.ini. The server host and
//   TCP port are hardcoded at compile time via:
//               PLG_SERVER_HOST_DEFAULT  (defaults to "127.0.0.1")
//               PLG_TCP_PORT_DEFAULT     (defaults to 27020)
//   Override these at build time by defining them in the project's
//   preprocessor settings (IsleETUMmod.vcxproj PreprocessorDefinitions),
//   e.g. PLG_SERVER_HOST_DEFAULT="203.0.113.42"
//
//   All other settings are delivered by the server via GETCONFIG JSON.
//   They are stored in PlgConfig and are read-only after receipt.
//
//   PlgConfig is a plain POD-ish struct — no virtual functions.
//   It is guarded by g_configMtx when read by the TCP background thread
//   and by mumble_fetchPositionalData (called from Mumble audio thread).
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstring>
#include <cstdint>
#include <mutex>

// ── Compile-time defaults — override in vcxproj PreprocessorDefinitions ───────
#ifndef PLG_SERVER_HOST_DEFAULT
#   define PLG_SERVER_HOST_DEFAULT "0.0.0.0"
#endif
#ifndef PLG_TCP_PORT_DEFAULT
#   define PLG_TCP_PORT_DEFAULT 27020
#endif

// [Toggle] Whether to try reading the Mumble server's root channel
// description (published by version.dll's mod_ice_host_publish.cpp) for
// this session's host/port instead of the compile-time defaults above —
// see plg_host_discovery.h/.cpp. 0 = always use PLG_SERVER_HOST_DEFAULT/
// PLG_TCP_PORT_DEFAULT unchanged. 1 = try discovery on
// mumble_onServerSynchronized; falls back to the compile-time defaults
// automatically if no [isle-ETUM] block is found, it can't be decoded, or
// the API call fails — discovery is additive, never a hard requirement
// for the plugin to connect.
//
//
// Flipped from 0 to 1. With it at 0, EVERY client — external or not —
// connects to the single hardcoded PLG_SERVER_HOST_DEFAULT below
// ("<your-server-ip>"), regardless of what this server's actual
// serverExternalIp (companion.ini) is set to, and regardless of firewall
// rules on the player's end — a firewall exception is irrelevant if the
// client is dialing the wrong host in the first place. mod_ice_host_publish.cpp
// is confirmed live (its own note: observed publishing successfully
// against a real server) and plg_main.cpp already wires TryDiscover's
// result into g_plgConfig correctly — the mechanism was built and ready,
// just never switched on. This makes every client resolve the CURRENT
// serverExternalIp dynamically instead of a value baked into the plugin
// at compile time, which is also what stops this from silently going
// stale again the next time the server's public address changes. Still
// worth confirming end to end after this rebuild (per the discovery
// pipeline's own fallback behavior, a genuinely broken decode just falls
// back to the stale hardcoded default silently, which would look like
// this same bug again).
#ifndef PLG_USE_ACQUIRED_HOST
#   define PLG_USE_ACQUIRED_HOST 1
#endif

// [HARDCODED LOGGING] Plugin log level baked in at compile time. Not read
// from any file, not sent by the server, not exposed to the player in any
// way. Change this constant and rebuild plugin_isle_positional.dll to adjust.
// This intentionally has no PLG_*_DEFAULT-style override hook — the whole
// point is that it can't be discovered or changed short of decompiling.
#ifndef PLG_HARDCODED_LOG_LEVEL
#   define PLG_HARDCODED_LOG_LEVEL 0   // 0=OFF 1=BASIC 2=DIAG 3=VERBOSE 4=TRACE 5=EXCESSIVE
#endif

namespace plg {

// ── Plugin configuration ───────────────────────────────────────────────────────
struct PlgConfig
{
    // ── Server connection (hardcoded compile-time defaults; no .ini file) ─────
    char     serverHost[256]  = PLG_SERVER_HOST_DEFAULT;
    uint16_t tcpPort          = PLG_TCP_PORT_DEFAULT;

    // ── Positional audio parameters (from GETCONFIG) ──────────────────────────
    float    paMinDist        = 5.0f;
    float    paMaxDist        = 500.0f;
    float    paBloom          = 0.5f;

    // ── Channel routing (from GETCONFIG) ─────────────────────────────────────
    char     aliveChannel[128]       = "EVRIMA Alive";
    char     deadChannel[128]        = "EVRIMA Dead";
    char     globalChannel[128]      = "EVRIMA Global";
    char     groupChannelPrefix[64]  = "EVRIMA Group-";
    bool     channelRouting          = true;
    float    routingIntervalSec      = 2.0f;

    // Channel passwords (from GETCONFIG). Empty = no password for
    // that channel. channelPassword is the shared fallback applied to any
    // managed channel without its own override. NEVER logged, at any level.
    char     channelPassword[128]        = "";
    char     aliveChannelPassword[128]   = "";
    char     deadChannelPassword[128]    = "";
    char     globalChannelPassword[128]  = "";
    char     groupChannelPassword[128]   = "";

    // ── Positional data poll (from GETCONFIG) ─────────────────────────────────
    float    getposPollMs            = 50.0f;   // how often the TCP poll loop fires

    // ── Logging (from GETCONFIG) ──────────────────────────────────────────────
    int      debugLevel              = 0;       // 0 = no log file

    // ── Identity (from GETCONFIG LINKED response) ─────────────────────────────
    char     steamId64[32]           = "";
    char     contextStr[256]         = "";      // "evrima:<ip>:<port>"
    bool     isLinked                = false;

    // ── Mumble cert hash (set on mumble_onServerSynchronized) ─────────────────
    char     certHash[256]           = "";

    // ── Helpers ───────────────────────────────────────────────────────────────
    void reset()
    {
        // Keep serverHost / tcpPort — they are baked in.
        // Reset everything else to defaults.
        paMinDist       = 5.0f;
        paMaxDist       = 500.0f;
        paBloom         = 0.5f;
        channelRouting  = true;
        routingIntervalSec = 2.0f;
        getposPollMs    = 50.0f;
        debugLevel      = 0;
        isLinked        = false;
        steamId64[0]    = '\0';
        contextStr[0]   = '\0';
        certHash[0]     = '\0';
        strcpy_s(aliveChannel,      "EVRIMA Alive");
        strcpy_s(deadChannel,       "EVRIMA Dead");
        strcpy_s(globalChannel,     "EVRIMA Global");
        strcpy_s(groupChannelPrefix,"EVRIMA Group-");
        channelPassword[0]       = '\0';
        aliveChannelPassword[0]  = '\0';
        deadChannelPassword[0]   = '\0';
        globalChannelPassword[0] = '\0';
        groupChannelPassword[0]  = '\0';
    }
};

// ── Global config instance ────────────────────────────────────────────────────
extern PlgConfig    g_plgConfig;
extern std::mutex   g_configMtx;

// ── Parse a GETCONFIG JSON blob from the server ───────────────────────────────
// Called on the TCP thread when GETCONFIG response arrives (before END\n).
// Updates g_plgConfig under g_configMtx.
// Returns true when "linked":true was parsed.
bool ParseGetConfigJson(const char* json, size_t len);

} // namespace plg
