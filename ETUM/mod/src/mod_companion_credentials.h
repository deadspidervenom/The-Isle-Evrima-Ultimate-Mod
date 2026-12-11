#pragma once
// ============================================================
// PURPOSE: Server-side Companion credential store
//          and the IP-match anti-cheat gate that sits on top
//          of it.
//
// Notes:
//   This is DISTINCT from mod_presence.h's PresenceRegistry. The
//   companion credential store owns its OWN persisted record per
//   SteamID (mumbleHash, machineHash, hashSource, lastKnownIp).
//   PresenceRegistry is only ever CONSULTED (never written to) by
//   this module, for two things:
//             - findByIp(): "who currently owns this IP"
//             - findBySteamId()->isLinked/activeMumbleHash: "is there a
//               live Mumble link for this SteamID right now" (the
//               hashSource flip)
//   hash_source flip happens INSIDE SyncFromPresence():
//   if PresenceRegistry currently reports an active Mumble link for
//   this SteamID, hashSource becomes Mumble and mumbleHash is
//   refreshed from PresenceRegistry's activeMumbleHash; otherwise
//   hashSource falls back to Machine. Neither hash field is ever
//   cleared by this flip — the project's "both hashes stored
//   independently" requirement.
//   The project's matching rule ("both SteamID and the hash named by
//   hash_source must match") is VerifyMatch() below.'s IP
//   check is CheckIpMatch() — deliberately a SEPARATE gate, since
//   it treats hash-match and IP-match as two independent
//   checks that BOTH gate session establishment: credential
//   verification plus the IP-match anti-cheat check.
//   The project's "self-resolving marker" (an unresolved IP-mismatch
//   later confirmed by a normal GAME connection from the new IP)
//   is MarkUnresolvedMismatch()/ResolveIfPending() below. Per
//   ResolveIfPending() must be called from
//   the EXISTING game-side connect path (mod_presence.cpp's
//   onConnect, or mod_hooks.cpp's HookedSetAdminCred call site) —
//   it is NOT wired to any companion-side event, since
//   explicitly requires the confirming connection to be a real
//   GAME connection, not another companion login attempt.
//   Persistence: TheIsleETUM\companion_links.ndjson — one JSON line
//   per SteamID (append-only rewrite: the whole table is written
//   out fresh on every Save() call, same "atomic temp file +
//   rename" discipline as mod_ini_reader.cpp's writeFileAtomic).
//   See mod_companion_config.h for why NDJSON rather than a
//   single JSON array file (mumble_links.json's actual format).
// ============================================================
#pragma once
#include <cstdint>
#include <string>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <shared_mutex>

namespace ETUM::companion {

    // IP-match anti-cheat, hardcoded — the project's own
    // explicit instruction: this must NOT be a runtime ini toggle at all,
    // because that would mean an ini edit alone (no rebuild needed) could
    // disable anti-cheat, defeating its own purpose against anyone with
    // enough access to edit a config file but not to compile the mod.
    // This replaced FeatureId::AntiCheat and companion.ini's
    // ip_match_enabled — neither exists any more. To disable IP-match
    // anti-cheat, change this constant to false and rebuild; there is
    // deliberately no other way.
    constexpr bool kAntiCheatIpMatchEnabled = true;

    enum class HashSource : uint8_t { Machine = 0, Mumble = 1 };
    inline const char* HashSourceName(HashSource s) { return s == HashSource::Mumble ? "mumble" : "machine"; }
    inline HashSource HashSourceFromName(const std::string& s) { return s == "mumble" ? HashSource::Mumble : HashSource::Machine; }

    enum class AuthFailReason : uint8_t { None, UnknownSteamId, HashMismatch, IpMismatch };

    struct CompanionCredentialRecord {
        std::wstring steamId64;
        std::string  mumbleHash;
        std::string  machineHash;
        HashSource   hashSource = HashSource::Machine;
        std::string  lastKnownIp;
        bool         everSeen = false; // false = purely synthetic/not-yet-persisted

        // Defaults false for EVERY
        // record, for every player, always — this field is never set by
        // any code path in this file, only by an admin hand-editing
        // player_data.json (see VerifyAuth). When true, the hash check
        // (mumble OR machine, whichever hashSource would normally apply)
        // is skipped entirely and the ONLY gate left is an exact IP match
        // against lastKnownIp — no unverified hash, no unverified
        // anything, just "does this connection come from the IP we last
        // saw this player at." That's a real, mandatory check, not a
        // rubber stamp: an empty lastKnownIp or a mismatched IP still
        // fails outright. Meant as a manual, deliberate escape hatch for
        // a specific player whose hash genuinely won't match through no
        // fault of their own (see the machine-hash investigation this
        // shipped alongside) — not a blanket bypass, and not something
        // this codebase should ever flip on its own.
        bool adminLink = false;
    };

    // [Rework] No longer an independent persisted table. This is a read-through
    // cache over TheIsleETUM\data\players\<steamid>\player_data.json — the SAME file
    // mod_player_store.cpp already owns for identity/session data. There is no
    // Load()/Save() against a separate file any more; every mutator here writes
    // through PlayerStore::onCompanionCredentialUpdate() (async merge-write) and
    // updates the in-memory cache immediately so a read immediately after a
    // write sees the new value without waiting on the write thread.
    class CompanionCredentialStore {
    public:
        // playersDir: TheIsleETUM\data\players (same as InjConfig::playersDir).
        // voipEnabled: server-operator decision (companion.ini [companion] voip_enabled)
        // — this class, not the companion app, decides hashSource based on it.
        void Init(const std::wstring& playersDir, bool voipEnabled);

        // Read-through: cache hit returns immediately; cache miss reads
        // player_data.json off disk (and, if that file has no credential fields
        // yet, falls back to scanning that player's sessions.ndjson for the most
        // recent "mumble_link" event to seed mumbleHash — see .cpp).
        std::optional<CompanionCredentialRecord> Find(const std::wstring& steamId64);

        // Ensures a cache/disk entry exists (creating an empty synthetic one if
        // this SteamID has genuinely never been seen anywhere). Returns true if
        // newly created.
        bool EnsureRecord(const std::wstring& steamId64);

        void RecordSeen(const std::wstring& steamId64, const std::string& observedIp,
            const std::string& presentedMumbleHash,
            const std::string& presentedMachineHash);

        // Refreshes hashSource from live PresenceRegistry link state AND from
        // this server's voipEnabled setting — see .cpp for the decision table.
        void SyncFromPresence(const std::wstring& steamId64);

        // Combined hash-match + IP-match check per the corrected design:
        // verification is (steamId + hash-for-server-decided-source + ip),
        // where the source is ALWAYS Machine when voipEnabled==false, regardless
        // of what the client presents or what hashSource was previously stored.
        // outReason is set on failure for logging (never sent to the client).
        //
        //
        // This ALWAYS re-reads player_data.json fresh from disk rather than
        // trusting Find()'s cache — see .cpp. AUTH happens once per
        // session, not a hot path, so the extra disk read costs nothing
        // that matters; what it buys is that an admin manually editing
        // machineHash/adminLink/etc. directly in player_data.json (the
        // documented way to fix a broken hash, or to flip adminLink on)
        // takes effect on the player's very next connect attempt, not only
        // after a full server restart clears the in-memory cache.
        bool VerifyAuth(const std::wstring& steamId64,
            const std::string& presentedMumbleHash,
            const std::string& presentedMachineHash,
            const std::string& observedIp,
            bool ipMatchEnabled, bool allowLoopbackAlways,
            AuthFailReason& outReason);

        void BootstrapFromIpLink(const std::wstring& steamId64, const std::string& observedIp,
            const std::string& presentedMachineHash);

        void MarkUnresolvedMismatch(const std::wstring& steamId64);
        bool HasUnresolvedMismatch(const std::wstring& steamId64) const;
        bool ResolveIfPending(const std::wstring& steamId64, const std::string& newIp,
            const std::wstring& sharedLogPath);

    private:
        std::optional<CompanionCredentialRecord> ReadFromDisk(const std::wstring& steamId64) const;
        // Forces a fresh disk read into the cache,
        // overwriting whatever was cached — used by VerifyAuth so a manual
        // player_data.json edit is visible immediately. Returns the fresh
        // record if the file existed and parsed; leaves the cache
        // untouched (falls through to Find()'s existing synthetic/cache
        // behavior) if it didn't, same as a normal cache miss would.
        std::optional<CompanionCredentialRecord> RefreshFromDisk(const std::wstring& steamId64);
        std::string ScanSessionsForLastMumbleHash(const std::wstring& steamId64) const;
        void WriteThrough(const CompanionCredentialRecord& rec) const;

        mutable std::shared_mutex m_mtx;
        std::unordered_map<std::wstring, CompanionCredentialRecord> m_cache;
        std::unordered_set<std::wstring> m_unresolvedMismatch;
        std::wstring m_playersDir;
        bool m_voipEnabled = true;
    };

    extern CompanionCredentialStore g_companionCredentials;

    void AppendSharedSuspiciousLog(const std::wstring& sharedLogPath, const std::string& line);

    // [New] per-player, per-IP report path: reports\<ip>\<steamid>_suspicious_activity.log
    std::wstring PersonalSuspiciousLogPath(const std::wstring& reportsDir,
        const std::string& ip,
        const std::wstring& steamId64);

} // namespace ETUM::companion
