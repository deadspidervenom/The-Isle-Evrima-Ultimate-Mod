#pragma once
// ============================================================
// [ETUMMOD] FILE: plg_channel.h
// BINARY: plugin_isle_positional.dll
// PURPOSE: Channel routing — moves the local Mumble user to the correct
//          channel based on game state (alive/dead/group/spectator).
//
// Notes:
//   Channel routing state machine is.
//   All channel names come from GETCONFIG (g_plgConfig). Never hardcode.
//   requestUserMove requires: callerID, active connection, local userID,
//   target channelID found via findChannelByName(), and an optional
//   per-channel password (see resolvePasswordFor / Bug 7). A null/empty
//   password is passed when the channel isn't password-protected.
//   Routing timer fires every routing_interval_sec (default 2.0s).
//   groupId change AND the hasValidPawn=false->true join transition
//   both trigger an immediate re-route without waiting for the timer.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <atomic>
#include <thread>
#include <mutex>
#include <string>

// Forward-declare Mumble API types (full definition in MumblePlugin.h)
struct MumbleAPI_v_1_2_x;
typedef uint32_t mumble_plugin_id_t;
typedef int32_t  mumble_connection_t;
typedef uint32_t mumble_userid_t;

namespace plg {

// ── GameState snapshot (from latest GETPOS/STATE response) ────────────────────
struct GameState {
    bool    hasValidPawn  = false;
    bool    isAIControlled = false;
    bool    isAlive        = false;
    bool    isSpectating   = false;
    // True when the player's possessed pawn is the admin free-cam
    // pawn (BP_AdminPawn_C). Deliberately distinct from isSpectating — see
    // shared_types.h's ETUMPlayerState::isAdminFreeCam comment for why.
    bool    isAdminFreeCam = false;
    int32_t groupId        = 0;
    float   growth         = 0.0f;
    // See PositionCache's own comment
    // (plg_positional.h) — same field, just the copy ChannelRouter reads.
    bool    wantsGroupChannel = false;
};

// ── ChannelRouter ─────────────────────────────────────────────────────────────
// Runs a background timer thread. On each tick (or immediate on group change),
// evaluates game state and calls Mumble API requestUserMove if the target
// channel differs from the last known channel.
class ChannelRouter {
public:
    ChannelRouter()  = default;
    ~ChannelRouter() { stop(); }

    ChannelRouter(const ChannelRouter&)            = delete;
    ChannelRouter& operator=(const ChannelRouter&) = delete;

    // Called after GETCONFIG received with routing_enabled=true.
    // api: pointer to Mumble API struct. callerID: our plugin ID.
    void start(MumbleAPI_v_1_2_x* api, mumble_plugin_id_t callerID);

    // Stop routing timer and join thread.
    void stop();

    // Called by the TCP poll thread after parsing a STATE line.
    // If groupId changed, triggers an immediate reroute.
    void updateGameState(const GameState& gs);

    // Called by mumble_onServerSynchronized when connection changes.
    void setConnection(mumble_connection_t conn);

    // Force an immediate routing evaluation regardless of timer.
    void triggerImmediate();

    bool isRunning() const { return m_running.load(std::memory_order_relaxed); }

private:
    // Evaluate which channel the local user should be in and move if needed.
    // Must be called from the router thread (not the game/audio thread).
    void evaluateAndRoute();

    // [Diag] Dumps every channel name+ID currently known to Mumble for the
// active connection. Called when findChannelId() fails to resolve the
// target channel, so a wrong/missing/mistyped channel name is obvious
// in the log instead of a bare "-1".
    void dumpAllChannels();

    // [Diag] Reads back which channel the local user is ACTUALLY in right
    // now via getChannelOfUser, and logs it. Called both immediately before
    // and ~250ms after requestUserMove, so a "succeeded" API call that
    // didn't actually move anyone (ACL silently denied, wrong userID, etc.)
    // is caught instead of trusted blindly.
    void logCurrentChannelOfLocalUser(const char* tag);

    // Resolve a channel ID by name via Mumble API.
    // Returns negative value on failure.
    int32_t findChannelId(const char* name);

    // Resolve the password to use for a given target channel name.
    // Compares targetName against the four managed channel names in
    // g_plgConfig (alive/dead/global/group-prefix match) and returns that
    // channel's configured override password, falling back to the shared
    // channel_password when no per-channel override is set. Returns an
    // empty string when no password is configured for this channel — the
    // caller passes nullptr to requestUserMove in that case, never "".
    // Caller must hold g_configMtx is NOT required — this copies out of
    // g_plgConfig under its own lock internally.
    std::string resolvePasswordFor(const char* targetName);

    void threadFunc(float intervalSec);

    MumbleAPI_v_1_2_x*  m_api       = nullptr;
    mumble_plugin_id_t  m_pluginId  = 0;
    mumble_connection_t m_conn      = -1;

    std::mutex      m_stateMtx;
    GameState       m_state;          // latest game state
    std::string     m_lastChannel;    // last channel we moved to (to avoid redundant calls)
    int32_t         m_lastGroupId     = -99; // sentinel for "not yet seen"

    std::thread       m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_immediate{false}; // set true to skip next sleep
};

// ── Global router instance ────────────────────────────────────────────────────
extern ChannelRouter g_channelRouter;

// ── State update helper (called from plg_positional.cpp) ─────────────────────
void ChannelRouter_UpdateState(const GameState& gs);

} // namespace plg
