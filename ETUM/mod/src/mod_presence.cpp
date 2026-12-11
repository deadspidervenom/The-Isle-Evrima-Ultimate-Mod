// mod_presence.cpp — IsleETUM player presence registry implementation
//
// Implements PresenceRegistry declared in mod_presence.h.
//         Linking order: known hash -> unambiguous IP -> username==steamId.
//         See mod_presence.h class comment for the full rationale.
//
// Multi-account-per-PC: IP-based auto-link only fires when exactly
//         ONE currently-unlinked, non-linkedWithoutIp SteamID is registered
//         against the incoming IP (m_ipToSteamIds). Ambiguous (2+) or zero
//         candidates are left unresolved rather than guessed at.
//
// Known IPs/hashes are NOT persisted here — that's the player
//         store's job. This registry is in-memory only and is repopulated
//         via addKnownIp/addKnownHash calls during player store init.

#include "mod_presence.h"
#include "mod_memory.h"
#include "mod_logger.h"
#include <algorithm>

namespace ETUM {

    // ── Global instance ─────────────────────────────────────────────────────────────

    PresenceRegistry g_presence;

    // ── PlayerRecord helpers ────────────────────────────────────────────────────────

    bool PlayerRecord::hasKnownHash(const std::string& hash) const
    {
        return std::find(knownHashes.begin(), knownHashes.end(), hash) != knownHashes.end();
    }

    bool PlayerRecord::hasKnownIp(const std::string& ip) const
    {
        return std::find(knownIps.begin(), knownIps.end(), ip) != knownIps.end();
    }

    // ── Construction ────────────────────────────────────────────────────────────────

    PresenceRegistry::PresenceRegistry()
    {
        m_records.reserve(512);
        m_hashToSteam.reserve(512);
        m_ipToSteam.reserve(512);
        m_ipToSteamIds.reserve(512);
        m_pending.reserve(64);
    }

    // ── Internal helpers ─────────────────────────────────────────────────────────────

    void PresenceRegistry::prunePending_locked(int linkTimeoutSec)
    {
        if (linkTimeoutSec <= 0) return;
        uint64_t now = GetTickCount64();
        uint64_t limit = (uint64_t)linkTimeoutSec * 1000u;

        auto it = m_pending.begin();
        while (it != m_pending.end()) {
            if (now - it->arrivedMs > limit) {
                LOG_WARN("Link timeout for Mumble hash %s — removing from pending queue",
                    it->certHash.c_str());
                it = m_pending.erase(it);
            }
            else {
                ++it;
            }
        }
    }

    void PresenceRegistry::registerIpCandidate_locked(const std::wstring& steamId64,
        const std::string& ip)
    {
        if (ip.empty()) return;
        auto& vec = m_ipToSteamIds[ip];
        if (std::find(vec.begin(), vec.end(), steamId64) == vec.end())
            vec.push_back(steamId64);
        // Also keep the informational last-writer-wins map for findByIp().
        m_ipToSteam[ip] = steamId64;
    }

    // ── tryLink_locked — the 3-step matching order ─────────────────────────────────

    LinkResult PresenceRegistry::tryLink_locked(const std::string& certHash,
        const std::string& peerIp,
        const std::string& mumbleUsername,
        bool addToPendingOnFail,
        int  linkTimeoutSec)
    {
        LinkResult res{};

        // Only trust peerIp if it's plausibly a real address at all. The Mumble
        // side's TCP peer IP is normally always real (comes from accept()), but
        // we validate defensively anyway — the actual "no IP" scenario this
        // feature targets is the GAME side's NetConnection::RemoteAddr read
        // coming back garbage (observed literal "unreal"), which means that
        // steamId simply never gets registered into m_ipToSteamIds at all (see
        // onConnect below), so step 2 naturally yields zero candidates for it
        // regardless of what the Mumble-side IP looks like.
        bool ipUsable = mem::isPlausibleIpString(peerIp);

        // ── Step 1: known hash — fastest, most reliable, and the ONLY path used
        // on reconnect for accounts with linkedWithoutIp == true (their IP is
        // never trusted, per spec). Works identically for everyone else too.
        {
            auto hit = m_hashToSteam.find(certHash);
            if (hit != m_hashToSteam.end()) {
                auto rit = m_records.find(hit->second);
                if (rit != m_records.end()) {
                    auto& rec = rit->second;
                    rec.isLinked = true;
                    rec.activeMumbleHash = certHash;
                    if (ipUsable) rec.activeIp = peerIp;
                    res.success = true;
                    res.steamId64 = rec.steamId64;
                    res.method = "hash";
                    return res;
                }
            }
        }

        // ── Step 2: unambiguous IP match ──────────────────────────────────────
        if (ipUsable) {
            auto iit = m_ipToSteamIds.find(peerIp);
            if (iit != m_ipToSteamIds.end()) {
                std::wstring candidate;
                int candidateCount = 0;

                for (const auto& sid : iit->second) {
                    auto rit = m_records.find(sid);
                    if (rit == m_records.end())        continue; // stale entry, ignore
                    if (rit->second.isLinked)          continue; // already has a live session
                    if (rit->second.linkedWithoutIp)   continue; // opted out of IP matching
                    candidate = sid;
                    ++candidateCount;
                }

                if (candidateCount == 1) {
                    auto& rec = m_records[candidate];
                    rec.isLinked = true;
                    rec.activeMumbleHash = certHash;
                    rec.activeIp = peerIp;
                    rec.linkedWithoutIp = false;
                    if (!rec.hasKnownHash(certHash)) {
                        rec.knownHashes.push_back(certHash);
                        m_hashToSteam[certHash] = candidate;
                    }
                    res.success = true;
                    res.steamId64 = candidate;
                    res.method = "ip";
                    return res;
                }
                else if (candidateCount > 1) {
                    // Two+ unlinked Steam accounts share this IP (same PC). Do
                    // NOT guess — this is exactly the multi-account-per-PC case;
                    // fall through to username fallback or leave pending.
                    LOG_WARN("IP link ambiguous for %s — %d unlinked candidates "
                        "share this IP; refusing to auto-link (use the "
                        "username==SteamID64 fallback to disambiguate)",
                        peerIp.c_str(), candidateCount);
                }
                // candidateCount == 0 -> nothing registered for this IP yet, fall through.
            }
        }

        // ── Step 3: username fallback (Mumble display name == SteamID64) ──────
        // Used when: no usable IP was ever registered for this steamId (game-side
        // read failed / "unreal"), OR the IP match above was ambiguous.
        if (!mumbleUsername.empty() && mem::isValidSteamId(mumbleUsername)) {
            std::wstring wUser(mumbleUsername.begin(), mumbleUsername.end());
            auto rit = m_records.find(wUser);
            if (rit != m_records.end() && !rit->second.isLinked) {
                auto& rec = rit->second;
                rec.isLinked = true;
                rec.activeMumbleHash = certHash;
                rec.linkedWithoutIp = true;  // <-- IP is no longer trusted for this account
                if (ipUsable) rec.activeIp = peerIp; // informational only
                if (!rec.hasKnownHash(certHash)) {
                    rec.knownHashes.push_back(certHash);
                    m_hashToSteam[certHash] = wUser;
                }
                res.success = true;
                res.steamId64 = wUser;
                res.method = "username";
                LOG_DIAG("Linked %ls via Mumble-username==SteamID64 fallback "
                    "(no usable/unambiguous IP) — future links for this "
                    "account use hash matching only",
                    wUser.c_str());
                return res;
            }
        }

        // ── Step 4: no match — queue for retry ─────────────────────────────────
        if (addToPendingOnFail) {
            prunePending_locked(linkTimeoutSec);

            bool already = false;
            for (auto& p : m_pending) {
                if (p.certHash == certHash) {
                    p.peerIp = peerIp;
                    p.mumbleUsername = mumbleUsername;
                    already = true;
                    break;
                }
            }
            if (!already)
                m_pending.push_back({ certHash, peerIp, mumbleUsername, GetTickCount64() });
        }

        return res;  // success = false
    }

    // ── Hook callbacks ────────────────────────────────────────────────────────────────

    bool PresenceRegistry::onConnect(const ConnectInfo& info)
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        uint64_t now = GetTickCount64();

        // info.ip is expected to already be validated/blanked by the caller
        // (mod_hooks.cpp) via mem::isPlausibleIpString(). We re-check here too
        // as a defensive belt-and-suspenders measure — never register a garbage
        // IP as a link candidate.
        std::string validIp = mem::isPlausibleIpString(info.ip) ? info.ip : std::string();

        auto it = m_records.find(info.steamId64);
        bool isNew = (it == m_records.end());

        if (isNew) {
            PlayerRecord rec;
            rec.steamId64 = info.steamId64;
            rec.displayName = info.displayName;
            rec.controllerAddr = info.controllerAddr;
            rec.firstSeenMs = now;
            rec.lastSeenMs = now;
            rec.isAdminCred = info.isAdminCred;
            if (!validIp.empty()) rec.knownIps.push_back(validIp);
            m_records[info.steamId64] = std::move(rec);
        }
        else {
            PlayerRecord& rec = it->second;
            rec.controllerAddr = info.controllerAddr;
            rec.displayName = info.displayName;
            rec.lastSeenMs = now;
            rec.isAdminCred = info.isAdminCred;
            if (!validIp.empty() && !rec.hasKnownIp(validIp))
                rec.knownIps.push_back(validIp);
        }

        if (!validIp.empty()) {
            registerIpCandidate_locked(info.steamId64, validIp);
            m_records[info.steamId64].activeIp = validIp;
        }
        else {
            LOG_DIAG("onConnect: %ls has no usable IP this session — IP-based "
                "linking unavailable, username fallback required for a "
                "fresh link", info.steamId64.c_str());
        }

        // ── Check pending Mumble sessions against this newly (re)connected player ──
        prunePending_locked(60);

        // Count how many pending entries share this player's IP (ambiguity guard
        // — mirrors the logic in tryLink_locked's step 2, applied here in the
        // opposite direction: game-side connect checking against pending mumble
        // sessions instead of mumble-side USERPRESENT checking against known ips).
        int ipCandidateCount = 0;
        if (!validIp.empty()) {
            for (auto& p : m_pending)
                if (p.peerIp == validIp) ++ipCandidateCount;
        }

        for (auto pit = m_pending.begin(); pit != m_pending.end(); ) {
            PlayerRecord& rec = m_records[info.steamId64];
            if (rec.isLinked) { ++pit; continue; } // already linked via another pending entry this pass

            bool matched = false;
            std::string method;

            // Priority 1: known hash (unambiguous by construction).
            if (rec.hasKnownHash(pit->certHash)) {
                matched = true; method = "hash";
            }
            // Priority 2: username == steamId (unambiguous by construction).
            else if (!pit->mumbleUsername.empty() &&
                mem::isValidSteamId(pit->mumbleUsername)) {
                std::wstring wUser(pit->mumbleUsername.begin(), pit->mumbleUsername.end());
                if (wUser == info.steamId64) { matched = true; method = "username"; }
            }
            // Priority 3: IP match, only if unambiguous (exactly one pending
            // entry shares this IP) — same multi-account-per-PC safety as step 2.
            else if (!validIp.empty() && pit->peerIp == validIp && ipCandidateCount == 1) {
                matched = true; method = "ip";
            }

            if (matched) {
                rec.isLinked = true;
                rec.activeMumbleHash = pit->certHash;
                if (!pit->peerIp.empty()) rec.activeIp = pit->peerIp;
                rec.linkedWithoutIp = (method == "username");

                if (!rec.hasKnownHash(pit->certHash)) {
                    rec.knownHashes.push_back(pit->certHash);
                    m_hashToSteam[pit->certHash] = info.steamId64;
                }

                LOG_DIAG("Link established (pending->connect): %ls <- hash=%s method=%s",
                    info.steamId64.c_str(), pit->certHash.c_str(), method.c_str());

                if (m_linkCb) m_linkCb(info.steamId64, pit->certHash);
                pit = m_pending.erase(pit);
            }
            else {
                ++pit;
            }
        }

        return isNew;
    }

    void PresenceRegistry::onHeartbeat(const std::wstring& steamId64, uintptr_t controllerAddr)
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        auto it = m_records.find(steamId64);
        if (it == m_records.end()) return;
        it->second.controllerAddr = controllerAddr;
        it->second.lastSeenMs = GetTickCount64();
    }

    // ── TCP callbacks ─────────────────────────────────────────────────────────────────

    LinkResult PresenceRegistry::onMumblePresent(const std::string& certHash,
        const std::string& peerIp,
        const std::string& mumbleUsername,
        int               linkTimeoutSec)
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);

        auto res = tryLink_locked(certHash, peerIp, mumbleUsername,
            /*addToPendingOnFail=*/true, linkTimeoutSec);

        if (res.success) {
            LOG_DIAG("Link established: %ls <- hash=%s method=%s",
                res.steamId64.c_str(), certHash.c_str(), res.method.c_str());
            if (m_linkCb) m_linkCb(res.steamId64, certHash);
        }
        else {
            LOG_DIAG("USERPRESENT hash=%s ip=%s user=%s — player not yet "
                "resolvable; queued", certHash.c_str(), peerIp.c_str(),
                mumbleUsername.c_str());
        }

        return res;
    }

    void PresenceRegistry::onMumbleLeft(const std::string& certHash)
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);

        m_pending.erase(
            std::remove_if(m_pending.begin(), m_pending.end(),
                [&](const PendingLink& p) { return p.certHash == certHash; }),
            m_pending.end());

        auto hit = m_hashToSteam.find(certHash);
        if (hit == m_hashToSteam.end()) return;

        auto rit = m_records.find(hit->second);
        if (rit == m_records.end()) return;

        PlayerRecord& rec = rit->second;
        if (rec.activeMumbleHash == certHash) {
            rec.isLinked = false;
            rec.activeMumbleHash.clear();
            LOG_DIAG("Mumble unlink: %ls (hash=%s left)", rec.steamId64.c_str(), certHash.c_str());
        }
        // DO NOT erase from m_hashToSteam — keep for future fast re-link.
    }

    // ── Queries ───────────────────────────────────────────────────────────────────────

    std::optional<PlayerRecord> PresenceRegistry::findBySteamId(const std::wstring& steamId64) const
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        auto it = m_records.find(steamId64);
        if (it == m_records.end()) return std::nullopt;
        return it->second;
    }

    std::optional<std::wstring> PresenceRegistry::findByHash(const std::string& certHash) const
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        auto it = m_hashToSteam.find(certHash);
        if (it == m_hashToSteam.end()) return std::nullopt;

        // The primary fix is evictNow() actively
        // erasing this player's entries from m_hashToSteam. This check is a
        // second, independent safety net: even if some future code path adds
        // a hash mapping without a corresponding live m_records entry (or a
        // cleanup path is missed), findByHash() itself refuses to resolve a
        // SteamID that isn't currently present — same "re-validate against
        // m_records at read time" pattern tryLink_locked's IP-matching step
        // already uses.
        if (m_records.find(it->second) == m_records.end())
            return std::nullopt;

        return it->second;
    }

    std::optional<std::wstring> PresenceRegistry::findByIp(const std::string& ip) const
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        auto it = m_ipToSteam.find(ip);
        if (it == m_ipToSteam.end()) return std::nullopt;
        return it->second;
    }

    std::vector<std::wstring> PresenceRegistry::allSteamIds() const
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        std::vector<std::wstring> ids;
        ids.reserve(m_records.size());
        for (const auto& kv : m_records) ids.push_back(kv.first);
        return ids;
    }

    bool PresenceRegistry::isLinkedWithoutIp(const std::wstring& steamId64) const
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        auto it = m_records.find(steamId64);
        if (it == m_records.end()) return false;
        return it->second.linkedWithoutIp;
    }

    // ── Eviction ──────────────────────────────────────────────────────────────────────

    std::vector<std::wstring> PresenceRegistry::evictStale(int ttlSec)
    {
        std::vector<std::wstring> stale;
        if (ttlSec <= 0) return stale;

        {
            std::unique_lock<std::recursive_mutex> lk(m_mtx);
            uint64_t now = GetTickCount64();
            uint64_t limit = (uint64_t)ttlSec * 1000u;

            for (auto& kv : m_records) {
                if (now - kv.second.lastSeenMs > limit)
                    stale.push_back(kv.first);
            }
        }

        // TTL is the last-resort fallback net (a real disconnect
        // should already have been caught by evictNow() via the log watcher
        // or K2_OnLogout well before the TTL window elapses). Route through
        // the SAME evictNow() entry point so the Mumble-side teardown (Bug 6)
        // and disconnect-capture (Bug 5) callbacks still fire even in the
        // fallback case, and so there remains exactly one eviction code path.
        // "ttl" reason keeps this distinguishable from the primary paths at
        // DIAG; evictNow()'s own re-check means a record that already got
        // evicted by a faster signal between the scan above and this call is
        // a harmless no-op.
        std::vector<std::wstring> evicted;
        evicted.reserve(stale.size());
        for (const auto& steamId : stale) {
            if (evictNow(steamId, "ttl", false))
                evicted.push_back(steamId);
        }
        return evicted;
    }

    bool PresenceRegistry::evictNow(const std::wstring& steamId64, const char* reason,
        bool safeLogged)
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);

        auto it = m_records.find(steamId64);
        if (it == m_records.end()) {
            // Already gone — a second detection path (e.g. K2_OnLogout firing
            // after the log watcher already evicted, or vice versa) racing
            // the first. This is the mechanism that keeps the BASIC "left"
            // line to exactly one emission regardless of how many upstream
            // signals fire for the same real-world disconnect.
            LOG_DIAG("evictNow(%ls, reason=%s): already evicted — no-op",
                steamId64.c_str(), reason ? reason : "?");
            return false;
        }

        // Copy out the last-known record BEFORE erasing so evict-callback
        // subscribers (Bug 6 Mumble teardown, Bug 5 disconnect capture) can
        // still see isLinked/activeMumbleHash/displayName/etc.
        PlayerRecord lastKnown = it->second;

        m_records.erase(it);

        // Erase every hash this player was ever known by from the
        // hash->steam reverse lookup. Without this, findByHash() (which both
        // handleGetConfig and handleGetPos in mod_tcp_server.cpp consult)
        // keeps resolving the now-departed player's Mumble session to a
        // SteamID that is no longer in m_records at all — GETCONFIG would
        // keep reporting "linked":true, and GETPOS would look up a snapshot
        // that the evict callback is about to remove, silently going stale
        // rather than actually tearing the link down. Erasing here means:
        //   - handleGetConfig's findByHash() lookup now misses -> "linked":false
        //   - handleGetPos's findByHash() lookup now misses -> "OFFLINE\nEND\n"
        // ...on the very next poll from that Mumble client (50ms GETPOS
        // cadence in steady state), which the plugin already treats as
        // "invalidate positional cache + stop channel routing" (see
        // PositionalSystem::updateFromGetPosResponse's OFFLINE branch and
        // plg_tcp_client.cpp's doGetPos(), updated alongside this fix to
        // also drop back to the relink loop instead of polling a dead hash
        // forever).
        //
        // Note: this permanently forfeits the "fast hash-based re-link on
        // reconnect" property those hashes would have provided — but that
        // property was already lost by this function fully erasing
        // m_records (knownIps/knownHashes and all) before this fix existed,
        // so this is not a new regression, just now applied consistently
        // to the reverse-lookup table as well.
        for (const auto& hash : lastKnown.knownHashes) {
            auto hit = m_hashToSteam.find(hash);
            if (hit != m_hashToSteam.end() && hit->second == steamId64)
                m_hashToSteam.erase(hit);
        }
        if (!lastKnown.activeMumbleHash.empty()) {
            auto hit = m_hashToSteam.find(lastKnown.activeMumbleHash);
            if (hit != m_hashToSteam.end() && hit->second == steamId64)
                m_hashToSteam.erase(hit);
        }

        LOG_DIAG("evictNow(%ls, reason=%s, safeLogged=%d): evicted "
            "(wasLinked=%d hash=%s)",
            steamId64.c_str(), reason ? reason : "?", (int)safeLogged,
            (int)lastKnown.isLinked, lastKnown.activeMumbleHash.c_str());

        // ── The one BASIC line for this whole disconnect, guaranteed single-fire ──
        std::wstring display = lastKnown.displayName.empty() ? steamId64 : lastKnown.displayName;
        LOG_BASIC("%ls left", display.c_str());

        EvictCallback cb = m_evictCb; // copy while locked; call outside lock below
        lk.unlock();

        if (cb) cb(lastKnown, reason ? reason : "?", safeLogged);

        return true;
    }

    bool PresenceRegistry::refreshController(const std::wstring& steamId64, uintptr_t controllerAddr)
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        auto it = m_records.find(steamId64);
        if (it == m_records.end()) return false;
        it->second.controllerAddr = controllerAddr;
        it->second.lastSeenMs = GetTickCount64();
        return true;
    }

    // ── Persistent state helpers ──────────────────────────────────────────────────────

    void PresenceRegistry::addKnownIp(const std::wstring& steamId64, const std::string& ip)
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        if (!mem::isPlausibleIpString(ip)) return; // never register garbage as a link candidate
        auto it = m_records.find(steamId64);
        if (it == m_records.end()) return;
        PlayerRecord& rec = it->second;
        if (!rec.hasKnownIp(ip)) rec.knownIps.push_back(ip);
        registerIpCandidate_locked(steamId64, ip);
    }

    void PresenceRegistry::addKnownHash(const std::wstring& steamId64, const std::string& hash)
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        auto it = m_records.find(steamId64);
        if (it == m_records.end()) return;
        PlayerRecord& rec = it->second;
        if (!rec.hasKnownHash(hash)) {
            rec.knownHashes.push_back(hash);
            m_hashToSteam[hash] = steamId64;
        }
    }

    // ── Size ─────────────────────────────────────────────────────────────────────────

    size_t PresenceRegistry::size() const
    {
        std::unique_lock<std::recursive_mutex> lk(m_mtx);
        return m_records.size();
    }

} // namespace ETUM