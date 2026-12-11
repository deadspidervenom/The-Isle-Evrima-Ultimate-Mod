#pragma once
// ============================================================
// PURPOSE: Optional, explicit
//          per-player "party code" — SET_PARTY_CODE/CLEAR_PARTY_CODE.
//          Additive to the automatic in-game GroupId-based visibility
//          GET_LIVE_MAP_POSITIONS already gets for free from
//          ETUMPlayerState::groupId; this covers mixed-species/mixed-pack
//          servers where the game's own Group mechanic doesn't capture
//          who actually wants to see each other on the map.
//
// Notes:
//   Deliberately its own small standalone store, NOT routed
//   through PlayerStore's player_data.json merge queue
//   (mod_player_store.h) the way credentials/points are. Party
//   codes are rare-write (a player sets one occasionally, not
//   every heartbeat tick) and don't need per-player file/session
//   history — a single small flat JSON object
//   ({"steamId":"code",...}), same shape/persistence convention
//   as BanRegistry (mod_companion_bans.h), is proportionate.
//   Thread-safe via one mutex — same "any IOCP thread may call
//   this" contract as every other companion-side registry.
// ============================================================
#include <string>
#include <unordered_map>
#include <mutex>
#include <vector>

#include "mod_mysql_client.h" // ETUM::mysql::Connection — see useMysql() below
#include "mod_data_transfer.h" // Outcome/Counts/Direction

namespace ETUM::companion {

class PartyCodeStore {
public:
    // path: full path to party_codes.json (CompanionConfig::partyCodesFile).
    // A missing file is a normal, successful "zero codes set" state, same
    // contract as BanRegistry::Load/AdminRegistry::Reload. In MySQL mode
    // (see useMysql() in the .cpp) path is still cached but never read —
    // player_party_codes is queried instead.
    bool Load(const std::wstring& path);

    // Empty code is rejected (use ClearCode instead) — callers should
    // already be filtering this client-side too, but the server is the
    // one place that actually has to be right.
    bool SetCode(const std::wstring& steamId64, const std::wstring& code);

    void ClearCode(const std::wstring& steamId64);

    // Empty string = no code set.
    std::wstring GetCode(const std::wstring& steamId64) const;

    // ── MySQL Transfer page ───────────────────
    // No merge: a steamId has at most one code, so two different
    // codes for the same player can't be combined — that player is skipped
    // and reported. The same code on both sides is "identical" (silent).
    // Key format used in Outcome::transferredKeys: the steamId64 itself.
    void   TransferCount(ETUM::transfer::Counts& out) const;
    void   Transfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& out);
    size_t TransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys);

private:
    bool persist(); // caller must hold m_mtx — file-mode only, see useMysql()

    // Same "own Connection, useMysql()
    // gate, replace-not-mirror" pattern as every other registry.
    // Unlike AffiliateRegistry/SkinPresetRegistry, SetCode/ClearCode write
    // directly to the DB for just the one row that changed, rather than
    // routing through a Reload()-after-write — there's no equivalent
    // whole-table rescan needed since m_codes is already updated in place
    // by the caller before persist() (or the DB write) is reached.
    bool useMysql() const;
    bool dbSetCode(const std::wstring& steamId64, const std::wstring& code);
    bool dbClearCode(const std::wstring& steamId64);
    void loadFromMysqlLocked(); // caller holds m_mtx — Load()'s MySQL query, factored out so Transfer can refresh m_codes
    mutable ETUM::mysql::Connection m_mysql;

    mutable std::mutex                          m_mtx;
    std::unordered_map<std::wstring, std::wstring> m_codes;
    std::wstring                                m_path;
};

extern PartyCodeStore g_partyCodes;

} // namespace ETUM::companion
