#pragma once
// ============================================================
// PURPOSE: Companion-owned admin determination.
//          Two pieces:
//            1. AdminRegistry     — parses AdminsSteamIDs directly out of
//                                   Game.ini. INDEPENDENT of SetAdminCred /
//                                   bIsAdminCred ( — that hook value is
//                                   confirmed unreliable).
//            2. AdminStatusCache  — fast in-memory steamId -> isAdmin lookup
//                                   for the companion server's
//                                   GET_SESSION_INFO handler, kept in sync
//                                   with the persisted player_data.json
//                                   field rather than
//                                   re-parsing Game.ini or re-reading a JSON
//                                   file on every companion request.
//
// Notes:
//   UE .ini array properties are natively written as REPEATED
//   `Key=Value` lines under the same section, e.g.:
//             [/Script/TheIsle.TIGameStateBase]
//             AdminsSteamIDs=76561198000000001
//             AdminsSteamIDs=76561198000000002
//   This is NOT representable by this project's existing
//   ETUM::ini::IniReader (mod_ini_reader.h), whose own loader
//   comment states duplicate keys are an upsert ("later duplicates
//   override earlier ones") — by design, for ordinary scalar
//   config keys. AdminRegistry therefore does its OWN lightweight
//   line scan rather than reusing IniReader for this one parse. A
//   single comma-separated line (AdminsSteamIDs=a,b,c) is ALSO
//   accepted defensively, since some hand-edited configs use that
//   shorthand even though it isn't the native UE array format.
//   Wiring, NOT done inside this file — see
//   mod_hooks.cpp's HookedSetAdminCred must
//   call AdminRegistry::IsAdmin(steamId) itself (silently
//   discarding the hook's own bIsAdminCred bool) and pass the
//   result into BOTH PlayerStore::onConnect() (for persistence in
//   player_data.json) AND AdminStatusCache::Set() (for the
//   companion server's fast read path) at the same call site.
//   Call AdminRegistry::Reload() periodically (companion.ini's
//   admin_list_reload_sec, default 60s) from the same heartbeat-
//   style timer pattern already used elsewhere in this project
//   (mod_heartbeat.cpp), not on every lookup.
// ============================================================
#include <string>
#include <unordered_set>
#include <unordered_map>
#include <shared_mutex>

namespace ETUM::companion {

// ── AdminRegistry ────────────────────────────────────────────────────────
class AdminRegistry {
public:
    // gameIniFullPath: absolute path to Game.ini. Returns false only on a
    // hard I/O failure (file truly unreadable) — a Game.ini with no
    // AdminsSteamIDs at all is a valid, successful load with zero admins.
    bool Reload(const std::wstring& gameIniFullPath);

    bool IsAdmin(const std::wstring& steamId64) const;

    size_t Count() const;

private:
    mutable std::shared_mutex        m_mtx;
    std::unordered_set<std::wstring> m_adminIds;
    std::wstring                     m_lastLoadedPath;
    uint64_t                         m_lastReloadMs = 0;
};

extern AdminRegistry g_companionAdmins;

// ── AdminStatusCache ──────────────────────────────────────────────────────
// No longer the live admin gate — see mod_companion_server.cpp's
// note. Every
// sess->isAdmin check in mod_companion_server.cpp now queries
// AdminRegistry (above) directly instead, since this cache's own miss-is-
// false behavior (documented below) required the target SteamID to have
// connected to the actual game server at least once THIS server process
// run — wrong for a companion app whose whole point is letting admins act
// without needing to log into the game first. Still populated (Set() is
// still called from mod_hooks.cpp's HookedSetAdminCred, unchanged) and
// left in place rather than deleted, in case a future fast-path/diagnostic
// use for "is this SteamID currently known to be connected AND admin"
// (as opposed to just "is this SteamID on the admin list at all") shows
// up — just not read by anything as of this fix.
//
// Fast in-memory steamId -> isAdmin lookup, populated at the SAME call
// site that writes the persisted player_data.json field, so
// the companion server never needs to touch Game.ini or re-read a JSON
// file for GET_SESSION_INFO. A miss (steamId never seen this process
// lifetime) is treated as "not admin" by Get() — the player simply hasn't
// connected to the game server yet this session, matching's
// documented staleness behavior (a companion session opened before the
// player's next in-game heartbeat keeps showing the previously-stored
// value; here, that "previously stored value" is whatever this cache last
// held, which is empty/false until the player's first SetAdminCred fire
// this process run).
class AdminStatusCache {
public:
    void Set(const std::wstring& steamId64, bool isAdmin);
    bool Get(const std::wstring& steamId64) const; // false if never seen

private:
    mutable std::shared_mutex               m_mtx;
    std::unordered_map<std::wstring, bool>  m_status;
};

extern AdminStatusCache g_companionAdminStatus;

} // namespace ETUM::companion
