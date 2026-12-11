#pragma once
// ── In-game event point rewards ─────────────────────
//
// A fifth point-grant source, on top of the four in mod_companion_points.h
// (playtime, watch-time milestone, admin adjust, and AwardEventPoints
// itself which this file is the only caller of). Piggybacks on
// SnapshotCapture's own periodic per-player capture
// (mod_dino_restore.cpp's MaybeCaptureFromHeartbeat) rather than running
// its own timer — that function already reads every connected player's
// live growth/mutations/prime state on its own cadence, so this just
// compares each fresh DinoSnapshot against what was seen last time.
//
// Four reward types, matching the project's own scoping call. Each has its own RewardX/NotifyX FeatureId pair in
// feature_toggle.ini (mod_features.h) — Reward awards the points, Notify
// shows a message (with the "+N points" line only when Reward is also
// on), independently togglable. There is deliberately no reward/toggle
// for an ordinary slot1..4 fill at all — see the mutation-requirement
// bullet below for why, and the project's own explicit
// confirmation that this stays true.
//   - Growth milestones: every companion.ini growth_milestone_step
//     fraction crossed (default every 25%), EXCLUDING 100% itself.
//   - Full growth: reaching 100% growth — a separate, larger bonus, kept
//     distinct from an ordinary milestone as specified.
//   - Secret/quest mutation requirement unlock: 
//     a NEW entry appearing in mutationRequirements.unlockRequiredMutations
//     (e.g. Reniculate Kidneys, Traumatic Thrombosis) — NOT a slot1..4
//     change. The original design watched slot1..4 for this too, but the
//     game already hands out an ordinary mutation choice at every growth
//     stage — a slot changing at the same moment growth crosses a
//     milestone is normal and already covered by the growth reward above;
//     rewarding it again there was double-counting one event, not two.
//   - Prime achieved: not the moment isEligiblePrime first flips true
//     (which can still be a volatile, not-yet-locked-in recomputation
//     below 75% growth — see),
//     only once it's durable: growth >= 0.75 AND isEligiblePrime true,
//     the engine's own lock-in point.
//
// Tracking is in-memory only, keyed per (steamId64, live pawn address) —
// NOT persisted across a server restart, and deliberately so: a dino
// observed for the first time this session (no prior baseline) is only
// ever SEEDED, never retroactively rewarded for whatever state it's
// already in. Retroactively rewarding on first observation would make
// "restart the server" (or simply reconnect, which changes the pawn
// address) a way to repeatedly re-trigger every reward for the same
// already-prime, already-mutated, already-grown dino — the one thing this
// design exists to prevent. The cost of that choice is real too: a dino
// that WAS already rewarded once this session, then the server restarts,
// gets treated as brand new and silently re-seeds without a second award —
// accepted as the safer failure direction.
#include <string>
#include <cstdint>

namespace ETUM::dino_restore { struct DinoFullSnapshot; }

namespace ETUM {

// Called from MaybeCaptureFromHeartbeat right after a snapshot is
// successfully captured — see mod_dino_restore.cpp's own call site. Safe
// to call every capture tick; each individual reward type only fires on
// an actual crossed threshold or a genuinely new value, never repeatedly
// for an unchanged state. Called unconditionally now —
// each of the four types below (growth milestone, full growth, mutation
// requirement unlock, prime achieved) checks its own RewardX/NotifyX
// FeatureId pair internally (mod_features.h), replacing the old single
// companion.ini event_rewards_enabled blanket switch. Reward awards the
// points; Notify shows a message (including the "+N points" line only
// when Reward is also on) — either can be on independently of the other.
void CheckEventRewards(const std::wstring& steamId64, uintptr_t pawnPtr,
    const ETUM::dino_restore::DinoFullSnapshot& snap);

// Vitals/nutrient LOW warnings — notification only,
// no points; a heads-up, not an achievement. Deliberately a SEPARATE
// function from CheckEventRewards, and called unconditionally: this must
// work even when every reward type above is off. Gated
// by FeatureId::VitalsWarnings (global) plus a per-vital sub-toggle each
// (VitalsWarningHunger/Thirst/Oxygen/Blood/Nutrient) — replaced the old
// single companion.ini vitalsWarningEnabled, as specified
// to split further while keeping a global switch on top.
//
// Two-tier hysteresis per vital (hunger, thirst, oxygen, blood, and one
// combined "nutrient" reading): warns once at vitalsWarningHighPct
// (e.g. 25%), again at vitalsWarningLowPct (e.g. 10%) if it drops that
// far without recovering, and re-arms (both tiers) only once the vital
// climbs back above vitalsWarningHighPct — so grazing near one tier
// doesn't spam every capture, but a second real dip still notifies.
//
// Hunger/thirst use their own captured max (maxHunger/maxThirst).
// Oxygen, blood, and the three nutrients (carb/protein/lipid) have no
// captured max anywhere in DinoFullSnapshot, and — per the project's own
// correction — a single fixed constant would be wrong regardless, since
// max capacity scales per-dino. All five instead use a self-calibrated
// per-life peak (highest value this specific dino has shown so far this
// life, tracked in DinoRewardState), mirroring mod_killfeed.h's existing
// PreDeathVitals.bloodPeak — the same problem, already solved there.
// "Nutrient" is reported as the BEST of the three (max of carb/protein/
// lipid, each against its own peak) as specified: two of the
// three can hit zero with no in-game penalty, only all three hitting zero
// is punished, so the warning should track whichever one is healthiest,
// not an average.
void CheckVitalsWarnings(const std::wstring& steamId64, uintptr_t pawnPtr,
    const ETUM::dino_restore::DinoFullSnapshot& snap);

// Prime condition (bPrimeCondition1..10) swap notifications. [Fix,
// Gated by FeatureId::PrimeConditionNotifications (global)
// plus a per-slot sub-toggle each (PrimeCondition1..10) — replaced the
// old single companion.ini primeConditionNotificationsEnabled, same split
// as the vitals warnings above. Reports each of the 10 individual
// condition flags flipping, NOT the aggregate isEligiblePrime
// (CheckEventRewards's own prime-achieved block above already covers
// that). Called unconditionally at the call site, same pattern as
// CheckVitalsWarnings.
//
// As specified: a condition already true on
// this life's FIRST observation is seeded silently, never notified —
// only an actual swap (observed false, then later observed true, or vice
// versa) notifies. A gain always notifies; a loss (true->false) only
// notifies while snap.growth < 0.75, matching the project's own uploaded
// community prime-requirements guide: conditions lock
// in and get evaluated at the 75% growth mark, so a flag changing after
// that point doesn't affect anything and would just be noise. Messages
// are plain statements of fact as specified — no
// "gained"/"lost" wording (e.g. "Became Infertile", not "Lost Fertility
// Condition"). See mod_event_rewards.cpp's own kPrimeConditionLabels
// table for the per-slot wording and its sourcing.
void CheckPrimeConditions(const std::wstring& steamId64, uintptr_t pawnPtr,
    const ETUM::dino_restore::DinoFullSnapshot& snap);

} // namespace ETUM
