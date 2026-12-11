#pragma once
// ============================================================
// PURPOSE: Point System skeleton. Two independent accrual paths plus
//          the admin manual-adjust path, all funneling through the same
//          PointsCache (fast in-memory balance) and
//          PlayerStore::onPointsChange (persistence: points_ledger.ndjson
//          audit trail + player_data.json's merged "points" field).
//
// Notes:
//   PointsCache mirrors AdminStatusCache's (mod_companion_admin.h)
//   shape deliberately: a fast steamId->value map, warm-started
//   lazily from disk (PlayerStore::PeekPointsBalance) the first
//   time a given steamId is touched this process run rather than
//   bulk-loaded at startup — there is no bounded "every player who
//   might connect" set to preload, same reasoning as
//   AdminStatusCache's own note about staleness being acceptable.
//   Two accrual paths,:
//             1. Playtime  — PlaytimeAccrualThread, a self-contained timer
//                thread (same acceptThread/sweepThread-per-module pattern
//                as CompanionTcpServer, not bolted onto HeartbeatThread —
//                that thread owns position-poll/presence-refresh timing
//                for a DIFFERENT purpose and cadence; giving points its own
//                thread keeps the two concerns independently tunable via
//                companion.ini's [points] section without touching
//                mod_heartbeat.cpp at all). Each player's elapsed-time
//                clock is started by NotifyPlayerConnected(), called from
//                mod_hooks.cpp's SetAdminCred handler at the real moment of
//                connect (isNew == true) — not lazily discovered by the
//                next tick, which is what an earlier revision did and
//                which under-credited the window between connect and the
//                first tick that noticed them. Grants come from comparing
//                PlaytimeCache (raw cumulative total) against
//                ConfirmedPlaytimeCache (how much of it has already been
//                paid out) every tick, NOT from watching for a tick-delta
//                to cross an interval boundary — see ConfirmedPlaytimeCache's
//                own doc comment for why that distinction matters (an
//                earlier tick-crossing-based design was unfair to anyone
//                who connected shortly after a tick fired).
//             2. Watch-time — WatchTimeTracker, driven by WATCH_HEARTBEAT
//                calls from mod_companion_server.cpp, NOT a timer.
//                A gap longer than 2x the expected heartbeat interval
//                (reconnect, app relaunch, panel closed) is capped rather
//                than credited in full — see OnValidHeartbeat.
//   Neither accrual path re-validates admin/anti-cheat state
//   itself — WATCH_HEARTBEAT's caller (mod_companion_server.cpp)
//   has already run the dual-condition check (server-observed
//   presence + a real, known creator) and the validation
//   middleware's rate check BEFORE calling
//   WatchTimeTracker::OnValidHeartbeat. This file trusts that its
//   callers already did that — see mod_companion_server.cpp's
//   handleWatchHeartbeat for where that actually happens.
//   AdminAdjustPoints() does NOT check sess->isAdmin — the caller
//   (handleAdminAdjustPoints) re-verifies admin status fresh via
//   AdminStatusCache before ever calling this, matching every
//   other admin-gated command's own division of responsibility in
//   this project (server.cpp owns session/auth checks; the
//   subsystem file owns the actual state change).
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <string>
#include <mutex>
#include <condition_variable>
#include <shared_mutex>
#include <thread>
#include <atomic>
#include <unordered_map>

namespace ETUM::companion {

// ── PointsCache ──────────────────────────────────────────────────────────
class PointsCache {
public:
    // Returns the current balance, warm-loading from player_data.json via
    // PlayerStore::PeekPointsBalance on first touch this process run.
    int64_t GetOrLoad(const std::wstring& steamId64);

    // Applies delta (positive or negative) and returns the new balance.
    // Warm-loads first if this steamId hasn't been touched yet, same as
    // GetOrLoad. Deliberately does NOT floor at zero — an admin manual
    // deduct exceeding the current balance is an operator decision this
    // layer doesn't second-guess ( leaves that judgment call to the
    // person running the command, not to a silent clamp that would make
    // the ledger's "delta" line not match what the admin actually typed).
    int64_t ApplyDelta(const std::wstring& steamId64, int64_t delta);

private:
    mutable std::shared_mutex                 m_mtx;
    std::unordered_map<std::wstring, int64_t> m_balances;
};

extern PointsCache g_companionPoints;

// ── PlaytimeCache ────────────────────────────────────────────────────────
// The actual source of truth for "how long has this player played" —
// cumulative CONNECTED seconds, persisted via PlayerStore::onPlaytimeChange
// (player_data.json's "playtimeTotalSec" field) and warm-loaded via
// PlayerStore::PeekPlaytimeSeconds, same shape/contract as PointsCache
// above. This is what backs the app's playtime display (minutes -> hours
// -> days -> years, converting up — see the client-side formatter).
//
// Point grants are NOT derived directly from this counter's tick-to-tick
// deltas (an earlier revision did that, and it was wrong — see
// ConfirmedPlaytimeCache below for why). This counter itself is unaffected
// by that history; it just keeps growing by real measured elapsed time,
// same as before.
class PlaytimeCache {
public:
    int64_t GetOrLoad(const std::wstring& steamId64);
    int64_t ApplyDelta(const std::wstring& steamId64, int64_t deltaSec); // returns new total
private:
    mutable std::shared_mutex                 m_mtx;
    std::unordered_map<std::wstring, int64_t> m_totals;
};

extern PlaytimeCache g_companionPlaytime;

// ── ConfirmedPlaytimeCache ───────────────────────────────────────────────
// Tracks how much of PlaytimeCache's cumulative total has already been
// "cashed in" for points — persisted separately (player_data.json's
// "confirmedPlaytimeSec" field). Same GetOrLoad/ApplyDelta shape as
// PlaytimeCache; kept as its own class/field (rather than reusing
// PlaytimeCache) because the two numbers mean genuinely different things
// and must never be conflated in a cache-key collision.
//
// Why this exists at all (this replaced an earlier, WRONG design): tying a
// point grant to "did this tick's playtime delta cross an interval
// boundary" ties fairness to tick ALIGNMENT — a player who connects right
// after a tick fires doesn't get their own elapsed-time clock started
// until the NEXT tick, then still has to wait a full interval on top of
// that to cross a boundary, i.e. up to ~2x the configured interval before
// their first grant. The confirmed/unconfirmed design below has no such
// dependency: every check re-derives "how much unpaid playtime exists
// right now" from two persisted counters (playtime total, confirmed
// total), rather than trying to catch a crossing at the instant it
// happens. See PlaytimeAccrualThread::threadFunc's own comment for the
// exact formula (floor((playtime - confirmed) / intervalSec) intervals
// worth of points, advancing confirmed by exactly that many whole
// intervals — never snapping confirmed straight to playtime, which is
// what makes an admin LOWERING the interval mid-session correctly pay out
// the newly-eligible backlog instead of silently discarding it).
class ConfirmedPlaytimeCache {
public:
    int64_t GetOrLoad(const std::wstring& steamId64);
    int64_t ApplyDelta(const std::wstring& steamId64, int64_t deltaSec); // returns new total
private:
    mutable std::shared_mutex                 m_mtx;
    std::unordered_map<std::wstring, int64_t> m_totals;
};

extern ConfirmedPlaytimeCache g_companionConfirmedPlaytime;

// ── CreatorWatchTimeCache ────────────────────────────────────────────────
// Per-(player, creator) mirror of PlaytimeCache/ConfirmedPlaytimeCache
// above — the SAME raw-cumulative + confirmed-payout math (see
// ConfirmedPlaytimeCache's own doc comment for the full "why": tying a
// grant to a tick/heartbeat-delta crossing an interval boundary is unfair
// to whoever's mid-interval when the boundary moves; re-deriving
// "how much unpaid time exists right now" from two persisted counters
// every check has no such dependency), applied per creator instead of
// once globally per player.
//
// This replaces the OLD WatchTimeTracker::Progress design entirely — that
// one (a) was in-memory only, so a lifetime per-creator total never
// survived a restart, and (b) actively DISCARDED its only counter
// (accumulatedSec) every time a milestone paid out, so no lifetime total
// ever existed even in memory, only "progress toward the next milestone."
// The raw total tracked here always grows and is never reset — it IS the
// lifetime per-creator watch-time the UI column needs, for free.
//
// Persisted in its own per-player file, watchtime.json
// (WriteKind::WatchtimeState) — composite-keyed flat fields
// ("<creatorId>__rawSec" / "<creatorId>__confirmedSec"), not a nested
// object, so PlayerStore::PeekNumericField-style flat scanning (already
// proven for player_data.json/playtime.json) reads it back without a new
// nested-JSON parser. Unlike playtime.json's fixed 2-scalar blind
// overwrite, a change to ONE creator here still overwrites the WHOLE file
// — but that stays cheap and correct because this cache always holds a
// given player's COMPLETE creator map in memory once warm-loaded (see
// WarmLoadIfNeeded), never a partial single-creator subset, so there's
// nothing on disk this write could accidentally clobber.
class CreatorWatchTimeCache {
public:
    struct CreatorTotals {
        int64_t rawSec       = 0; // lifetime total — never decreases, never resets
        int64_t confirmedSec = 0; // how much of rawSec has already been paid out in points
    };

    // Warm-loads this player's ENTIRE creator map (one synchronous read of
    // watchtime.json) the first time ANY creator is touched for them this
    // process run — same "acceptable staleness, no bounded preload set"
    // contract as every other *Cache class in this file — then serves
    // every subsequent call for that player purely from memory. Returns a
    // zeroed CreatorTotals for a creator this player has never watched.
    CreatorTotals GetOrLoad(const std::wstring& steamId64, const std::string& creatorId);

    // Adds rawDeltaSec/confirmedDeltaSec to this (player, creator) pair's
    // totals and persists the player's FULL updated map in one write. See
    // WatchTimeTracker::OnValidHeartbeat for how the caller computes each
    // delta (same floor-division formula as PlaytimeAccrualThread's own).
    CreatorTotals ApplyDelta(const std::wstring& steamId64, const std::string& creatorId,
        int64_t rawDeltaSec, int64_t confirmedDeltaSec);

private:
    void WarmLoadIfNeeded(const std::wstring& steamId64);

    mutable std::shared_mutex m_mtx;
    std::unordered_map<std::wstring, bool> m_warmLoaded; // per-player
    std::unordered_map<std::wstring, std::unordered_map<std::string, CreatorTotals>> m_perPlayer;
};

extern CreatorWatchTimeCache g_creatorWatchTime;

// ── PointTotalsCache ("Point Total Tracker") ─────────────────────────────
// One persisted running total PER SOURCE the player has ever earned (or
// lost, for admin_deduct's negative deltas) points from — "playtime",
// "watchtime:<creatorId>", "admin_grant", "admin_deduct" (every existing
// PlayerStore::onPointsChange call site's own src string, unchanged) —
// NOT one entry per individual grant like points_ledger.ndjson already
// is. The ledger is untouched by this class and keeps doing exactly what
// it always did; this is a second, complementary view of the same
// underlying grants: "how much, ever, from playtime" vs. the ledger's
// "here is every individual playtime grant, in order, with a timestamp."
//
// Same per-player-full-map-in-memory + blind-overwrite-on-any-change
// design as CreatorWatchTimeCache above (see that class's own doc comment
// for why that's safe/cheap despite holding multiple sources' data per
// write) — persisted in its own per-player file, point_totals.json, a
// plain flat {"source": totalPoints} map. No composite keys needed here
// unlike watchtime.json's two-fields-per-entry shape — each source maps
// to exactly one running number, so this doesn't need the
// "<key>__suffix" splitting CreatorWatchTimeCache's persistence does.
class PointTotalsCache {
public:
    int64_t GetOrLoad(const std::wstring& steamId64, const std::string& source);
    int64_t ApplyDelta(const std::wstring& steamId64, const std::string& source, int64_t delta);

private:
    void WarmLoadIfNeeded(const std::wstring& steamId64);

    mutable std::shared_mutex m_mtx;
    std::unordered_map<std::wstring, bool> m_warmLoaded; // per-player
    std::unordered_map<std::wstring, std::unordered_map<std::string, int64_t>> m_perPlayer;
};

extern PointTotalsCache g_pointTotals;

// ── WatchTimeTracker ─────────────────────────────────────────────────────
// Driven by WATCH_HEARTBEAT calls from mod_companion_server.cpp,
// NOT a timer — mirrors PlaytimeAccrualThread's per-tick logic exactly
// (raw total grows by real measured elapsed time; grant is computed from
// the confirmed/unconfirmed formula against CreatorWatchTimeCache, not
// from watching for this call's own delta to cross a boundary), just
// triggered by a heartbeat arriving instead of a fixed-interval timer
// tick. Only ever holds per-(player,creator) HEARTBEAT TIMING state now
// (last-seen timestamp, for computing elapsed-since-last-heartbeat) — the
// actual watch-time totals live in CreatorWatchTimeCache above, which is
// what's actually persisted.
class WatchTimeTracker {
public:
    // Call once per ACCEPTED WATCH_HEARTBEAT (i.e. after the caller's own
    // presence + known-creator + rate checks already passed). Computes
    // elapsed wall time since this (steamId, creatorId) pair's last
    // accepted heartbeat, capped at heartbeatIntervalSec*2 so a long gap
    // can't be miscounted as continuous watch time (same reasoning
    // as before), adds it to CreatorWatchTimeCache's raw total for this
    // pair, then grants pointsPerMilestone for every whole milestoneSec of
    // now-unconfirmed watch time — via PointsCache::ApplyDelta +
    // PlayerStore::onPointsChange, source tag "watchtime:<creatorId>",
    // unchanged from before.
    void OnValidHeartbeat(const std::wstring& steamId64, const std::string& creatorId,
        int heartbeatIntervalSec, int milestoneSec, int pointsPerMilestone);

private:
    struct LastSeen { uint64_t lastHeartbeatMs = 0; };
    std::mutex m_mtx;
    std::unordered_map<std::wstring, LastSeen> m_lastSeen; // key: steamId64 + L"|" + widened creatorId
};

extern WatchTimeTracker g_watchTimeTracker;

// ── PlaytimeAccrualThread ────────────────────────────────────────────────
// Wakes every tickIntervalSec and, for each player PresenceRegistry
// currently confirms is connected, adds to PlaytimeCache the REAL elapsed
// wall time since that specific player's own last processed tick — never
// a blanket "credit the whole interval just because they're present right
// now" grant.
//
// Each player's clock is normally started by NotifyPlayerConnected(),
// called from mod_hooks.cpp's SetAdminCred handler at the ACTUAL moment
// they connect (gated on isNew == true) — so by the time the first tick
// after a connect runs, there's already an accurate timestamp to measure
// from, and that very first tick already credits real elapsed time. The
// "first tick ever sees this player, stamp now and credit zero" path in
// threadFunc only exists as a FALLBACK for the case where a player was
// already connected before this process/thread started (so the hook never
// fired this run) — it is not the primary mechanism anymore.
//
// Point grants are computed from ConfirmedPlaytimeCache vs PlaytimeCache
// every tick, per player:
//     unconfirmed  = playtimeTotal - confirmedTotal
//     intervals    = unconfirmed / intervalSec         (integer floor division)
//     if intervals >= 1:
//         grant     = intervals * pointsPerInterval
//         confirmed += intervals * intervalSec          (NOT confirmed = playtimeTotal —
//                                                          the remainder carries forward)
// This re-derives "how much unpaid playtime exists right now" from two
// persisted counters on every tick, rather than trying to catch a crossing
// at the instant it happens — see ConfirmedPlaytimeCache's own doc comment
// for why that distinction is what actually fixes the tick-alignment
// unfairness a prior revision had.
class PlaytimeAccrualThread {
public:
    PlaytimeAccrualThread()  = default;
    ~PlaytimeAccrualThread() { stop(); }

    PlaytimeAccrualThread(const PlaytimeAccrualThread&)            = delete;
    PlaytimeAccrualThread& operator=(const PlaytimeAccrualThread&) = delete;

    void start(int tickIntervalSec, int intervalMinutes, int pointsPerInterval);
    void stop();
    bool isRunning() const { return m_running.load(std::memory_order_relaxed); }

    // Stamps this player's "clock start" at the ACTUAL moment they
    // connect, rather than leaving it to be discovered lazily by the next
    // accrual tick. Call from mod_hooks.cpp's HookedSetAdminCred handler,
    // gated on isNew == true (a genuine new connect, not one of that
    // hook's own repeat ~7-8min heartbeat fires) — see mod_hooks.cpp's own
    // "Step E: Presence registry" block for the call site.
    //
    // Safe to call before start(): this only touches m_lastTickMs, nothing
    // that depends on the thread actually being alive yet.
    //
    // Safe to call for a player who already has an entry (e.g. a
    // duplicate/racing hook fire): simply overwrites with "now", which is
    // harmless — worst case it very slightly under-credits that one tick's
    // measurement window, never over-credits.
    void NotifyPlayerConnected(const std::wstring& steamId64);

private:
    void threadFunc(int tickIntervalSec, int intervalMinutes, int pointsPerInterval);

    std::thread       m_thread;
    std::atomic<bool> m_running{false};
    std::mutex              m_wakeMtx;
    std::condition_variable m_wakeCv; // lets stop() interrupt a sleeping tick immediately

    // Per-player "clock start"/"last measured" timestamp — GetTickCount64
    // values, NOT a seconds-accumulator. Normally populated by
    // NotifyPlayerConnected() at the real moment of connect; threadFunc's
    // per-tick loop only creates an entry itself as a fallback (see class
    // doc comment above) and always measures real elapsed time from
    // whatever timestamp is here, however it got there. Erased on a
    // player's last observed disconnect (see threadFunc) so a future
    // reconnect always gets a fresh NotifyPlayerConnected() stamp rather
    // than measuring across the offline gap.
    std::mutex                                  m_tickMtx;
    std::unordered_map<std::wstring, uint64_t>  m_lastTickMs;
};

extern PlaytimeAccrualThread g_playtimeAccrual;

// ── Admin manual grant/deduct ────────────────────────────────────
// Returns the new balance. — caller must have already re-verified
// admin status.
int64_t AdminAdjustPoints(const std::wstring& adminSteamId64, const std::wstring& targetSteamId64,
    int64_t delta, const std::string& reason);

// ── Point Shop spend ──
// Player-initiated deduction for a shop purchase — deliberately NOT the
// same code path as AdminAdjustPoints, because the two have opposite
// failure contracts: AdminAdjustPoints (an operator decision) always
// applies the delta, even negative past zero, and never second-guesses the
// admin; a self-service spend must NEVER let a balance go negative, since
// nothing after this point re-validates "did they actually have enough."
// Returns false (balance/ledger untouched) if cost > current balance —
// caller (mod_companion_server.cpp's handleBuyStorageSlot) must check the
// return value before granting whatever the points paid for. On success,
// mirrors AdminAdjustPoints' own bookkeeping (points_ledger via
// onPointsChange, Point Total Tracker via g_pointTotals, and a
// POINTS_UPDATE push to the spender) with source tag "shop:<source>" —
// e.g. "shop:dino_storage_slot" — matching CreatorWatchTimeCache's own
// "<prefix>:<id>" composite-source convention rather than inventing a new
// one.
bool SpendPoints(const std::wstring& steamId64, int64_t cost, const std::string& source,
    int64_t& outNewBalance);

// ── Automated event-driven grants ────────────────────
// A fourth grant path alongside playtime/watch-time/admin-adjust above —
// same ApplyDelta + onPointsChange + Point Total Tracker + POINTS_UPDATE
// push bookkeeping those three already share (BuildPointsUpdatePush's own
// comment already called out "all three… paths", this is the anticipated
// fourth). source should follow the same "<prefix>:<detail>" composite
// convention CreatorWatchTimeCache/SpendPoints already use — e.g.
// "event:growth_milestone", "event:mutation_unlock", "event:prime_achieved",
// "event:full_growth". Returns the new balance. Never fails/clamps — an
// earned reward always applies, same posture as AdminAdjustPoints (this
// is not player-initiated spending, so there's no "insufficient balance"
// failure mode to have).
int64_t AwardEventPoints(const std::wstring& steamId64, const std::string& source, int64_t amount);

} // namespace ETUM::companion
