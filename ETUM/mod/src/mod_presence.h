#pragma once
// mod_presence.h — IsleETUM player presence registry
//
// PresenceRegistry tracks every player currently (or recently) online.
//         It is the central linking table: SteamID64 <-> Mumble cert hash <-> IP.
//
// THREE lookup paths for the linking phase, tried in order:
//   1. Cert hash match   (hash -> steamId64) — always tried first, works
//      regardless of how the player originally linked.
//   2. IP match          (ip -> the single unlinked steamId known to use it)
//      — only attempted when the incoming IP is plausible AND unambiguous.
//      Skipped entirely for any record with linkedWithoutIp == true.
//   3. Username fallback (Mumble display name == SteamID64 string) — used
//      when IP linking isn't possible (game-side NetConnection::RemoteAddr
//      unreadable/garbage, e.g. the literal string "unreal") or when the IP
//      match was ambiguous (multiple Steam accounts on one PC). Once this
//      path establishes a link, linkedWithoutIp is set true on that record
//      and the player can rename in Mumble freely afterwards — only the
//      cert hash is trusted for that account from then on.
//
// All public methods are thread-safe via a single recursive_mutex so
//         hook callbacks (game thread) and TCP handlers (IOCP threads) can
//         both call in safely.
//
// Capacity: pre-allocated for 512 players.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <string>
#include <optional>
#include <functional>
#include <cstdint>

namespace ETUM {

    // ── PlayerRecord ─────────────────────────────────────────────────────────────

    struct PlayerRecord {
        std::wstring             steamId64;
        std::wstring             displayName;
        uintptr_t                controllerAddr = 0;   // re-validate before every access
        uint64_t                 firstSeenMs = 0;   // GetTickCount64() on first connect
        uint64_t                 lastSeenMs = 0;   // GetTickCount64() on last heartbeat
        bool                     isAdminCred = false;

        // Link state
        bool                     isLinked = false;
        std::string              activeMumbleHash;        // current Mumble session hash
        std::string              activeIp;               // current IP (informational; may be empty)

        // True when this account's link was established via the
        // Mumble-username==SteamID64 fallback (no usable/trustworthy IP at the
        // time). Once true, this account is PERMANENTLY excluded from IP-based
        // auto-linking (see tryLink_locked, step 2) — hash match or a repeat of
        // the username fallback are the only ways it re-links going forward.
        // This is the bool requested for "linked without an IP".
        bool                     linkedWithoutIp = false;

        // Persistent linking data — loaded from player_data.json on startup.
        std::vector<std::string> knownIps;               // all IPs ever seen for this steam
        std::vector<std::string> knownHashes;            // Mumble cert hashes ever seen

        // Helper
        bool hasKnownHash(const std::string& hash) const;
        bool hasKnownIp(const std::string& ip)   const;
    };

    // ── PendingLink ──────────────────────────────────────────────────────────────
    // A Mumble client that connected before SetAdminCred fired (or vice versa —
    // this queue is checked from both directions).

    struct PendingLink {
        std::string  certHash;
        std::string  peerIp;          // may be empty if not yet known/plausible
        std::string  mumbleUsername;  // Mumble display name at time of USERPRESENT;
        // used for the no-IP fallback match against
        // a connected player's SteamID64 string.
        uint64_t     arrivedMs;       // GetTickCount64() when USERPRESENT was received
    };

    // ── ConnectInfo ──────────────────────────────────────────────────────────────
    // Passed from the SetAdminCred hook handler into onConnect().
    // `ip` must already be pre-validated by the caller (mod_hooks.cpp) via
    // mem::isPlausibleIpString() — pass an EMPTY string here whenever the game
    // could not supply a real IP (including the "unreal" garbage-read case).

    struct ConnectInfo {
        std::wstring steamId64;
        std::wstring displayName;
        uintptr_t    controllerAddr = 0;
        std::string  ip;             // empty = no usable IP for this connection
        bool         isAdminCred = false;
    };

    // ── LinkResult ───────────────────────────────────────────────────────────────

    struct LinkResult {
        bool         success = false;
        std::wstring steamId64;
        std::string  method;    // "hash", "ip", or "username"
    };

    // ── PresenceRegistry ─────────────────────────────────────────────────────────

    class PresenceRegistry {
    public:
        PresenceRegistry();

        // ── Hook callbacks (game thread) ──────────────────────────────────────────

        // Called when SetAdminCred fires for a new or returning player.
        // Returns true if this is a brand-new record.
        bool onConnect(const ConnectInfo& info);

        // Called on subsequent SetAdminCred heartbeats for a known player.
        void onHeartbeat(const std::wstring& steamId64, uintptr_t controllerAddr);

        // ── TCP callbacks (IOCP thread) ───────────────────────────────────────────

        // Attempt to link a Mumble cert hash (+ optional peer IP + optional
        // Mumble display name) to a known player. See the class-level comment
        // for the three-step matching order. If nothing matches: adds to the
        // pending queue and returns success=false.
        LinkResult onMumblePresent(const std::string& certHash,
            const std::string& peerIp,
            const std::string& mumbleUsername,
            int linkTimeoutSec);

        // Unlink a Mumble client (sent USERLEFT or TCP disconnect).
        void onMumbleLeft(const std::string& certHash);

        // ── Queries (any thread) ──────────────────────────────────────────────────

        std::optional<PlayerRecord> findBySteamId(const std::wstring& steamId64) const;
        std::optional<std::wstring> findByHash(const std::string& certHash) const;
        std::optional<std::wstring> findByIp(const std::string& ip) const;
        std::vector<std::wstring> allSteamIds() const;

        // True if this steamId's most recent link used the username fallback
        // (i.e. IP is not trusted for this account). False for unknown steamIds.
        bool isLinkedWithoutIp(const std::wstring& steamId64) const;

        // ── Heartbeat / Eviction (heartbeat thread) ───────────────────────────────

        std::vector<std::wstring> evictStale(int ttlSec);
        bool refreshController(const std::wstring& steamId64, uintptr_t controllerAddr);

        // Immediately removes the record regardless of TTL/last-seen.
        // Call this from a CONFIRMED disconnect signal (log watcher line,
        // K2_OnLogout hook if it fires) — never from the heartbeat's
        // speculative controller re-validation, which should keep using
        // evictStale()/the TTL sweep as its own fallback net.
        //
        // This is also the single, authoritative place the "<player> left"
        // BASIC log line is emitted (see logging rework) — no matter
        // which of the (currently two, possibly three) upstream detection
        // paths calls evictNow() for a given steamId, the line is only
        // logged once, because eviction itself is a one-shot: the second
        // caller for the same steamId (if any) finds the record already
        // gone and is a silent no-op.
        //
        // reason:      short machine-readable cause ("logwatcher", "ttl" —
        //              "k2_onlogout" used to be a third
        //              caller here but was removed, see mod_hooks.cpp's
        //              own comment on HookedK2OnLogout for why) — logged
        //              at DIAG only.
        // safeLogged:  true/false/unknown(=false) — threaded through to
        //              PlayerStore::onDisconnect(). Not consumed by
        //              anything yet; captured now per the "pre-built for
        //              later" requirement.
        // Returns true if a record was actually evicted (false = the
        // steamId was already gone, e.g. a second detection path firing
        // for the same disconnect).
        bool evictNow(const std::wstring& steamId64, const char* reason,
            bool safeLogged = false);

        // ── Persistent state helpers ──────────────────────────────────────────────

        void addKnownIp(const std::wstring& steamId64, const std::string& ip);
        void addKnownHash(const std::wstring& steamId64, const std::string& hash);

        using LinkCallback = std::function<void(const std::wstring& steamId64,
            const std::string& hash)>;
        void setLinkCallback(LinkCallback cb) { m_linkCb = std::move(cb); }

        // Fired from inside evictNow(), AFTER the record has been
        // removed from m_records but the PlayerRecord's last-known state
        // (isLinked/activeMumbleHash/etc.) is still passed in by value, so
        // subscribers (Bug 6's Mumble-side teardown, Bug 5's disconnect
        // capture) can react to "this steamId just left" without needing a
        // second lookup into a registry that no longer has the entry.
        using EvictCallback = std::function<void(const PlayerRecord& lastKnown,
            const char* reason, bool safeLogged)>;
        void setEvictCallback(EvictCallback cb) { m_evictCb = std::move(cb); }

        size_t size() const;

    private:
        // Internal link attempt — call with lock held. Implements the 3-step
        // (hash -> unambiguous IP -> username==steamId) matching order.
        LinkResult tryLink_locked(const std::string& certHash,
            const std::string& peerIp,
            const std::string& mumbleUsername,
            bool addToPendingOnFail,
            int  linkTimeoutSec);

        void prunePending_locked(int linkTimeoutSec);

        // Register `steamId64` as a known occupant of `ip` for IP-candidate
        // lookups (multi-account-per-PC aware — this is a multimap, not
        // last-writer-wins). Call with lock held.
        void registerIpCandidate_locked(const std::wstring& steamId64, const std::string& ip);

        mutable std::recursive_mutex m_mtx;

        // Primary map: SteamID64 -> PlayerRecord
        std::unordered_map<std::wstring, PlayerRecord> m_records;

        // Reverse lookup: certHash -> SteamID64 (for known hashes)
        std::unordered_map<std::string, std::wstring>  m_hashToSteam;

        // Reverse lookup: ip -> SteamID64 (last-writer-wins; informational /
        // findByIp() only — NOT used for link decisions any more).
        std::unordered_map<std::string, std::wstring>  m_ipToSteam;

        // ip -> all SteamID64s ever seen from that IP (multi-account-per-PC
        // aware). This is what IP-based auto-linking actually consults; stale
        // entries for evicted players are harmless (filtered against m_records
        // at lookup time — see tryLink_locked).
        std::unordered_map<std::string, std::vector<std::wstring>> m_ipToSteamIds;

        // Pending links: one side arrived before the other.
        std::vector<PendingLink> m_pending;

        LinkCallback  m_linkCb;
        EvictCallback m_evictCb;
    };

    // Single global instance — extern; defined in mod_presence.cpp.
    extern PresenceRegistry g_presence;

} // namespace ETUM