// ============================================================
// [ETUMMOD] FILE: plg_positional.cpp
// BINARY: plugin_isle_positional.dll
// PURPOSE: Position cache + GETPOS response parser for Mumble PA vectors.
//
// Notes:
//   GETPOS response lines:
//             APOS <x> <y> <z>
//             CPOS <x> <y> <z>
//             DIR  <x> <y> <z>
//             UP   <x> <y> <z>
//             STATE <alive:0/1> <groupId> <growth> <isAdminFreeCam:0/1> <wantsGroupChannel:0/1>
//   Single OFFLINE line means no valid pawn — cache becomes invalid.
//   mumble_fetchPositionalData is called from Mumble's audio thread.
//   Only memcpy is done there — all parsing happens in the TCP thread.
//   avatarDir == cameraDir (same forward vector for avatar and listener).
//   avatarAxis == cameraAxis == (0,1,0) for Mumble Y-up (no roll on dinos).
//   After parsing STATE, call ChannelRouter_UpdateState so group routing
//   is evaluated on the next routing timer tick.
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
#include <cstdlib>
#include <cmath>

#include "plg_positional.h"
#include "plg_channel.h"
#include "plg_logger.h"

namespace plg {

// ── Global instances ─────────────────────────────────────────────────────────────
PositionalSystem g_positional;
char             g_contextStr[256]  = "evrima:127.0.0.1:7778";
char             g_identityStr[32]  = "";

// ── SetContextFromConfig ──────────────────────────────────────────────────────────
void SetContextFromConfig(const char* contextStr, const char* steamId64)
{
    if (contextStr && contextStr[0])
        strncpy_s(g_contextStr, contextStr, sizeof(g_contextStr) - 1);
    if (steamId64 && steamId64[0])
        strncpy_s(g_identityStr, steamId64, sizeof(g_identityStr) - 1);
    PLG_LOG_DIAG("Context: '%s'  Identity: '%s'", g_contextStr, g_identityStr);
}

// ── PositionalSystem ──────────────────────────────────────────────────────────────

// static
bool PositionalSystem::parseLine(const char* keyword, const char* line,
                                  float* out0, float* out1, float* out2)
{
    // Expect "<KEYWORD> f0 f1 f2\n"
    size_t kwLen = strlen(keyword);
    if (strncmp(line, keyword, kwLen) != 0) return false;
    const char* p = line + kwLen;
    while (*p == ' ' || *p == '\t') ++p;

    char* e = nullptr;
    *out0 = strtof(p, &e); if (e == p) return false; p = e;
    *out1 = strtof(p, &e); if (e == p) return false; p = e;
    *out2 = strtof(p, &e);
    return true;
}

void PositionalSystem::updateFromGetPosResponse(const char* response, size_t /*len*/)
{
    if (!response || !response[0]) {
        invalidate();
        return;
    }

    // If first non-whitespace line is OFFLINE, invalidate
    if (strncmp(response, "OFFLINE", 7) == 0) {
        invalidate();
        return;
    }

    PositionCache newCache = {};
    newCache.avatarAxis[1] = 1.0f;  // world up Y=1 in Mumble space
    newCache.cameraAxis[1] = 1.0f;
    bool gotAPos = false, gotCPos = false, gotDir = false;

    // Iterate lines
    const char* p = response;
    while (*p)
    {
        // Find end of line
        const char* nl = p;
        while (*nl && *nl != '\n') ++nl;
        // nl points to '\n' or end

        size_t lineLen = (size_t)(nl - p);
        if (lineLen > 0 && lineLen < 256)
        {
            char lineBuf[256] = {};
            memcpy(lineBuf, p, lineLen);
            // Strip trailing \r
            if (lineLen > 0 && lineBuf[lineLen - 1] == '\r')
                lineBuf[lineLen - 1] = '\0';

            float a, b, c;
            if (!gotAPos && parseLine("APOS", lineBuf, &a, &b, &c)) {
                newCache.avatarPos[0] = a;
                newCache.avatarPos[1] = b;
                newCache.avatarPos[2] = c;
                gotAPos = true;
            }
            else if (!gotCPos && parseLine("CPOS", lineBuf, &a, &b, &c)) {
                newCache.cameraPos[0] = a;
                newCache.cameraPos[1] = b;
                newCache.cameraPos[2] = c;
                gotCPos = true;
            }
            else if (!gotDir && parseLine("DIR", lineBuf, &a, &b, &c)) {
                // avatarDir == cameraDir == camera forward
                newCache.avatarDir[0] = newCache.cameraDir[0] = a;
                newCache.avatarDir[1] = newCache.cameraDir[1] = b;
                newCache.avatarDir[2] = newCache.cameraDir[2] = c;
                gotDir = true;
            }
            else if (parseLine("UP", lineBuf, &a, &b, &c)) {
                // avatarAxis == cameraAxis == world up
                newCache.avatarAxis[0] = newCache.cameraAxis[0] = a;
                newCache.avatarAxis[1] = newCache.cameraAxis[1] = b;
                newCache.avatarAxis[2] = newCache.cameraAxis[2] = c;
            }
            else if (strncmp(lineBuf, "STATE", 5) == 0) {
                // STATE <alive:0/1> <groupId> <growth> <isAdminFreeCam:0/1> <wantsGroupChannel:0/1>
                // 4th and 5th fields were added after
                // the original 3 — sscanf_s simply won't populate a field
                // an older server build never sends, so this stays
                // backward compatible either direction.
                const char* sp = lineBuf + 5;
                while (*sp == ' ') ++sp;
                int alive = 0, gid = 0, adminFreeCam = 0, wantsGroup = 0;
                float gw = 0.0f;
                int n = sscanf_s(sp, "%d %d %f %d %d", &alive, &gid, &gw, &adminFreeCam, &wantsGroup);
                if (n >= 1) newCache.isAlive     = (alive != 0);
                if (n >= 2) newCache.groupId      = gid;
                if (n >= 3) newCache.growth        = gw;
                if (n >= 4) newCache.isAdminFreeCam = (adminFreeCam != 0);
                if (n >= 5) newCache.wantsGroupChannel = (wantsGroup != 0);
                newCache.isSpectating = (!newCache.isAlive && gid == 0); // approximate
            }
        }

        if (*nl == '\0') break;
        p = nl + 1;
    }

    // Mark valid only if we got at least avatar position and direction
    if (gotAPos && gotDir) {
        newCache.valid = true;
        if (!gotCPos) {
            // Camera fallback: use avatar position
            memcpy(newCache.cameraPos, newCache.avatarPos, sizeof(newCache.cameraPos));
        }
    }

    // Write atomically under lock
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_cache = newCache;
    }

    // If newly valid, update channel router with game state
    if (newCache.valid) {
        GameState gs;
        gs.hasValidPawn   = true;
        gs.isAIControlled = false;
        gs.isAlive        = newCache.isAlive;
        gs.isSpectating   = newCache.isSpectating;
        gs.isAdminFreeCam = newCache.isAdminFreeCam;
        gs.groupId        = newCache.groupId;
        gs.growth         = newCache.growth;
        gs.wantsGroupChannel = newCache.wantsGroupChannel;
        ChannelRouter_UpdateState(gs);

        PLG_LOG_EXCESSIVE("Pos updated: APOS(%.2f,%.2f,%.2f) alive=%d grp=%d",
                          newCache.avatarPos[0], newCache.avatarPos[1], newCache.avatarPos[2],
                          (int)newCache.isAlive, newCache.groupId);
    }
}

bool PositionalSystem::fillMumbleVectors(float* avatarPos, float* avatarDir, float* avatarAxis,
                                          float* cameraPos, float* cameraDir, float* cameraAxis)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    if (!m_cache.valid) return false;

    memcpy(avatarPos,  m_cache.avatarPos,  sizeof(float) * 3);
    memcpy(avatarDir,  m_cache.avatarDir,  sizeof(float) * 3);
    memcpy(avatarAxis, m_cache.avatarAxis, sizeof(float) * 3);
    memcpy(cameraPos,  m_cache.cameraPos,  sizeof(float) * 3);
    memcpy(cameraDir,  m_cache.cameraDir,  sizeof(float) * 3);
    memcpy(cameraAxis, m_cache.cameraAxis, sizeof(float) * 3);
    return true;
}

void PositionalSystem::invalidate()
{
    std::lock_guard<std::mutex> lk(m_mtx);
    m_cache.valid = false;

    // Notify channel router of invalid pawn state
    GameState gs;  // all defaults: hasValidPawn=false
    ChannelRouter_UpdateState(gs);
}

GameState PositionalSystem::getGameState() const
{
    std::lock_guard<std::mutex> lk(m_mtx);
    GameState gs;
    if (m_cache.valid) {
        gs.hasValidPawn   = true;
        gs.isAIControlled = false;
        gs.isAlive        = m_cache.isAlive;
        gs.isSpectating   = m_cache.isSpectating;
        gs.isAdminFreeCam = m_cache.isAdminFreeCam;
        gs.groupId        = m_cache.groupId;
        gs.growth         = m_cache.growth;
    }
    return gs;
}

bool PositionalSystem::isValid() const
{
    std::lock_guard<std::mutex> lk(m_mtx);
    return m_cache.valid;
}

} // namespace plg
