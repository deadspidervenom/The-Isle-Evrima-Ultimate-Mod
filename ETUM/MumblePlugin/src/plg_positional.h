#pragma once
// ============================================================
// [ETUMMOD] FILE: plg_positional.h
// BINARY: plugin_isle_positional.dll
// PURPOSE: Position cache for Mumble positional audio.
//          Receives GETPOS data from the TCP poll thread and exposes it
//          to mumble_fetchPositionalData (called from Mumble's audio thread).
//
// Notes:
//   Two-thread model:
//             Write: TCP poll thread (plg_tcp_client.cpp) calls UpdateFromGetPosResponse()
//             Read:  Mumble audio thread calls FillMumbleVectors() from mumble_fetchPositionalData
//   Guarded by a single std::mutex.
//   GETPOS response format:
//             APOS <x> <y> <z>\n   — avatar position (pawn), Mumble metres
//             CPOS <x> <y> <z>\n   — camera position, Mumble metres
//             DIR  <x> <y> <z>\n   — forward unit vector
//             UP   <x> <y> <z>\n   — up unit vector
//             STATE <alive> <groupId> <growth>\n
//             END\n
//   OFFLINE\nEND\n when no valid pawn.
//   avatarDir == cameraDir == camera forward (same orientation for both).
//   avatarAxis == cameraAxis == world up (0,1,0 in Mumble space).
//   Context string: "evrima:<server_ip>:<game_port>" — static, set from GETCONFIG.
//   Identity string: SteamId64 — static, set from GETCONFIG when linked.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <mutex>
#include <cstring>

#include "plg_channel.h"   // for GameState

namespace plg {

// ── PositionCache — written by TCP thread, read by Mumble audio thread ────────
struct PositionCache {
    float avatarPos[3]   = {};  // pawn world position (metres, Mumble space)
    float avatarDir[3]   = {};  // camera forward (same as cameraDir)
    float avatarAxis[3]  = { 0.0f, 1.0f, 0.0f }; // world up

    float cameraPos[3]   = {};  // camera world position (metres, Mumble space)
    float cameraDir[3]   = {};  // camera forward
    float cameraAxis[3]  = { 0.0f, 1.0f, 0.0f }; // world up

    bool  valid          = false;  // false until first successful GETPOS

    // Game state fields (mirrors shared_types.h ETUMPlayerState)
    bool    isAlive      = false;
    bool    isSpectating = false;
    //
    bool    isAdminFreeCam = false;
    int32_t groupId      = 0;
    float   growth       = 0.0f;
    // Whether the player has asked
    // (companion app's join/leave button) to be routed into their group's
    // Mumble channel. See mod_group_channel_prefs.h (mod side) and
    // ChannelRouter's evaluateAndRoute (this reaches it via GameState).
    bool    wantsGroupChannel = false;
};

// ── PositionalSystem ──────────────────────────────────────────────────────────
// Thread-safe cache + helpers for the Mumble positional audio pipeline.
class PositionalSystem {
public:
    PositionalSystem() = default;

    // Called by TCP poll thread with a complete GETPOS multi-line response.
    // `response` is the entire block of lines from APOS to STATE (not including END).
    void updateFromGetPosResponse(const char* response, size_t len);

    // Called by Mumble's audio thread inside mumble_fetchPositionalData.
    // Fills all six Mumble PA vectors. Returns false if cache is not valid.
    bool fillMumbleVectors(float* avatarPos, float* avatarDir, float* avatarAxis,
                           float* cameraPos, float* cameraDir, float* cameraAxis);

    // Mark cache invalid (called on TCP disconnect or OFFLINE response).
    void invalidate();

    // Returns the latest GameState (for channel router).
    GameState getGameState() const;

    bool isValid() const;

private:
    mutable std::mutex m_mtx;
    PositionCache      m_cache;

    // Parse a single "APOS x y z" type line into a float[3].
    // Returns true on success.
    static bool parseLine(const char* keyword, const char* line,
                          float* out0, float* out1, float* out2);
};

// ── Global instance ────────────────────────────────────────────────────────────
extern PositionalSystem g_positional;

// ── Context / identity strings ─────────────────────────────────────────────────
// Set once from GETCONFIG response. Returned as static pointers to
// mumble_fetchPositionalData (Mumble does NOT free these).
extern char g_contextStr[256];    // "evrima:<ip>:<port>"
extern char g_identityStr[32];    // SteamId64 string

// Update context/identity from GETCONFIG-parsed values.
void SetContextFromConfig(const char* contextStr, const char* steamId64);

} // namespace plg
