#pragma once
// ============================================================
// PURPOSE: Simple-ban tracking for the companion app's admin panel. Per
//          Following the project's own recommendation, this is deliberately
//          NOT the untested ServerBan(FString,FString,FString,float) native
//          RPC — it's a mod-owned ban LIST enforced by immediately calling
//          the already-confirmed-working RCON KickPlayer (0x30) whenever a
//          banned SteamID is either (a) online right now, or (b) tries to
//          reconnect. This gets the project's stated "simple ban/kick, avoid
//          having to test [the RPC]" outcome using only RCON, which is
//          already exercised by GetPlayerList/Announce/DM/Kick.
//
//          UPDATE: (provided, live-probed)
//          later confirmed a REAL 0x20 BanPlayer RCON opcode exists
//          (mod_rcon_client.h's BanPlayerNative). Still not used as the
//          primary mechanism here — that doc also confirms there's no
//          companion "unban" opcode, so calling BanPlayer would let this
//          registry's own RemoveBan lie about what it actually undid, and
//          BanPlayer's Time-field units are unverified. This registry
//          remains the source of truth for ban state; BanPlayerNative
//          stays available but unwired pending those two unknowns.
//
// Notes:
//   Storage: TheIsleETUM\data\misc\bans.ndjson (moved under
//   data\misc\; was TheIsleETUM\bans.ndjson), one
//   JSON object per line
//   (this project's existing NDJSON convention — see
//   mod_companion_config.h's own note on companion_links.ndjson
//   for precedent, even though that particular file was later
//   removed in favor of a merge-into-player_data.json approach;
//   bans are simpler and don't need per-player merge semantics, a
//   dedicated flat file fits better here). Rewritten in full
//   (atomic tmp + MoveFileExW, matching IniReader::save's own
//   pattern) on every Add/Remove — the ban list is expected to
//   stay small (tens to low hundreds of entries), so a full
//   rewrite per mutation is simpler and safer than an append-log +
//   compaction scheme for this project's scale.
//   IsBanned() also lazily purges expired temp bans from the
//   in-memory map (NOT from disk immediately — the next Add/Remove
//   call's persist() will drop them from disk too; a still-listed-
//   but-expired entry is harmless since IsBanned() already ignores
//   it).
//   Enforcement call sites:
//             1. mod_hooks.cpp's HookedSetAdminCred (game thread) — checks
//                IsBanned() and, if true, queues an async kick rather than
//                calling RconClient directly inline. RconClient does
//                blocking socket I/O; the game thread must never block on
//                network I/O ( Rule 9 — game thread only, but NOT "do
//                blocking I/O ON it"). QueueAsyncKick() below posts the
//                steamId to a tiny worker thread that owns the actual
//                RconClient::KickPlayer() call.
//             2. mod_companion_server.cpp's handleAdminRconBanPlayer — runs
//                on a companion-session recv thread already, so it calls
//                RconClient::KickPlayer() directly (no need for the async
//                queue there).
// ============================================================
#include <string>
#include <unordered_map>
#include <vector>
#include <shared_mutex>
#include <cstdint>

#include "mod_mysql_client.h" // ETUM::mysql::Connection — see useMysql() below
#include "mod_data_transfer.h" // Outcome/Counts/Direction

namespace ETUM::companion {

struct BanRecord {
    std::wstring steamId64;
    std::string  reason;
    uint64_t     bannedAtMs   = 0;
    uint64_t     expiresAtMs  = 0; // 0 == permanent
    std::wstring bannedByName;
    std::wstring bannedBySteamId;
};

class BanRegistry {
public:
    bool Load(const std::wstring& ndjsonPath);

    // durationMinutes == 0 means permanent.
    bool AddBan(const std::wstring& steamId64, const std::string& reason, uint64_t durationMinutes,
        const std::wstring& byName, const std::wstring& bySteamId);
    bool RemoveBan(const std::wstring& steamId64);

    // Ignores (and lazily drops from the in-memory map) any entry whose
    // expiresAtMs has passed.
    bool IsBanned(const std::wstring& steamId64, std::string& outReason) const;

    std::vector<BanRecord> ListBans() const;

    // Fires the RCON kick on a background thread — safe to call from the
    // game thread ( point 1). Fire-and-forget: failures are
    // logged, not surfaced to the caller, since HookedSetAdminCred has no
    // meaningful way to react to a failed kick anyway (it'll just try
    // again on the next heartbeat fire ~7-8 min later, or the next connect
    // attempt).
    void QueueAsyncKick(const std::wstring& steamId64, const std::string& reason);

    // ── MySQL Transfer page ───────────────────
    // Bans is the one group that genuinely MERGES: inserting a
    // source ban alongside whatever the destination already holds is a
    // normal shape (see schema.sql's bans comment). Only an exact
    // duplicate (steam_id64 + reason + banned_at_ticks) is skipped, and
    // that's reported as "identical", not as a problem.
    //   KNOWN CAVEAT (flagged to the project owner, not "fixed"): banned_at_ticks
    //   is GetTickCount64() — time since THIS process booted — so across
    //   two servers "newest row per player" (what Load() keeps) is not a
    //   meaningful ordering. A merged-in ban for a player who already has
    //   a different ban at the destination can therefore end up the
    //   "newest" one or not, arbitrarily.
    // Key format used in Outcome::transferredKeys: "<steamId64>|<bannedAtTicks>".
    void   TransferCount(ETUM::transfer::Counts& out) const;
    void   Transfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& out);
    size_t TransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys);

private:
    bool persist(); // file-mode only, see useMysql()

    // Same "own Connection, useMysql()
    // gate, replace-not-mirror" pattern as every other registry.
    // AddBan/RemoveBan write directly to the DB for just the affected
    // steamId64 (like PartyCodeStore) rather than a whole-table rewrite —
    // m_bans is kept correct in memory the same way it always was, this
    // only changes where persist() would have written to disk.
    bool useMysql() const;
    bool dbAddBan(const BanRecord& rec);
    bool dbRemoveBan(const std::wstring& steamId64);
    void loadFromMysqlLocked(); // caller holds m_mtx (unique) — Load()'s MySQL query, factored out so Transfer can refresh m_bans after changing the table
    mutable ETUM::mysql::Connection m_mysql;

    mutable std::shared_mutex                        m_mtx;
    std::unordered_map<std::wstring, BanRecord>       m_bans; // key = steamId64
    std::wstring                                      m_path;
};

extern BanRegistry g_companionBans;

} // namespace ETUM::companion
