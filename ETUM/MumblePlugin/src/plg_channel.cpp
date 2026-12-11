// ============================================================
// [ETUMMOD] FILE: plg_channel.cpp
// BINARY: plugin_isle_positional.dll
// PURPOSE: Channel routing implementation — moves local Mumble user to the
//          correct channel based on live game state.
//
// Notes:
//   Channel routing state machine (extended by
//   / Bug 9):
//             hasValidPawn=false           → no change
//             isAIControlled              → never route
//             isSpectating                → global_channel
//             isAdminFreeCam              → global_channel (Bug 9 — admin
//                                            free-cam pawns are invisible/
//                                            untargetable; bypass normal
//                                            alive/dead/group logic entirely)
//             isAlive && groupId==0       → alive_channel
//             isAlive && groupId!=0       → group_channel_prefix + groupId
//             !isAlive && !isSpectating   → dead_channel
//   Mumble API calls: getActiveServerConnection, getLocalUserID,
//   findChannelByName, requestUserMove. All require the connection
//   to be synchronized (called from our background thread, not audio thread).
//   If routing causes issues with the Mumble API returning
//   MUMBLE_EC_CONNECTION_NOT_FOUND, verify the connection handle
//   is set from mumble_onServerSynchronized before routing starts.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <thread>
#include <string>

// Mumble plugin API — must define typedef before including so types match
#define MUMBLE_PLUGIN_NO_DEFAULT_FUNCTION_DEFINITIONS
#include "../include/MumblePlugin.h"

#include "plg_channel.h"
#include "plg_config.h"
#include "plg_logger.h"

namespace plg {

// ── Global instance ─────────────────────────────────────────────────────────────
ChannelRouter g_channelRouter;

// ── Public API ──────────────────────────────────────────────────────────────────

void ChannelRouter::start(MumbleAPI_v_1_2_x* api, mumble_plugin_id_t callerID)
{
    if (m_running.load(std::memory_order_relaxed)) return;

    m_api      = api;
    m_pluginId = callerID;

    // Read routing interval from config
    float intervalSec = 2.0f;
    {
        std::lock_guard<std::mutex> lk(g_configMtx);
        intervalSec = g_plgConfig.routingIntervalSec;
    }

    m_running.store(true, std::memory_order_release);
    m_thread = std::thread(&ChannelRouter::threadFunc, this, intervalSec);
    PLG_LOG_BASIC("ChannelRouter started (interval=%.1fs)", intervalSec);
}

void ChannelRouter::stop()
{
    if (!m_running.exchange(false)) return;
    m_immediate.store(true); // wake the sleep
    if (m_thread.joinable()) m_thread.join();
    m_lastChannel.clear();
    m_lastGroupId = -99;
    PLG_LOG_BASIC("ChannelRouter stopped");
}

void ChannelRouter::updateGameState(const GameState& gs)
{
    bool justGotPawn  = false;
    bool groupChanged = false;
    {
        std::lock_guard<std::mutex> lk(m_stateMtx);
        justGotPawn  = gs.hasValidPawn && !m_state.hasValidPawn;
        groupChanged = (gs.groupId != m_state.groupId) && m_state.hasValidPawn;
        m_state = gs;
    }
    // Fires on the very first hasValidPawn=false -> true transition
    // (fresh connect/spawn), which previously waited for the next periodic
    // routing_interval_sec tick (up to a few seconds of "wrong/default
    // channel" on join). GroupId changes were already immediate; this closes
    // the gap for the join-time transition specifically.
    if (justGotPawn) {
        PLG_LOG_DIAG("Pawn became valid -> triggering immediate reroute (join)");
        triggerImmediate();
    }
    else if (groupChanged) {
        PLG_LOG_DIAG("GroupId changed -> triggering immediate reroute");
        triggerImmediate();
    }
}

void ChannelRouter::setConnection(mumble_connection_t conn)
{
    m_conn = conn;
    PLG_LOG_DIAG("ChannelRouter: connection set to %d", (int)conn);
}

void ChannelRouter::triggerImmediate()
{
    m_immediate.store(true, std::memory_order_release);
}

// ── Internal helpers ─────────────────────────────────────────────────────────────

int32_t ChannelRouter::findChannelId(const char* name)
{
    if (!m_api || !name || !name[0]) return -1;
    if (m_conn < 0) return -1;

    mumble_channelid_t chanId = 0;
    auto ec = m_api->findChannelByName(m_pluginId, m_conn, name, &chanId);
    if (ec != MUMBLE_EC_OK) {
        PLG_LOG_DIAG("findChannelByName('%s') → error %d", name, (int)ec);
        return -1;
    }
    return (int32_t)chanId;
}

void ChannelRouter::evaluateAndRoute()
{
    if (!m_api || m_conn < 0) return;

    // Snapshot state under lock
    GameState gs;
    {
        std::lock_guard<std::mutex> lk(m_stateMtx);
        gs = m_state;
    }

    // No pawn yet — don't change channel
    if (!gs.hasValidPawn) return;

    // AI check — should never happen in plugin context but guard anyway
    if (gs.isAIControlled) return;

    // Determine target channel name
    char targetName[256] = {};
    {
        std::lock_guard<std::mutex> lk(g_configMtx);

        if (!g_plgConfig.channelRouting) return;

        if (gs.isSpectating) {
            strncpy_s(targetName, g_plgConfig.globalChannel, sizeof(targetName) - 1);
        }
        else if (gs.isAdminFreeCam) {
            // Admin free-cam pawns are invisible/untargetable to
            // other players — having their voice appear to come from a
            // specific 3D point for others to "hear a ghost from" isn't
            // wanted. Route to the same global bucket used for spectators,
            // bypassing the normal alive/dead/group logic entirely.
            strncpy_s(targetName, g_plgConfig.globalChannel, sizeof(targetName) - 1);
        }
        else if (!gs.isAlive) {
            strncpy_s(targetName, g_plgConfig.deadChannel, sizeof(targetName) - 1);
        }
        else if (gs.groupId != 0 && gs.wantsGroupChannel) {
            // The
            // companion app's join/leave button now exists and sets this
            // via mod_group_channel_prefs.h, delivered here over the SAME
            // STATE line — see plg_positional.cpp. Group channels are
            // still never auto-routed into; a grouped-alive player who
            // hasn't asked still falls through to plain alive below,
            // exactly like solo. groupChannelPrefix + numeric groupId,
            // matching mod_ice_group_channels.cpp's own naming exactly —
            // confirmed against a live server this session (previously
            // this formatting had a real bug — see git history/session
            // notes — now fixed and unchanged since).
            _snprintf_s(targetName, sizeof(targetName) - 1, _TRUNCATE,
                "%s%d", g_plgConfig.groupChannelPrefix, gs.groupId);
        }
        else {
            strncpy_s(targetName, g_plgConfig.aliveChannel, sizeof(targetName) - 1);
        }
    }

    // ============================================================
    // plg_channel.cpp — REPLACE the tail of evaluateAndRoute() (from
    // "Already in this channel?" onward) with this instrumented version
    // ============================================================

        // [Diag] Log state BEFORE any decision — this alone tells you whether
        // evaluateAndRoute is even being called with sane values.
    PLG_LOG_DIAG("[RouteEval] conn=%d target='%s' lastChannel='%s' "
        "alive=%d spec=%d adminFreeCam=%d groupId=%d wantsGroupChannel=%d",
        (int)m_conn, targetName, m_lastChannel.c_str(),
        (int)gs.isAlive, (int)gs.isSpectating,
        (int)gs.isAdminFreeCam, gs.groupId,
        (int)gs.wantsGroupChannel);

    // Already in this channel?
    if (m_lastChannel == targetName) {
        PLG_LOG_DIAG("[RouteEval] Skipping — m_lastChannel already == '%s' "
            "(if the player is NOT actually in this channel, this "
            "cached value is stale — see logCurrentChannelOfLocalUser below)",
            targetName);
        // [Diag] Even on the "skip" path, verify reality once so a stale
        // m_lastChannel (e.g. after a Mumble-side reconnect) is visible.
        logCurrentChannelOfLocalUser("skip-path verification");
        return;
    }

    // Find channel ID
    int32_t chanId = findChannelId(targetName);
    if (chanId < 0) {
        PLG_LOG_WARN("[RouteEval] Channel '%s' not found on Mumble server — "
            "dumping known channels", targetName);
        dumpAllChannels();
        return;
    }
    PLG_LOG_DIAG("[RouteEval] Resolved '%s' -> channelId=%d", targetName, chanId);

    // Get local user ID
    mumble_userid_t localUser = 0;
    auto ec = m_api->getLocalUserID(m_pluginId, m_conn, &localUser);
    if (ec != MUMBLE_EC_OK) {
        PLG_LOG_WARN("[RouteEval] getLocalUserID failed: %d (%s)",
            (int)ec, mumble_errorMessage((int16_t)ec));
        return;
    }
    PLG_LOG_DIAG("[RouteEval] localUserId=%u", (unsigned)localUser);

    // [Diag] Log where the user IS before we try to move them.
    logCurrentChannelOfLocalUser("pre-move");

    std::string pw = resolvePasswordFor(targetName);
    const char* pwArg = pw.empty() ? nullptr : pw.c_str();
    PLG_LOG_DIAG("[RouteEval] Using password: %s", pw.empty() ? "(none)" : "(set, not logged)");

    // Move user
    ec = m_api->requestUserMove(m_pluginId, m_conn, localUser,
        (mumble_channelid_t)chanId, pwArg);

    // [Diag] ALWAYS log the readable error string, not just the int.
    PLG_LOG_BASIC("[RouteEval] requestUserMove('%s' id=%d) -> %d (%s)",
        targetName, chanId, (int)ec, mumble_errorMessage((int16_t)ec));

    if (ec == MUMBLE_EC_OK) {
        m_lastChannel = targetName;
    }
    else {
        PLG_LOG_WARN("[RouteEval] requestUserMove FAILED — NOT updating m_lastChannel, "
            "will retry next tick. Common causes: ACL denies entry to this "
            "channel/group for this user, channel requires a different/missing "
            "password, or connection not fully synchronized yet.");
        return;
    }

    // [Diag] THE KEY CHECK: verify the move actually took effect. A Mumble
    // server can return MUMBLE_EC_OK from requestUserMove and still not
    // move the user if e.g. an ACL evaluates deny after acceptance, or if
    // there's a race with the connection state. Poll a couple times.
    for (int attempt = 0; attempt < 3; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        mumble_channelid_t actualChan = -1;
        auto ec2 = m_api->getChannelOfUser(m_pluginId, m_conn, localUser, &actualChan);
        if (ec2 != MUMBLE_EC_OK) {
            PLG_LOG_WARN("[RouteEval] post-move getChannelOfUser failed: %d (%s) [attempt %d]",
                (int)ec2, mumble_errorMessage((int16_t)ec2), attempt + 1);
            continue;
        }
        if (actualChan == (mumble_channelid_t)chanId) {
            PLG_LOG_BASIC("[RouteEval] VERIFIED — user is now in channel id=%d ('%s')",
                (int)actualChan, targetName);
            break;
        }
        else {
            PLG_LOG_WARN("[RouteEval] MISMATCH [attempt %d] — requestUserMove returned OK "
                "but getChannelOfUser reports channelId=%d, expected %d. "
                "This means the move was silently reverted (ACL?) or the "
                "channel ID resolved to the wrong channel.",
                attempt + 1, (int)actualChan, chanId);
        }
    }
}

// [Diag] New helper — dumps every channel Mumble currently knows about.
void ChannelRouter::dumpAllChannels()
{
    if (!m_api || m_conn < 0) return;

    mumble_channelid_t* channels = nullptr;
    size_t channelCount = 0;
    auto ec = m_api->getAllChannels(m_pluginId, m_conn, &channels, &channelCount);
    if (ec != MUMBLE_EC_OK) {
        PLG_LOG_WARN("[dumpAllChannels] getAllChannels failed: %d (%s)",
            (int)ec, mumble_errorMessage((int16_t)ec));
        return;
    }

    PLG_LOG_WARN("[dumpAllChannels] Server reports %zu channels:", channelCount);
    for (size_t i = 0; i < channelCount; ++i) {
        const char* name = nullptr;
        auto ecName = m_api->getChannelName(m_pluginId, m_conn, channels[i], &name);
        if (ecName == MUMBLE_EC_OK && name) {
            PLG_LOG_WARN("[dumpAllChannels]   id=%d name='%s'", (int)channels[i], name);
            if (m_api->freeMemory) m_api->freeMemory(m_pluginId, name);
        }
        else {
            PLG_LOG_WARN("[dumpAllChannels]   id=%d (name lookup failed: %d)",
                (int)channels[i], (int)ecName);
        }
    }
    if (m_api->freeMemory && channels) m_api->freeMemory(m_pluginId, channels);
}

// [Diag] New helper — logs the local user's actual current channel.
void ChannelRouter::logCurrentChannelOfLocalUser(const char* tag)
{
    if (!m_api || m_conn < 0) return;

    mumble_userid_t localUser = 0;
    if (m_api->getLocalUserID(m_pluginId, m_conn, &localUser) != MUMBLE_EC_OK) return;

    mumble_channelid_t curChan = -1;
    auto ec = m_api->getChannelOfUser(m_pluginId, m_conn, localUser, &curChan);
    if (ec != MUMBLE_EC_OK) {
        PLG_LOG_DIAG("[%s] getChannelOfUser failed: %d (%s)",
            tag, (int)ec, mumble_errorMessage((int16_t)ec));
        return;
    }

    const char* name = nullptr;
    m_api->getChannelName(m_pluginId, m_conn, curChan, &name);
    PLG_LOG_DIAG("[%s] Local user currently in channelId=%d name='%s'",
        tag, (int)curChan, name ? name : "(unknown)");
    if (name && m_api->freeMemory) m_api->freeMemory(m_pluginId, name);
}

std::string ChannelRouter::resolvePasswordFor(const char* targetName)
{
    if (!targetName || !targetName[0]) return {};

    std::lock_guard<std::mutex> lk(g_configMtx);

    // Per-channel overrides first — exact match for alive/dead/global,
    // prefix match for the dynamically-named group channels.
    if (strcmp(targetName, g_plgConfig.aliveChannel) == 0 &&
        g_plgConfig.aliveChannelPassword[0])
        return g_plgConfig.aliveChannelPassword;

    if (strcmp(targetName, g_plgConfig.deadChannel) == 0 &&
        g_plgConfig.deadChannelPassword[0])
        return g_plgConfig.deadChannelPassword;

    if (strcmp(targetName, g_plgConfig.globalChannel) == 0 &&
        g_plgConfig.globalChannelPassword[0])
        return g_plgConfig.globalChannelPassword;

    size_t prefixLen = strlen(g_plgConfig.groupChannelPrefix);
    if (prefixLen > 0 && strncmp(targetName, g_plgConfig.groupChannelPrefix, prefixLen) == 0 &&
        g_plgConfig.groupChannelPassword[0])
        return g_plgConfig.groupChannelPassword;

    // Fall back to the shared password applied to every managed channel.
    if (g_plgConfig.channelPassword[0])
        return g_plgConfig.channelPassword;

    return {};
}

void ChannelRouter::threadFunc(float intervalSec)
{
    using Clock = std::chrono::steady_clock;
    using Ms    = std::chrono::milliseconds;

    long long intervalMs = (long long)(intervalSec * 1000.0f);
    if (intervalMs < 500)  intervalMs = 500;
    if (intervalMs > 10000) intervalMs = 10000;

    while (m_running.load(std::memory_order_relaxed))
    {
        // Sleep in 100ms chunks so we can respond to triggerImmediate()
        long long slept = 0;
        while (slept < intervalMs && m_running.load(std::memory_order_relaxed))
        {
            if (m_immediate.exchange(false, std::memory_order_acq_rel)) break;
            std::this_thread::sleep_for(Ms(100));
            slept += 100;
        }

        if (!m_running.load(std::memory_order_relaxed)) break;

        __try {
            evaluateAndRoute();
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            PLG_LOG_WARN("SEH in ChannelRouter::evaluateAndRoute");
        }
    }
}

// ── Free helper ───────────────────────────────────────────────────────────────────
void ChannelRouter_UpdateState(const GameState& gs)
{
    g_channelRouter.updateGameState(gs);
}

} // namespace plg
