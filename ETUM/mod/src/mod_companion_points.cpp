// ============================================================
// PURPOSE: PointsCache / WatchTimeTracker / PlaytimeAccrualThread /
//          AdminAdjustPoints implementation. See mod_companion_points.h.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <chrono>
#include <algorithm>
#include <vector>

#include "mod_companion_points.h"
#include "mod_custom_prime.h"
#include "mod_player_store.h"
#include "mod_presence.h"
#include "mod_logger.h"
#include "mod_companion_server.h"  // g_companionServer.PushToSteamId — see BuildPointsUpdatePush below
#include "mod_companion_json.h"    // JsonEscape

namespace ETUM::companion {

namespace {
// Push-line builders shared by the grant/accrual paths below — see
// mod_companion_server.h's own PushToSteamId doc comment for the wire
// format contract this has to satisfy ("push" key + whatever else,
// consumed via CompanionPush.Raw client-side).
//
// BuildPointsUpdatePush is used by all three point-grant paths (playtime,
// watch-time milestone, admin adjust). Deliberately does NOT include
// `reason` (admin manual adjustments only) — that's an admin-typed
// free-text field with no player-facing purpose; ADMIN_ADJUST_POINTS's
// own request/response already carries it back to the ADMIN's session,
// this push goes to the TARGET player's session instead.
std::string BuildPointsUpdatePush(int64_t delta, int64_t newBalance, const std::string& source)
{
    return "{\"push\":\"POINTS_UPDATE\",\"delta\":" + std::to_string(delta) +
        ",\"points\":" + std::to_string(newBalance) +
        ",\"source\":\"" + json::JsonEscape(source) + "\"}";
}

// Fires every accrual tick a player's playtime actually advanced —
// independent of POINTS_UPDATE, which only fires on a grant. Without this,
// the app's playtime number only ever updated via its own periodic poll
// (up to ~30s stale) or piggybacking on a points push (which could be
// arbitrarily far apart depending on interval size) — this keeps it within
// one tick of the server's own number instead.
std::string BuildPlaytimeUpdatePush(int64_t newPlaytimeTotalSec)
{
    return "{\"push\":\"PLAYTIME_UPDATE\",\"playtimeSec\":" + std::to_string(newPlaytimeTotalSec) + "}";
}
} // namespace

PointsCache            g_companionPoints;
PlaytimeCache          g_companionPlaytime;
ConfirmedPlaytimeCache g_companionConfirmedPlaytime;
WatchTimeTracker       g_watchTimeTracker;
PlaytimeAccrualThread  g_playtimeAccrual;

// ── PointsCache ──────────────────────────────────────────────────────────

int64_t PointsCache::GetOrLoad(const std::wstring& steamId64)
{
    {
        std::shared_lock<std::shared_mutex> rl(m_mtx);
        auto it = m_balances.find(steamId64);
        if (it != m_balances.end()) return it->second;
    }

    // Cache miss — direct synchronous file read (not the async write
    // queue), same "cheap warm-start read" contract as PeekPointsBalance's
    // own header comment describes.
    int64_t loaded = ETUM::g_playerStore.PeekPointsBalance(steamId64);

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    auto it = m_balances.find(steamId64);
    if (it != m_balances.end()) return it->second; // another thread won the race
    m_balances[steamId64] = loaded;
    return loaded;
}

int64_t PointsCache::ApplyDelta(const std::wstring& steamId64, int64_t delta)
{
    GetOrLoad(steamId64); // ensures a cache entry exists before we take the write lock below

    int64_t newBal = 0;
    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        // Read-modify-write under the SAME lock acquisition — GetOrLoad above
        // releases its own lock before returning, so two concurrent
        // ApplyDelta calls for the same steamId could otherwise both read the
        // pre-delta balance and stomp each other's write.
        newBal = m_balances[steamId64] + delta;
        m_balances[steamId64] = newBal;
    }
    // After the lock is released: the custom prime condition counts points
    // earned this life.
    if (delta > 0) ETUM::custom_prime::OnPointsEarned(steamId64, delta);
    return newBal;
}

// ── PlaytimeCache ────────────────────────────────────────────────────────

int64_t PlaytimeCache::GetOrLoad(const std::wstring& steamId64)
{
    {
        std::shared_lock<std::shared_mutex> rl(m_mtx);
        auto it = m_totals.find(steamId64);
        if (it != m_totals.end()) return it->second;
    }

    int64_t loaded = ETUM::g_playerStore.PeekPlaytimeSeconds(steamId64);

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    auto it = m_totals.find(steamId64);
    if (it != m_totals.end()) return it->second; // another thread won the race
    m_totals[steamId64] = loaded;
    return loaded;
}

int64_t PlaytimeCache::ApplyDelta(const std::wstring& steamId64, int64_t deltaSec)
{
    GetOrLoad(steamId64); // ensures a cache entry exists before we take the write lock below

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    int64_t newTotal = m_totals[steamId64] + deltaSec;
    m_totals[steamId64] = newTotal;
    return newTotal;
}

// ── ConfirmedPlaytimeCache ───────────────────────────────────────────────

int64_t ConfirmedPlaytimeCache::GetOrLoad(const std::wstring& steamId64)
{
    {
        std::shared_lock<std::shared_mutex> rl(m_mtx);
        auto it = m_totals.find(steamId64);
        if (it != m_totals.end()) return it->second;
    }

    int64_t loaded = ETUM::g_playerStore.PeekConfirmedPlaytimeSeconds(steamId64);

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    auto it = m_totals.find(steamId64);
    if (it != m_totals.end()) return it->second; // another thread won the race
    m_totals[steamId64] = loaded;
    return loaded;
}

int64_t ConfirmedPlaytimeCache::ApplyDelta(const std::wstring& steamId64, int64_t deltaSec)
{
    GetOrLoad(steamId64); // ensures a cache entry exists before we take the write lock below

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    int64_t newTotal = m_totals[steamId64] + deltaSec;
    m_totals[steamId64] = newTotal;
    return newTotal;
}

// ── CreatorWatchTimeCache ────────────────────────────────────────────────

CreatorWatchTimeCache g_creatorWatchTime;

void CreatorWatchTimeCache::WarmLoadIfNeeded(const std::wstring& steamId64)
{
    {
        std::shared_lock<std::shared_mutex> rl(m_mtx);
        if (m_warmLoaded.count(steamId64)) return;
    }

    // Cache miss — direct synchronous file read (not the async write
    // queue), same "cheap warm-start read" contract as every other *Cache
    // class's own GetOrLoad here.
    auto loaded = ETUM::g_playerStore.PeekAllCreatorWatchTimes(steamId64);

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    if (m_warmLoaded.count(steamId64)) return; // another thread won the race
    auto& playerMap = m_perPlayer[steamId64];
    for (auto& kv : loaded)
        playerMap[kv.first] = CreatorTotals{ kv.second.first, kv.second.second };
    m_warmLoaded[steamId64] = true;
}

CreatorWatchTimeCache::CreatorTotals CreatorWatchTimeCache::GetOrLoad(const std::wstring& steamId64,
    const std::string& creatorId)
{
    WarmLoadIfNeeded(steamId64);
    std::shared_lock<std::shared_mutex> rl(m_mtx);
    auto pit = m_perPlayer.find(steamId64);
    if (pit == m_perPlayer.end()) return {};
    auto cit = pit->second.find(creatorId);
    if (cit == pit->second.end()) return {};
    return cit->second;
}

CreatorWatchTimeCache::CreatorTotals CreatorWatchTimeCache::ApplyDelta(const std::wstring& steamId64,
    const std::string& creatorId, int64_t rawDeltaSec, int64_t confirmedDeltaSec)
{
    WarmLoadIfNeeded(steamId64);

    CreatorTotals result;
    std::string payload;
    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        auto& playerMap = m_perPlayer[steamId64];
        auto& totals = playerMap[creatorId];
        totals.rawSec       += rawDeltaSec;
        totals.confirmedSec += confirmedDeltaSec;
        result = totals;

        // Blind-overwrite the WHOLE per-player file — safe here because
        // playerMap is always this player's COMPLETE creator set once
        // warm-loaded, never a partial subset (see WarmLoadIfNeeded and
        // this class's own doc comment in the header).
        payload = "{";
        bool first = true;
        for (auto& kv : playerMap) {
            if (!first) payload += ",";
            first = false;
            payload += "\"" + kv.first + "__rawSec\":" + std::to_string(kv.second.rawSec) + ",";
            payload += "\"" + kv.first + "__confirmedSec\":" + std::to_string(kv.second.confirmedSec);
        }
        payload += "}";
    }

    ETUM::g_playerStore.onWatchtimeStateChange(steamId64, payload);
    return result;
}

// ── PointTotalsCache ("Point Total Tracker") ─────────────────────────────

PointTotalsCache g_pointTotals;

void PointTotalsCache::WarmLoadIfNeeded(const std::wstring& steamId64)
{
    {
        std::shared_lock<std::shared_mutex> rl(m_mtx);
        if (m_warmLoaded.count(steamId64)) return;
    }

    auto loaded = ETUM::g_playerStore.PeekAllPointTotals(steamId64);

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    if (m_warmLoaded.count(steamId64)) return; // another thread won the race
    auto& playerMap = m_perPlayer[steamId64];
    for (auto& kv : loaded)
        playerMap[kv.first] = kv.second;
    m_warmLoaded[steamId64] = true;
}

int64_t PointTotalsCache::GetOrLoad(const std::wstring& steamId64, const std::string& source)
{
    WarmLoadIfNeeded(steamId64);
    std::shared_lock<std::shared_mutex> rl(m_mtx);
    auto pit = m_perPlayer.find(steamId64);
    if (pit == m_perPlayer.end()) return 0;
    auto sit = pit->second.find(source);
    return sit == pit->second.end() ? 0 : sit->second;
}

int64_t PointTotalsCache::ApplyDelta(const std::wstring& steamId64, const std::string& source, int64_t delta)
{
    WarmLoadIfNeeded(steamId64);

    int64_t result;
    std::string payload;
    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        auto& playerMap = m_perPlayer[steamId64];
        auto& total = playerMap[source];
        total += delta;
        result = total;

        // Blind-overwrite the WHOLE per-player file — safe for the exact
        // same reason as CreatorWatchTimeCache::ApplyDelta above:
        // playerMap is always this player's complete source set once
        // warm-loaded, never a partial subset.
        payload = "{";
        bool first = true;
        for (auto& kv : playerMap) {
            if (!first) payload += ",";
            first = false;
            payload += "\"" + kv.first + "\":" + std::to_string(kv.second);
        }
        payload += "}";
    }

    ETUM::g_playerStore.onPointsTotalsStateChange(steamId64, payload);
    return result;
}

// ── WatchTimeTracker ─────────────────────────────────────────────────────

void WatchTimeTracker::OnValidHeartbeat(const std::wstring& steamId64, const std::string& creatorId,
    int heartbeatIntervalSec, int milestoneSec, int pointsPerMilestone)
{
    uint64_t now = GetTickCount64();
    std::wstring wCreator(creatorId.begin(), creatorId.end()); // creatorId is ASCII (affiliate fileName/name)
    std::wstring key = steamId64 + L"|" + wCreator;

    int64_t elapsedSec = 0;
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        LastSeen& seen = m_lastSeen[key];
        if (seen.lastHeartbeatMs != 0) {
            uint64_t deltaMs = now - seen.lastHeartbeatMs;
            uint64_t cap = (uint64_t)heartbeatIntervalSec * 1000ULL * 2ULL; // don't credit a reconnect gap in full
            if (deltaMs > cap) deltaMs = cap;
            elapsedSec = (int64_t)(deltaMs / 1000ULL);
        }
        seen.lastHeartbeatMs = now;
    }
    if (elapsedSec <= 0) return;

    // Raw watch-time keeps growing by real measured elapsed time, same as
    // PlaytimeAccrualThread's own raw total — this IS the lifetime
    // per-creator total the UI needs, unlike the old design's
    // accumulatedSec (which reset to zero on every milestone paid out).
    // Tracked unconditionally now, even if milestoneSec/pointsPerMilestone
    // end up unconfigured below (old code returned before tracking
    // anything at all in that case) — the UI's watch-time column shouldn't
    // depend on whether point-granting happens to be configured.
    auto newTotals = g_creatorWatchTime.ApplyDelta(steamId64, creatorId, elapsedSec, 0);

    if (milestoneSec > 0 && pointsPerMilestone > 0) {
        int64_t unconfirmedSec = newTotals.rawSec - newTotals.confirmedSec;
        if (unconfirmedSec < 0) unconfirmedSec = 0; // defensive — confirmed should never exceed raw in normal operation

        int64_t intervalsEarned = unconfirmedSec / milestoneSec; // integer division floors for non-negative operands
        if (intervalsEarned >= 1) {
            int64_t grant = intervalsEarned * pointsPerMilestone;

            // Advance confirmed by exactly the whole intervals just paid
            // out — NOT confirmed = rawSec. Same reasoning as
            // PlaytimeAccrualThread's own comment: the remainder carries
            // forward untouched, so a viewer sitting mid-interval never
            // loses partial progress, and an admin LOWERING milestoneSec
            // mid-session correctly pays out whatever backlog newly
            // qualifies rather than silently discarding it.
            g_creatorWatchTime.ApplyDelta(steamId64, creatorId, 0, intervalsEarned * milestoneSec);

            int64_t newBal = g_companionPoints.ApplyDelta(steamId64, grant);
            std::string src = "watchtime:" + creatorId;
            ETUM::g_playerStore.onPointsChange(steamId64, newBal, src, grant, "");
            g_pointTotals.ApplyDelta(steamId64, src, grant); // Point Total Tracker
            ETUM::companion::g_companionServer.PushToSteamId(steamId64,
                BuildPointsUpdatePush(grant, newBal, src));
        }
    }
}

// ── PlaytimeAccrualThread ────────────────────────────────────────────────

void PlaytimeAccrualThread::start(int tickIntervalSec, int intervalMinutes, int pointsPerInterval)
{
    if (m_running.exchange(true, std::memory_order_acq_rel)) return; // already running
    m_thread = std::thread(&PlaytimeAccrualThread::threadFunc, this,
        tickIntervalSec, intervalMinutes, pointsPerInterval);
}

void PlaytimeAccrualThread::stop()
{
    if (!m_running.exchange(false, std::memory_order_acq_rel)) return; // wasn't running
    m_wakeCv.notify_all(); // interrupt a sleeping tick immediately, don't wait out the interval
    if (m_thread.joinable()) m_thread.join();
}

void PlaytimeAccrualThread::NotifyPlayerConnected(const std::wstring& steamId64)
{
    uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(m_tickMtx);
    m_lastTickMs[steamId64] = now; // overwrite is fine even on a duplicate/racing fire — see header comment
}

void PlaytimeAccrualThread::threadFunc(int tickIntervalSec, int intervalMinutes, int pointsPerInterval)
{
    LOG_DIAG("[Companion][Points] Playtime accrual thread started (tick=%ds interval=%dmin points=%d)",
        tickIntervalSec, intervalMinutes, pointsPerInterval);

    if (tickIntervalSec < 1) tickIntervalSec = 1;
    int64_t intervalSec = (int64_t)intervalMinutes * 60;

    // Generous cap on a single tick's elapsed-time credit — guards against
    // a genuine thread hiccup (system sleep, debugger pause, GC-style
    // stall) inflating one player's playtime, without being tight enough
    // to shave real time off a normally-running tick. NOT the same
    // mechanism as WatchTimeTracker's heartbeatIntervalSec*2 cap — that
    // one bounds a client-controlled heartbeat's own reconnect gap; this
    // one bounds our OWN thread's scheduling jitter.
    const uint64_t maxDeltaMs = (uint64_t)tickIntervalSec * 1000ULL * 3ULL;

    while (m_running.load(std::memory_order_relaxed))
    {
        {
            std::unique_lock<std::mutex> wakeLk(m_wakeMtx);
            m_wakeCv.wait_for(wakeLk, std::chrono::seconds(tickIntervalSec),
                [this] { return !m_running.load(std::memory_order_relaxed); });
        }
        if (!m_running.load(std::memory_order_relaxed)) break;

        // server-observed presence only (PresenceRegistry),
        // never anything the companion app itself asserts. allSteamIds()
        // is a snapshot; findBySteamId() re-confirms each one is still
        // actually present before crediting it, closing the window where
        // a player disconnected between the snapshot and this check.
        std::vector<std::wstring> ids = ETUM::g_presence.allSteamIds();
        std::vector<std::wstring> stillPresentIds;
        stillPresentIds.reserve(ids.size());

        uint64_t now = GetTickCount64();

        for (const auto& id : ids)
        {
            if (!ETUM::g_presence.findBySteamId(id).has_value()) continue;
            stillPresentIds.push_back(id);

            uint64_t deltaMs = 0;
            {
                std::lock_guard<std::mutex> lk(m_tickMtx);
                auto it = m_lastTickMs.find(id);
                if (it == m_lastTickMs.end()) {
                    // Fallback path — see class doc comment. Normally
                    // NotifyPlayerConnected() already stamped this at the
                    // real moment of connect, so this branch only fires
                    // for a player who was already connected before this
                    // process/thread started (SetAdminCred's isNew never
                    // fired this run to tell us about them). We have no
                    // reliable way to know how long they'd already been
                    // connected — could be seconds, could be hours — so
                    // credit ZERO here and only start measuring real
                    // elapsed time from this timestamp onward, same
                    // fail-safe reasoning as before.
                    m_lastTickMs[id] = now;
                    continue;
                }
                deltaMs = now - it->second;
                if (deltaMs > maxDeltaMs) deltaMs = maxDeltaMs; // thread-hiccup guard, see above
                it->second = now;
            }

            int64_t deltaSec = (int64_t)(deltaMs / 1000ULL);
            if (deltaSec <= 0) continue;

            // Raw playtime keeps growing by real measured elapsed time,
            // same as before — this counter's own accuracy is unaffected
            // by the fix below.
            int64_t newTotal = g_companionPlaytime.ApplyDelta(id, deltaSec);

            // Point grants: confirmed/unconfirmed formula, NOT a tick-delta
            // crossing check — see ConfirmedPlaytimeCache's own doc comment
            // for why. Re-derives "how much unpaid playtime exists right
            // now" from two persisted counters every tick, so a grant is
            // never gated on catching a crossing at the exact moment it
            // happens — it just catches up as soon as the numbers allow,
            // regardless of when in the tick cycle a player connected.
            int64_t confirmed = g_companionConfirmedPlaytime.GetOrLoad(id);

            if (intervalSec > 0 && pointsPerInterval > 0) {
                int64_t unconfirmedSec = newTotal - confirmed;
                if (unconfirmedSec < 0) unconfirmedSec = 0; // defensive — confirmed should never exceed total in normal operation

                int64_t intervalsEarned = unconfirmedSec / intervalSec; // integer division floors for non-negative operands
                if (intervalsEarned >= 1) {
                    int64_t grant = intervalsEarned * pointsPerInterval;

                    // Advance confirmed by exactly the whole intervals just
                    // paid out — NOT confirmed = newTotal. The remainder
                    // (unconfirmedSec % intervalSec) carries forward
                    // untouched, so a player sitting mid-interval never
                    // loses partial progress, and an admin LOWERING
                    // intervalMinutes mid-session correctly pays out
                    // whatever backlog that newly qualifies rather than
                    // silently discarding it.
                    confirmed = g_companionConfirmedPlaytime.ApplyDelta(id, intervalsEarned * intervalSec);

                    int64_t newBal = g_companionPoints.ApplyDelta(id, grant);
                    ETUM::g_playerStore.onPointsChange(id, newBal, "playtime", grant, "");
                    g_pointTotals.ApplyDelta(id, "playtime", grant); // Point Total Tracker
                    ETUM::companion::g_companionServer.PushToSteamId(id,
                        BuildPointsUpdatePush(grant, newBal, "playtime"));
                    LOG_DIAG("[Companion][Points] Playtime accrual: %ls +%lld (playtime %llds, confirmed %llds) -> balance %lld",
                        id.c_str(), (long long)grant, (long long)newTotal, (long long)confirmed, (long long)newBal);
                }
            }

            // ONE combined write per player per tick — see mod_player_store.h's
            // for why playtime+confirmed live together in their own
            // dedicated playtime.json rather than two separate merges into
            // player_data.json (that was the actual source of the update
            // latency both on disk and in the app).
            ETUM::g_playerStore.onPlaytimeStateChange(id, newTotal, confirmed);

            // Live playtime display push — fires every tick a player's
            // playtime actually advanced, independent of whether a point
            // grant also happened this tick, so the app's playtime number
            // stays close to real-time rather than only updating on a
            // grant or the client's own periodic poll.
            ETUM::companion::g_companionServer.PushToSteamId(id, BuildPlaytimeUpdatePush(newTotal));
        }

        // Drop tick-state for anyone no longer present, so a future
        // reconnect starts fresh at "zero credit for the join tick" again
        // instead of crediting whatever gap they were offline for.
        {
            std::lock_guard<std::mutex> lk(m_tickMtx);
            for (auto it = m_lastTickMs.begin(); it != m_lastTickMs.end(); )
            {
                bool stillPresent = std::find(stillPresentIds.begin(), stillPresentIds.end(), it->first)
                    != stillPresentIds.end();
                it = stillPresent ? std::next(it) : m_lastTickMs.erase(it);
            }
        }

        LOG_DIAG("[Companion][Points] Playtime tick: %zu player(s) currently present", stillPresentIds.size());
    }

    LOG_DIAG("[Companion][Points] Playtime accrual thread stopped");
}

// ── Admin manual grant/deduct ────────────────────────────────────────────

int64_t AdminAdjustPoints(const std::wstring& adminSteamId64, const std::wstring& targetSteamId64,
    int64_t delta, const std::string& reason)
{
    int64_t newBal = g_companionPoints.ApplyDelta(targetSteamId64, delta);
    std::string source = (delta >= 0) ? "admin_grant" : "admin_deduct";
    ETUM::g_playerStore.onPointsChange(targetSteamId64, newBal, source, delta, reason);
    g_pointTotals.ApplyDelta(targetSteamId64, source, delta); // Point Total Tracker
    ETUM::companion::g_companionServer.PushToSteamId(targetSteamId64,
        BuildPointsUpdatePush(delta, newBal, source));

    LOG_BASIC("[Companion][Points] Admin %ls adjusted %ls by %lld (reason=\"%s\") -> new balance %lld",
        adminSteamId64.c_str(), targetSteamId64.c_str(), (long long)delta, reason.c_str(), (long long)newBal);

    return newBal;
}

// ── Point Shop spend ─────────────────────────────────────────────────────

bool SpendPoints(const std::wstring& steamId64, int64_t cost, const std::string& source,
    int64_t& outNewBalance)
{
    if (cost < 0) {
        // A negative "cost" would silently GRANT points via a mis-called
        // "spend" — refuse outright.
        outNewBalance = g_companionPoints.GetOrLoad(steamId64);
        return false;
    }
    if (cost == 0) {
        // Free shop item (admin priced it at 0): the purchase succeeds with
        // no deduction. Nothing to ledger/push — balance is unchanged — but
        // log it so free claims are still traceable.
        outNewBalance = g_companionPoints.GetOrLoad(steamId64);
        LOG_BASIC("[Companion][Points] %ls claimed free item \"shop:%s\" (cost 0) -> balance %lld",
            steamId64.c_str(), source.c_str(), (long long)outNewBalance);
        return true;
    }

    int64_t balance = g_companionPoints.GetOrLoad(steamId64);
    if (balance < cost) {
        outNewBalance = balance; // unchanged — insufficient funds, caller reports this to the player
        return false;
    }

    int64_t newBal = g_companionPoints.ApplyDelta(steamId64, -cost);
    std::string src = "shop:" + source;
    ETUM::g_playerStore.onPointsChange(steamId64, newBal, src, -cost, "");
    g_pointTotals.ApplyDelta(steamId64, src, -cost); // Point Total Tracker, spend side
    ETUM::companion::g_companionServer.PushToSteamId(steamId64,
        BuildPointsUpdatePush(-cost, newBal, src));

    LOG_BASIC("[Companion][Points] %ls spent %lld on \"%s\" -> new balance %lld",
        steamId64.c_str(), (long long)cost, src.c_str(), (long long)newBal);

    outNewBalance = newBal;
    return true;
}

// ── Automated event-driven grants ────────────────────
// Same ApplyDelta + onPointsChange + Point Total Tracker + POINTS_UPDATE
// push shape as the playtime/watch-time-milestone blocks above — source is
// expected pre-composed (e.g. "event:growth_milestone"), not built here,
// since the caller (mod_event_rewards.cpp) knows which specific event this
// is and this function has no reason to.
int64_t AwardEventPoints(const std::wstring& steamId64, const std::string& source, int64_t amount)
{
    if (amount <= 0) return g_companionPoints.GetOrLoad(steamId64); // nothing to award — caller error, not fatal

    int64_t newBal = g_companionPoints.ApplyDelta(steamId64, amount);
    ETUM::g_playerStore.onPointsChange(steamId64, newBal, source, amount, "");
    g_pointTotals.ApplyDelta(steamId64, source, amount); // Point Total Tracker
    ETUM::companion::g_companionServer.PushToSteamId(steamId64,
        BuildPointsUpdatePush(amount, newBal, source));

    LOG_BASIC("[Companion][Points] %ls awarded %lld for \"%s\" -> new balance %lld",
        steamId64.c_str(), (long long)amount, source.c_str(), (long long)newBal);

    return newBal;
}

} // namespace ETUM::companion
