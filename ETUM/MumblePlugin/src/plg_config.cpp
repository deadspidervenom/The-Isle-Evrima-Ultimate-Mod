// ============================================================
// [ETUMMOD] FILE: plg_config.cpp
// BINARY: plugin_isle_positional.dll
// PURPOSE: GETCONFIG JSON parser and global PlgConfig instance.
//          NO plugin_config.ini — all config is either hardcoded or server-delivered.
//
// Notes:
//   There is deliberately no file I/O here. Server host and port are
//   compile-time constants (PLG_SERVER_HOST_DEFAULT / PLG_TCP_PORT_DEFAULT).
//   Everything else comes from the GETCONFIG JSON blob.
//
//   GETCONFIG JSON format:
//   {"linked":true,"steam_id":"76561...",
//            "pa_min_dist":5.0,"pa_max_dist":500.0,"pa_bloom":0.5,
//            "alive_channel":"EVRIMA Alive","dead_channel":"EVRIMA Dead",
//            "global_channel":"EVRIMA Global","group_channel_prefix":"EVRIMA Group-",
//            "channel_routing":true,"routing_interval_sec":2.0,
//            "context":"evrima:203.0.113.42:7778",
//            "getpos_poll_ms":50.0,"debug_level":0}
//
//   Parser is hand-written (no external JSON library). Parses only the keys
//   documented above. Unknown keys are silently ignored. Malformed input
//   leaves the corresponding field at its prior value.
// ============================================================

#include "plg_config.h"
#include "plg_logger.h"
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <algorithm>

namespace plg {

// ── Globals ───────────────────────────────────────────────────────────────────
PlgConfig  g_plgConfig{};
std::mutex g_configMtx;

// ── Minimal JSON helpers ──────────────────────────────────────────────────────

// Skip whitespace
static const char* skipWs(const char* p)
{
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    return p;
}

// Find the value of a string key in a flat JSON object.
// Returns pointer to first char of value (after ": "), or nullptr.
static const char* findKey(const char* json, const char* key)
{
    // Pattern: "key":
    char needle[128];
    _snprintf_s(needle, sizeof(needle), _TRUNCATE, "\"%s\":", key);
    const char* found = strstr(json, needle);
    if (!found) return nullptr;
    return found + strlen(needle);
}

// Parse a JSON double from p. Advances p past the number.
static double parseDouble(const char* p, const char** endOut)
{
    char* e = nullptr;
    double v = strtod(p, &e);
    if (endOut) *endOut = e;
    return v;
}

// Parse a JSON boolean ("true" or "false"). Returns def on failure.
static bool parseBool(const char* p)
{
    p = skipWs(p);
    if (strncmp(p, "true", 4) == 0)  return true;
    if (strncmp(p, "false", 5) == 0) return false;
    return false;
}

// Copy JSON string value (between quotes) into dest[destLen].
// Returns true on success.
static bool parseString(const char* p, char* dest, int destLen)
{
    p = skipWs(p);
    if (*p != '"') return false;
    ++p;
    int i = 0;
    while (*p && *p != '"' && i < destLen - 1)
    {
        if (*p == '\\') { ++p; } // simple escape skip
        dest[i++] = *p++;
    }
    dest[i] = '\0';
    return true;
}

// ── Public: ParseGetConfigJson ─────────────────────────────────────────────────

bool ParseGetConfigJson(const char* json, size_t /*len*/)
{
    if (!json || !json[0]) return false;

    std::lock_guard<std::mutex> lk(g_configMtx);

    const char* v;

    // linked
    v = findKey(json, "linked");
    if (v) g_plgConfig.isLinked = parseBool(v);

    // steam_id
    v = findKey(json, "steam_id");
    if (v) parseString(v, g_plgConfig.steamId64, sizeof(g_plgConfig.steamId64));

    // pa_min_dist
    v = findKey(json, "pa_min_dist");
    if (v) g_plgConfig.paMinDist = (float)parseDouble(skipWs(v), nullptr);

    // pa_max_dist
    v = findKey(json, "pa_max_dist");
    if (v) g_plgConfig.paMaxDist = (float)parseDouble(skipWs(v), nullptr);

    // pa_bloom
    v = findKey(json, "pa_bloom");
    if (v) g_plgConfig.paBloom = (float)parseDouble(skipWs(v), nullptr);

    // alive_channel
    v = findKey(json, "alive_channel");
    if (v) parseString(v, g_plgConfig.aliveChannel, sizeof(g_plgConfig.aliveChannel));

    // dead_channel
    v = findKey(json, "dead_channel");
    if (v) parseString(v, g_plgConfig.deadChannel, sizeof(g_plgConfig.deadChannel));

    // global_channel
    v = findKey(json, "global_channel");
    if (v) parseString(v, g_plgConfig.globalChannel, sizeof(g_plgConfig.globalChannel));

    // group_channel_prefix
    v = findKey(json, "group_channel_prefix");
    if (v) parseString(v, g_plgConfig.groupChannelPrefix, sizeof(g_plgConfig.groupChannelPrefix));

    // Channel passwords — parsed like any other string field, but
    // NEVER included in the diagnostic log line below (see the PLG_LOG_DIAG
    // call at the end of this function, which deliberately omits them).
    v = findKey(json, "channel_password");
    if (v) parseString(v, g_plgConfig.channelPassword, sizeof(g_plgConfig.channelPassword));

    v = findKey(json, "alive_channel_password");
    if (v) parseString(v, g_plgConfig.aliveChannelPassword, sizeof(g_plgConfig.aliveChannelPassword));

    v = findKey(json, "dead_channel_password");
    if (v) parseString(v, g_plgConfig.deadChannelPassword, sizeof(g_plgConfig.deadChannelPassword));

    v = findKey(json, "global_channel_password");
    if (v) parseString(v, g_plgConfig.globalChannelPassword, sizeof(g_plgConfig.globalChannelPassword));

    v = findKey(json, "group_channel_password");
    if (v) parseString(v, g_plgConfig.groupChannelPassword, sizeof(g_plgConfig.groupChannelPassword));

    // channel_routing
    v = findKey(json, "channel_routing");
    if (v) g_plgConfig.channelRouting = parseBool(v);

    // routing_interval_sec
    v = findKey(json, "routing_interval_sec");
    if (v) g_plgConfig.routingIntervalSec = (float)parseDouble(skipWs(v), nullptr);

    // context
    v = findKey(json, "context");
    if (v) parseString(v, g_plgConfig.contextStr, sizeof(g_plgConfig.contextStr));

    // getpos_poll_ms
    v = findKey(json, "getpos_poll_ms");
    if (v) g_plgConfig.getposPollMs = (float)parseDouble(skipWs(v), nullptr);

    // debug_level — [HARDCODED LOGGING] intentionally NOT applied to
    // plg::log any more. The plugin's actual log level is fixed at compile
    // time via PLG_HARDCODED_LOG_LEVEL (plg_config.h) and must not be
    // overridable by anything the server sends or anything in ETUM.ini —
    // this keeps the diagnostic log invisible/non-configurable to players
    // and independent of server-side settings entirely. Still parsed and
    // stored in case some other code path reads g_plgConfig.debugLevel,
    // but it no longer drives plg::log::setLevel().
    v = findKey(json, "debug_level");
    if (v)
    {
        g_plgConfig.debugLevel = (int)parseDouble(skipWs(v), nullptr);
    }

    PLG_LOG_DIAG("ParseGetConfigJson: linked=%d steam=%s context=%s minDist=%.1f maxDist=%.1f",
                 (int)g_plgConfig.isLinked,
                 g_plgConfig.steamId64,
                 g_plgConfig.contextStr,
                 g_plgConfig.paMinDist,
                 g_plgConfig.paMaxDist);

    return g_plgConfig.isLinked;
}

} // namespace plg
