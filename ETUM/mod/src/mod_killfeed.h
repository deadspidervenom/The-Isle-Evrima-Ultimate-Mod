#pragma once
// ============================================================
// PURPOSE: Kill attribution. Caches "who last hit this pawn" from the
//          ApplyDamage hook, and answers that question at the death edge
//          so a dead dino's record can say who killed it.
//
// Notes:
//   WHY A CACHE AND NOT A DEATH HOOK. There is no server-side
//   UFunction death event on this build — a test
//   instrumented 20+ candidate hooks over 60 seconds of
//   damage and got zero fires. Death detection is POLLING, and it
//   already exists: mod_dino_restore.cpp's capture loop
//   edge-triggers on snap.health <= 0. This module only has to
//   bridge the gap between "a hit happened" (synchronous, hooked)
//   and "a death was noticed" (up to dinoLiveUpdateIntervalMs
//   later, 5s by default).
//   WHY THE VICTIM PAWN POINTER IS THE KEY. The death edge fires
//   inside CallAndCaptureNow, which already holds the victim's
//   characterPtr — and that is the SAME pointer ApplyDamage passes
//   as its Target parameter. So no identity resolution is needed
//   at either end; the two sides meet on a raw address.
//   A freed pawn pointer CAN be reused by a later spawn (this is
//   the same hazard mod_dino_folders.cpp's identity-change
//   detection exists for), which is why every entry also carries
//   the victim's steamId and is rejected at lookup time if it
//   doesn't match the player the death edge is for.
//   WHY THE WINDOW IS MEASURED HIT -> DEATH DETECTION, not
//   hit -> death. We cannot observe the actual moment of death,
//   only the first poll that sees health <= 0. That poll can be up
//   to dinoLiveUpdateIntervalMs late, so the design doc's 20s
//   combat window would effectively be 15s here. The configured
//   window (killfeed_attribution_window_ms, default 30s) is
//   deliberately generous to absorb that.
//   SCOPE. Person's own scoping: "who killed who, and how they
//   died" — flavour on the Dead Dinos panel plus an admin griefer
//   lookup. NOT a payout ledger. So there is no per-tick DoT
//   attribution, no weight capture, and no idempotency key: the
//   death edge is already edge-triggered and fires exactly once
//   per life (mod_dino_restore.cpp's st.wasDeadLastCapture).
//   "UNKNOWN CAUSE" MEANS UNKNOWN, NOT UNATTRIBUTED. Person's
//   instruction was "if they died for unknown REASONS leave it
//   'Unknown cause'" — which is about deaths nothing can explain,
//   not about every death with no killer. A starvation death has a
//   known reason sitting in the snapshot, so reporting it as
//   unknown was wrong, and was reported as such after the first
//   live test.
//   So: attribution first, then InferEnvironmentalCause on a
//   depleted vital, then kUnknownCause only when neither applies.
//   Covers all four depletable vitals — see DeathVitals for why
//   two of them are judged as a fraction and two against a floor.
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
#include <vector>

namespace ETUM::killfeed {

// One side of a fight, resolved at HIT time rather than at death time.
//
// Resolved eagerly and deliberately: by the time the death edge fires (up
// to 5s later) the attacker may have logged out, been destroyed, or had
// their pawn pointer reused, so nothing can be safely read off the
// attacker's memory then. Two FString reads per hit is the price of not
// having to.
struct Combatant {
    std::wstring steamId64;   // empty when this is an AI dinosaur, not a player
    std::wstring name;        // player name, or the species name for AI
    std::wstring species;     // resolved species ("Tyrannosaurus"), best effort
    bool         isPlayer = false;
};

// A cached "X last hit Y" fact, waiting for a death edge to claim it.
struct HitRecord {
    Combatant attacker;
    std::wstring victimSteamId64;   // guards against pawn-pointer reuse
    uint64_t     atTickMs = 0;      // GetTickCount64 at the hit
};

// What the death edge produces, whether or not attribution succeeded.
struct DeathRecord {
    uint64_t     atEpochMs = 0;
    std::wstring victimSteamId64;
    std::wstring victimName;
    std::wstring victimSpecies;
    std::wstring victimBaseName;     // dino_snapshots base name, so the admin lookup can point at a specific dino
    double       victimGrowth = 0.0;
    bool         attributed = false; // false => killer fields are empty and howDied is kUnknownCause
    Combatant    killer;
    std::string  howDied;            // exactly what lands in DinoFullSnapshot::howDied
};

// The string used for a death with no attributable killer AND no depleted
// vital to explain it. Person's own wording. This is now a genuine
// "nothing to report", not a catch-all — see InferEnvironmentalCause.
constexpr const char* kUnknownCause = "Unknown cause";

// ── Pre-death sampling ──────────────────────────────────────────────────
//
// CORRECTED. An earlier revision of this comment claimed bleed-outs went
// undetected because blood "recovers after death" and the post-mortem
// snapshot read it too late. That was wrong, and the real cause is worth
// stating plainly so nobody re-derives the wrong one:
//
//   BLOOD IS A SECOND HEALTH BAR. Reaching zero kills the dino outright
//   and does NOT drive health to zero. So the old health<=0 death test
//   never fired on a bleed-out at all — no death edge, no
//   MarkCurrentDinoDead, no death snapshot, no kill-feed row. The dino sat
//   "active" until the next respawn and was swept up by identity-change
//   detection instead.
//
// The fix for that lives in mod_dino_restore.cpp's death edge, which now
// triggers on EITHER bar reaching zero and records which one did — so a
// bleed-out is an OBSERVED cause of death, not an inferred one, and does
// not come through here at all.
//
// This sampling remains as a secondary signal for the case the edge cannot
// speak to: a death that is unattributed, was not a blood death, and has
// no depleted hunger/thirst/oxygen, but where the dino was visibly bleeding
// and losing blood at the last look. That is the weakest read this module
// offers and is ranked last accordingly.
//
// The post-mortem readings that DO survive the poll gap, for reference —
// the death snapshot is taken up to live_update_interval_ms (5s) after
// death, and which stats survive that had to be observed rather than
// reasoned about:
//   hunger / thirst — survive; still empty on the corpse.
//   oxygen          — survives; stays pinned at zero. Drowning reads
//                     correctly off the death snapshot alone.
//
// The peak is tracked because there is no MaxBlood offset — off:: in
// mod_dino_restore.h has Blood at 0x14C but nothing for its maximum.
// Rather than assume blood's max equals max health (tempting, since the
// two match at full, but that assumption has already been made here once
// and been wrong), the highest blood ever seen on this dino IS the
// denominator.
struct PreDeathVitals {
    bool     have      = false;  // false => no live sample (e.g. died within one poll of spawning)
    float    blood     = 0.f;    // blood at the last capture taken while alive
    float    bloodPeak = 0.f;    // highest blood ever seen this life — the self-calibrated denominator
    bool     bleeding  = false;  // any non-zero entry in bleedingDamages at that capture
    uint64_t ageMs     = 0;      // how long before the death edge that sample was taken
};

// Called from the capture loop for every capture where the dino is still
// ALIVE. Cheap: one map write per player per live_update_interval_ms.
void NoteLiveVitals(const std::wstring& steamId64, float blood, bool bleeding);

// Claims and removes this player's pre-death sample. Removing is
// deliberate, same reasoning as TakeLastHitter: the sample describes one
// life, and a stale one carried into the next life would calibrate the
// blood peak against the wrong dino.
bool TakePreDeathVitals(const std::wstring& steamId64, PreDeathVitals& out);

// The vitals read off the death snapshot, for explaining a death nobody
// gets credit for. All four are independent stats with distinct meanings
// (confirmed by the project owner, who knows the game's stat model).
//
// They can look aliased in a snapshot taken at full: in a real captured
// live_dino.json, blood was identical to health (1298.39) and oxygen was
// identical to stamina/maxStamina (928.182), to six significant figures.
// That is the MAXIMA coinciding — blood's pool is sized like health's and
// oxygen's like stamina's — not the fields reading each other. Do not
// re-derive "they must be aliased" from a full-health sample; that
// conclusion has already been drawn once and it was wrong.
//
// Only hunger and thirst carry their own max in the snapshot, so those two
// are judged as a FRACTION of max and the other two against a small
// absolute floor. See InferEnvironmentalCause.
struct DeathVitals {
    float hunger    = 0.f;
    float maxHunger = 0.f;
    float thirst    = 0.f;
    float maxThirst = 0.f;
    float oxygen    = 0.f;   // no max field exists — absolute threshold
    float blood     = 0.f;   // post-mortem reading, see PreDeathVitals below
    PreDeathVitals preDeath; // the last reading taken while still ALIVE
};

// Explains an unattributed death from a depleted vital, or returns an empty
// string when nothing is depleted — in which case the caller uses
// kUnknownCause.
//
// Runs ONLY when there is no killer to credit. A player who was starving
// when something ate them died to the thing that ate them, and the
// attribution already says so.
std::string InferEnvironmentalCause(const DeathVitals& vitals);

// ── Hit side (called from the ApplyDamage hook, game thread) ─────────────

// Reads steamId / player name / species off a live ATICharacterBase and
// fills `out`. Returns false only when the pointer isn't readable at all —
// an AI dinosaur is a SUCCESSFUL resolve with isPlayer=false, not a
// failure. Every read goes through mem::safeRead/readFStringW, so a bad
// pointer degrades to empty fields rather than faulting.
bool ResolveCombatant(uintptr_t charPtr, Combatant& out);

// Records that `attacker` hit the pawn at `victimCharPtr`. Overwrites any
// previous entry for that pawn — last hitter wins, per the design doc's own
// multi-attacker rule ("last direct hit wins; no payout split").
//
// victimSteamId64 must be the victim's OWN steam id, already resolved by
// the caller: the hook uses it to drop AI-on-AI and player-on-AI hits
// before they ever reach the cache, which is what keeps this map bounded to
// online players rather than every critter on the map.
void RecordHit(uintptr_t victimCharPtr, const std::wstring& victimSteamId64,
               const Combatant& attacker);

// Counts a hit the hook saw and deliberately did NOT cache, because the
// victim wasn't a player (every bite on a critter, and all AI-on-AI
// fighting). Purely a counter — but an important one, because "hitsRecorded
// is 0" and "hitsRecorded is 0 while hitsDropped climbs" are completely
// different diagnoses: the first says the hook never fires, the second says
// it fires fine and nobody has hit a player yet.
void NoteDroppedHit();

/// Counted at the very TOP of HookedApplyDamage, before any parameter is
/// decoded, and again if the FFrame/Locals decode fails.
///
/// These exist because "hitsRecorded=0 hitsDropped=0" was ambiguous in a
/// real log: the hook returning early on a failed Locals read touched
/// neither counter, so "the hook never runs" and "the hook runs but can't
/// read its parameters" were indistinguishable. They are completely
/// different faults — the first is a bad hook target, the second is a bad
/// offset or a changed signature.
void NoteHookEntry();
void NoteDecodeFailure();

// ── Death side (called from mod_dino_restore.cpp's death edge) ───────────

// Claims and REMOVES the cached hit for this pawn, if there is one that is
// still inside the attribution window and whose victimSteamId64 matches.
// Removing rather than peeking is deliberate: the death edge fires once per
// life, so a second claim on the same entry would mean a stale attribution
// on a reused pointer.
// Returns false when there is nothing attributable — the caller should then
// use kUnknownCause rather than guessing.
bool TakeLastHitter(uintptr_t victimCharPtr, const std::wstring& victimSteamId64,
                    HitRecord& out);

// The one place the "how died" sentence is composed, so the Dead Dinos
// detail view, the Dead Dinos row and the admin lookup can never disagree
// about wording. e.g. "Killed by Alice (Giganotosaurus)" or
// "Killed by a wild Deinosuchus".
std::string FormatHowDied(const HitRecord& hit);

/// player_data.json's displayName for a steam id, falling back to the id
/// itself so a row is never blank. Used at the death edge for BOTH sides of
/// the fight — see ResolveCombatant for why names are not read off the pawn.
std::string ResolvePlayerName(const std::wstring& steamId64);

/// Narrow -> wide for the name strings above. The project narrows and
/// widens these ASCII-shaped strings in several places already; this keeps
/// the killfeed's own conversions in one spot rather than open-coding a
/// std::wstring(s.begin(), s.end()) at each call site.
std::wstring ToWideName(const std::string& s);

// ── Second source: the game's own kill log ──────────────────────────────
//
// WHY BOTH. The ApplyDamage hook above is the primary source and works for
// the large majority of deaths. It has one confirmed gap: some AI attack
// paths never reach it, so an AI kill occasionally arrives with no cached
// hit at all — observed live, with hookEntries=0 for an entire run in which
// an Omniraptor demonstrably killed a player.
//
// The game writes a complete LogTheIsleKillData line for every death, and
// LogWatcher already tails that file. Parsing it costs one callback and
// covers exactly the gap. It does NOT replace the hook: the hook stays the
// default because it is what the project owner wanted and what has been working.
//
// PRECEDENCE at the death edge (mod_dino_restore.cpp):
//   1. Our own ApplyDamage attribution, if any.
//   2. The log's kill record, if any.
//   3. The depleted-vitals inference.
//   4. "Unknown cause".
//
// Note 2 outranks 3 deliberately. A real death was labelled "Bled out" by
// the vitals inference when the log showed an Omniraptor had killed them —
// a named killer from the game's own record beats a guess assembled from a
// corpse's leftover numbers every time.
struct LoggedKill {
    Combatant    killer;
    std::wstring victimName;   // as the game wrote it
};

// Called from LogWatcher's kill callback, on the logwatcher thread.
// Keyed by victim steam id — which, unlike a pawn pointer, cannot be
// recycled by a later spawn.
void RecordLoggedKill(const std::wstring& victimSteamId64, const LoggedKill& kill);

// Claims and removes this player's logged kill, if one arrived inside the
// attribution window. Returns false when there is none.
bool TakeLoggedKill(const std::wstring& victimSteamId64, LoggedKill& out);

// Composes the sentence for a killer from either source.
std::string FormatHowDiedFrom(const Combatant& killer);

// Appends one death to the server-wide kill log. Called for EVERY player
// dino death, attributed or not — an unattributed death is still evidence
// when an admin is looking at a pattern, and leaving it out would make the
// log silently disagree with the player's own Dead Dinos list.
void AppendDeath(const DeathRecord& rec);

// ── Admin griefer lookup ────────────────────────────────────────────────

// Which side of the fight `steamIdFilter` has to be on.
enum class QueryRole { Any, Killer, Victim };

// Reads the kill log back, newest first, capped at maxRows.
// An empty steamIdFilter means "no filter" — the most recent deaths on the
// server, which is the useful default view when an admin has no suspect yet.
std::vector<DeathRecord> QueryDeaths(const std::wstring& steamIdFilter,
                                     QueryRole role, size_t maxRows);

// ── Maintenance ─────────────────────────────────────────────────────────

// Drops cache entries older than the TTL. Safe to call often; cheap when
// there is nothing to drop. Called from the heartbeat rather than from the
// hook so eviction work never lands on a combat code path.
void SweepExpired();

// Diagnostic counters for the log line mod_main emits at startup and for
// "is this hook actually firing" questions in a live log.
struct Stats {
    uint64_t hookEntries    = 0;   // HookedApplyDamage ran at all
    uint64_t decodeFailures = 0;   // ran, but FFrame/Locals/Target wouldn't read
    uint64_t hitsRecorded = 0;
    uint64_t hitsDropped  = 0;   // hit seen, victim wasn't a player — not an error
    uint64_t deathsSeen   = 0;
    uint64_t deathsAttributed = 0;
    size_t   cacheSize    = 0;
};
Stats GetStats();

} // namespace ETUM::killfeed
