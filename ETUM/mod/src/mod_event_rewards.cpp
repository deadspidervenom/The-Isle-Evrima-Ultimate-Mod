#include "mod_event_rewards.h"
#include "mod_dino_restore.h"
#include "mod_companion_points.h"
#include "mod_companion_config.h"
#include "mod_notifications.h"
#include "mod_features.h"
#include "mod_custom_prime.h"
#include "mod_logger.h"

#include <unordered_map>
#include <mutex>
#include <sstream>
#include <iomanip>
#include <vector>
#include <string>
#include <array>

using ETUM::dino_restore::DinoFullSnapshot;

namespace ETUM {

namespace {

// Two-tier hysteresis state for one vital — see CheckVitalsWarnings.
// warnedHigh alone means the high-tier notification already fired and
// hasn't re-armed; warnedLow implies warnedHigh (the low tier is strictly
// past the high one) but both are tracked so re-arming is a single "back
// above the high threshold" check rather than two.
struct VitalHysteresis {
    bool warnedHigh = false;
    bool warnedLow  = false;
};

// Per (steamId64, live pawn) tracked baseline — see mod_event_rewards.h's
// own header comment for why this is in-memory/per-session only, and why
// a first-ever observation seeds silently rather than retroactively
// rewarding whatever state the dino is already in.
struct DinoRewardState {
    bool  seeded = false;
    float lastGrowth = 0.0f;
    bool  primeAwarded = false;
    // Secret/quest mutation requirement names already seen this life —
    // see this file's own header comment for why this replaced watching
    // slot1..4 directly .
    std::vector<std::string> lastUnlockedRequirements;

    // Vitals warning tracking. Peaks are the
    // self-calibrated "highest seen this life" denominator for the three
    // vitals with no captured max — see this file's own header comment
    // and mod_killfeed.h's PreDeathVitals.bloodPeak for the precedent.
    // Left at 0 until the first real (>0) reading seeds them, so a dino
    // observed mid-life at partial vitals doesn't lock in a permanently
    // wrong (too-low) ceiling from that first capture alone — each peak
    // still only ever grows from there, same as bloodPeak.
    float oxygenPeak  = 0.0f;
    float bloodPeak   = 0.0f;
    float carbPeak    = 0.0f;
    float proteinPeak = 0.0f;
    float lipidPeak   = 0.0f;

    VitalHysteresis hunger, thirst, oxygen, blood, nutrient;

    // Prime condition (bPrimeCondition1..10) swap tracking — index i is
    // cond(i+1). Seeded (not notified) on first observation in whichever
    // of the three Check* functions sees this life first — see each
    // one's own seeding block. See mod_event_rewards.h's own header
    // comment on CheckPrimeConditions for the full swap/loss-gating rule.
    std::array<bool, 10> lastPrimeConditions{};
};

std::mutex g_mtx;
std::unordered_map<std::wstring, DinoRewardState> g_state;

// (steamId64, pawnPtr) composite key — avoids needing a custom hash/equal
// for a pair type for what's a small, low-churn map.
std::wstring MakeKey(const std::wstring& steamId64, uintptr_t pawnPtr)
{
    std::wostringstream oss;
    oss << steamId64 << L"|" << std::hex << pawnPtr;
    return oss.str();
}

// Self-calibrated max for a vital with no captured cap — see this file's
// own header comment and mod_killfeed.h's PreDeathVitals.bloodPeak for
// the precedent this mirrors. `peak` only ever grows; returns current/peak
// AFTER updating it. Peak still at 0 (nothing real observed yet, or the
// first-ever reading was itself 0) reads as fraction 1.0 — "full" — so a
// vital never falsely trips a low-tier warning before it has a real
// baseline to be measured against.
float UpdatePeakAndGetFraction(float& peak, float current)
{
    if (current > peak) peak = current;
    if (peak <= 0.0f) return 1.0f;
    return current / peak;
}

// Two-tier hysteresis for one vital: fires the high
// tier once when the fraction first drops to/below vitalsWarningHighPct,
// fires the low tier once if it then drops to/below vitalsWarningLowPct
// without recovering, and re-arms BOTH only once the fraction climbs back
// above vitalsWarningHighPct — so a dino grazing right at one tier doesn't
// get a fresh notification on every single capture, but a genuine second
// dip still notifies again.
void ApplyVitalHysteresis(VitalHysteresis& st, float fraction, double highPct, double lowPct,
    const wchar_t* label, std::vector<std::wstring>& lines)
{
    if (fraction > highPct) {
        st.warnedHigh = false;
        st.warnedLow  = false;
        return;
    }
    if (fraction <= lowPct) {
        if (!st.warnedLow) {
            st.warnedHigh = true; // implied by the low tier, kept explicit
            st.warnedLow  = true;
            lines.push_back(std::wstring(L"Critical: your dino's ") + label + L" is critically low!");
        }
        return;
    }
    if (!st.warnedHigh) {
        st.warnedHigh = true;
        lines.push_back(std::wstring(L"Warning: your dino's ") + label + L" is getting low.");
    }
}

// Shared by all three Check* functions' first-observation seed blocks —
// each of them can independently be the first to see a given life
// (depending which companion.ini toggles are on), so each must be able
// to seed this array fully on its own rather than assuming one of the
// others already ran. See mod_event_rewards.h's CheckPrimeConditions
// comment for the swap-only/no-retroactive-notify rule this exists for.
void SeedPrimeConditions(std::array<bool, 10>& out, const DinoFullSnapshot& snap)
{
    const auto& p = snap.eligiblePrime;
    out = { p.cond1, p.cond2, p.cond3, p.cond4, p.cond5,
             p.cond6, p.cond7, p.cond8, p.cond9, p.cond10 };
}

} // namespace

void CheckEventRewards(const std::wstring& steamId64, uintptr_t pawnPtr, const DinoFullSnapshot& snap)
{
    using ETUM::features::FeatureId;
    using ETUM::features::g_features;

    // No longer gated on FeatureId::Points alone (or the
    // old companion.ini eventRewardsEnabled, removed) — each of the four
    // types below now checks its OWN Reward/Notify pair, which already
    // requires Points (for Reward) or just SnapshotCapture (for Notify)
    // via their own dependency edges (mod_features.cpp). A blanket early
    // return here would incorrectly block Notify-only operation on a
    // server that has the Points ledger itself off entirely.
    const auto& cfg = ETUM::companion::g_companionCfg;
    const std::wstring key = MakeKey(steamId64, pawnPtr);

    // Copy out whatever needs to happen once the lock is released — award
    // calls do their own locking (PointsCache, PlayerStore's write queue,
    // etc.) and a companion-server push, none of which should run while
    // holding g_mtx.
    struct PendingAward {
        const char* source; int64_t amount; std::wstring message;
        bool awardPoints; bool showNotification;
    };
    std::vector<PendingAward> pending;

    {
        std::lock_guard<std::mutex> lk(g_mtx);
        DinoRewardState& st = g_state[key];

        if (!st.seeded) {
            // First observation of this (player, dino life) — seed the
            // baseline only. See this file's own header comment for why
            // this never retroactively rewards.
            st.seeded = true;
            st.lastGrowth = snap.growth;
            st.primeAwarded = false;
            st.lastUnlockedRequirements = snap.mutationRequirements.unlockRequiredMutations;
            SeedPrimeConditions(st.lastPrimeConditions, snap);
            return;
        }

        // ── Growth milestones (excluding 100%, handled separately below) ──
        {
            bool reward = g_features.IsEnabled(FeatureId::RewardGrowthMilestone);
            bool notify = g_features.IsEnabled(FeatureId::NotifyGrowthMilestone);
            if (cfg.growthMilestoneStep > 0.0) {
                int oldBucket = (int)(st.lastGrowth / cfg.growthMilestoneStep);
                int newBucket = (int)(snap.growth / cfg.growthMilestoneStep);
                // Cap at whatever bucket sits just below 100% — the 1.0
                // bucket itself is the full-growth bonus's job, not an
                // ordinary milestone landing exactly on it too.
                int maxOrdinaryBucket = (int)(0.999999 / cfg.growthMilestoneStep);
                if (newBucket > maxOrdinaryBucket) newBucket = maxOrdinaryBucket;
                if (newBucket > oldBucket && snap.growth < 1.0f && (reward || notify)) {
                    int crossed = newBucket - oldBucket;
                    int64_t amount = reward ? (int64_t)crossed * cfg.pointsPerGrowthMilestone : 0;
                    std::wstring msg = L"Your dino reached " + std::to_wstring((int)(snap.growth * 100)) + L"% growth!";
                    if (reward && amount > 0) msg += L" +" + std::to_wstring(amount) + L" points.";
                    pending.push_back({ "event:growth_milestone", amount, msg, reward, notify });
                }
            }
        }

        // ── Full growth bonus ──────────────────────────────────────────────
        {
            bool reward = g_features.IsEnabled(FeatureId::RewardFullGrowth);
            bool notify = g_features.IsEnabled(FeatureId::NotifyFullGrowth);
            if ((reward || notify) && st.lastGrowth < 1.0f && snap.growth >= 1.0f) {
                int64_t amount = reward ? cfg.pointsForFullGrowth : 0;
                std::wstring msg = L"Your dino reached full growth!";
                if (reward && amount > 0) msg += L" +" + std::to_wstring(amount) + L" bonus points.";
                pending.push_back({ "event:full_growth", amount, msg, reward, notify });
            }
        }

        // ── Mutation unlocks ────────────────────────────────────────────────
        // Ordinary growth-stage mutation choices
        // (slot1..4) are NEVER rewarded or notified — see this file's own
        // header comment for why that double-counted the growth reward
        // above, and the project's own explicit confirmation of
        // this. There is deliberately no FeatureId/toggle for it at all.
        // Only a NEW entry in mutationRequirements.unlockRequiredMutations
        // counts: the secret/quest-gated mutations (Reniculate Kidneys,
        // Traumatic Thrombosis, etc.), which don't otherwise correlate
        // with a growth milestone.
        {
            bool reward = g_features.IsEnabled(FeatureId::RewardMutationRequirementUnlock);
            bool notify = g_features.IsEnabled(FeatureId::NotifyMutationRequirementUnlock);
            const auto& newReqs = snap.mutationRequirements.unlockRequiredMutations;
            if (reward || notify) {
                for (const auto& name : newReqs) {
                    if (name.empty()) continue;
                    bool hadBefore = false;
                    for (const auto& old : st.lastUnlockedRequirements) {
                        if (old == name) { hadBefore = true; break; }
                    }
                    if (!hadBefore) {
                        std::wstring nameW(name.begin(), name.end()); // mutation names are ASCII identifiers
                        int64_t amount = reward ? cfg.pointsPerMutationRequirementUnlock : 0;
                        std::wstring msg = L"New mutation unlocked: " + nameW + L"!";
                        if (reward && amount > 0) msg += L" +" + std::to_wstring(amount) + L" points.";
                        pending.push_back({ "event:mutation_requirement_unlock", amount, msg, reward, notify });
                    }
                }
            }
            // Tracking always advances regardless of reward/notify state —
            // otherwise turning either back on mid-life would retroactively
            // fire for every requirement unlocked while both were off.
            st.lastUnlockedRequirements = newReqs;
        }

        // ── Prime achieved (durable, not just momentarily eligible) ────────
        // Per : isEligiblePrime
        // is a live recomputation until growth crosses 0.75, at which
        // point the engine locks it in. Below that growth threshold a
        // true reading can still flip back to false on the next tick, so
        // only growth >= 0.75 AND isEligiblePrime true counts as
        // "achieved" here — not the first tick isEligiblePrime happens to
        // read true.
        {
            bool reward = g_features.IsEnabled(FeatureId::RewardPrimeAchieved);
            bool notify = g_features.IsEnabled(FeatureId::NotifyPrimeAchieved);
            if (!st.primeAwarded && snap.growth >= 0.75f && snap.eligiblePrime.isEligiblePrime) {
                // Latches regardless of reward/notify — the achievement
                // moment itself only happens once; a toggle flipped back
                // on later mid-life should not retroactively pay/notify
                // for a moment that already passed.
                st.primeAwarded = true;
                if (reward || notify) {
                    int64_t amount = reward ? cfg.pointsForPrimeAchieved : 0;
                    std::wstring msg = L"Your dino achieved Prime status!";
                    if (reward && amount > 0) msg += L" +" + std::to_wstring(amount) + L" points.";
                    pending.push_back({ "event:prime_achieved", amount, msg, reward, notify });
                }
            }
        }

        st.lastGrowth = snap.growth;
    }

    for (const auto& award : pending) {
        if (award.awardPoints && award.amount > 0) {
            int64_t newBal = ETUM::companion::AwardEventPoints(steamId64, award.source, award.amount);
            LOG_BASIC("[EventRewards] %ls: %s +%lld -> balance %lld",
                steamId64.c_str(), award.source, (long long)award.amount, (long long)newBal);
        }
        if (award.showNotification) {
            ShowNotification(steamId64, award.message);
        }
    }
}

namespace {

// Wraps ApplyVitalHysteresis so hysteresis STATE always
// advances (into a local scratch vector) regardless of whether this
// particular vital's own sub-toggle is on, and only copies into the real
// output when it is. Keeps peak-tracking/hysteresis state fresh even
// while disabled, so re-enabling a vital mid-life doesn't immediately
// fire a notification for a transition that happened while it was off —
// same "always track, conditionally surface" principle as the
// reward/notify split in CheckEventRewards above.
void MaybeWarnVital(bool enabled, VitalHysteresis& st, float fraction, double highPct, double lowPct,
    const wchar_t* label, std::vector<std::wstring>& outLines)
{
    std::vector<std::wstring> local;
    ApplyVitalHysteresis(st, fraction, highPct, lowPct, label, local);
    if (!enabled) return;
    for (auto& l : local) outLines.push_back(std::move(l));
}

} // namespace

void CheckVitalsWarnings(const std::wstring& steamId64, uintptr_t pawnPtr, const DinoFullSnapshot& snap)
{
    using ETUM::features::FeatureId;
    using ETUM::features::g_features;

    // FeatureId::VitalsWarnings (global) — each
    // individual vital below has its own sub-toggle, which already
    // requires this one via its own dependency edge (mod_features.cpp),
    // so this one check here is enough to short-circuit all five at once
    // when the whole thing is off; no need to also check it per-vital.
    if (!g_features.IsEnabled(FeatureId::VitalsWarnings)) return;

    const auto& cfg = ETUM::companion::g_companionCfg;

    // Same (steamId64, pawnPtr) per-life map/key as CheckEventRewards —
    // both functions are called back-to-back off the same capture at the
    // same call site, so they share one DinoRewardState per life rather
    // than tracking the same life twice.
    const std::wstring key = MakeKey(steamId64, pawnPtr);
    std::vector<std::wstring> lines;

    {
        std::lock_guard<std::mutex> lk(g_mtx);
        DinoRewardState& st = g_state[key];

        if (!st.seeded) {
            // Mirrors CheckEventRewards's own first-observation seeding
            // (same reasoning: never retroactively warn on whatever
            // state a dino is already in when first observed). This
            // duplicates that seeding rather than assuming
            // CheckEventRewards already ran first — every reward type in
            // CheckEventRewards could independently be off while vitals
            // warnings are on, in which case CheckEventRewards's own
            // seeding branch may never do anything useful here, and this
            // life must not sit half-seeded.
            st.seeded = true;
            st.lastGrowth = snap.growth;
            st.primeAwarded = false;
            st.lastUnlockedRequirements = snap.mutationRequirements.unlockRequiredMutations;
            st.oxygenPeak  = snap.oxygen;
            st.bloodPeak   = snap.blood;
            st.carbPeak    = snap.nutrients.carbValue;
            st.proteinPeak = snap.nutrients.proteinValue;
            st.lipidPeak   = snap.nutrients.lipidValue;
            SeedPrimeConditions(st.lastPrimeConditions, snap);
            return;
        }

        // Hunger/thirst have their own captured max — no peak needed.
        if (snap.maxHunger > 0.0f) {
            float frac = snap.hunger / snap.maxHunger;
            MaybeWarnVital(g_features.IsEnabled(FeatureId::VitalsWarningHunger), st.hunger, frac,
                cfg.vitalsWarningHighPct, cfg.vitalsWarningLowPct, L"hunger", lines);
        }
        if (snap.maxThirst > 0.0f) {
            float frac = snap.thirst / snap.maxThirst;
            MaybeWarnVital(g_features.IsEnabled(FeatureId::VitalsWarningThirst), st.thirst, frac,
                cfg.vitalsWarningHighPct, cfg.vitalsWarningLowPct, L"thirst", lines);
        }

        // Oxygen/blood: no captured max anywhere — self-calibrated
        // per-life peak instead (see UpdatePeakAndGetFraction). Peak
        // update always runs, same reasoning as MaybeWarnVital's own
        // comment — a peak frozen while disabled would be stale once
        // re-enabled.
        {
            float frac = UpdatePeakAndGetFraction(st.oxygenPeak, snap.oxygen);
            MaybeWarnVital(g_features.IsEnabled(FeatureId::VitalsWarningOxygen), st.oxygen, frac,
                cfg.vitalsWarningHighPct, cfg.vitalsWarningLowPct, L"oxygen", lines);
        }
        {
            float frac = UpdatePeakAndGetFraction(st.bloodPeak, snap.blood);
            MaybeWarnVital(g_features.IsEnabled(FeatureId::VitalsWarningBlood), st.blood, frac,
                cfg.vitalsWarningHighPct, cfg.vitalsWarningLowPct, L"blood", lines);
        }

        // Nutrients: BEST (highest fraction) of carb/protein/lipid, each
        // against its own self-calibrated peak — per the project's own
        // rule that two of the three can hit zero with no in-game
        // penalty and only all three hitting zero is punished, so the
        // warning should track whichever one is healthiest, not an
        // average. See this file's own header comment.
        {
            float carbFrac    = UpdatePeakAndGetFraction(st.carbPeak,    snap.nutrients.carbValue);
            float proteinFrac = UpdatePeakAndGetFraction(st.proteinPeak, snap.nutrients.proteinValue);
            float lipidFrac   = UpdatePeakAndGetFraction(st.lipidPeak,   snap.nutrients.lipidValue);
            float bestFrac = carbFrac;
            if (proteinFrac > bestFrac) bestFrac = proteinFrac;
            if (lipidFrac   > bestFrac) bestFrac = lipidFrac;
            MaybeWarnVital(g_features.IsEnabled(FeatureId::VitalsWarningNutrient), st.nutrient, bestFrac,
                cfg.vitalsWarningHighPct, cfg.vitalsWarningLowPct, L"nutrients", lines);
        }
    }

    for (const auto& line : lines) {
        LOG_BASIC("[EventRewards] %ls: vitals warning -> %ls", steamId64.c_str(), line.c_str());
        ShowNotification(steamId64, line);
    }
}

namespace {

// One entry per engine condition slot (index 0 = cond1/bPrimeCondition1,
// ... index 9 = cond10/bPrimeCondition10). nullptr = tracked (state still
// updates so a later real swap is detected correctly) but never
// notified in that direction — used for the eight "locks in, shouldn't
// realistically flip" slots' loss side (as specified:
// "leave it generic, have SOMETHING in case it somehow does flip" — so
// those DO have loss text, just not gain text they'd never need since a
// slot can only go false in the first place after having gone true) and
// for slot 10 in BOTH directions (species-gated, not something a player
// does — person's own call: "tracking alone is fine", no message either
// way).
//
// Source: a community mutation guide's own slot mapping
// was explicitly observational/partial (only 1,3,7,8,9,10 had any
// guessed meaning, and even those unconfirmed). A community
// prime-requirements guide (mid-2026) supplied the confirmed meaning and the
// exact wording for every slot — that upload is the source for this
// table, not the older reference doc. Per that guide, conditions 1-6
// and 9 "lock in when completed" (an active thing the player did, once,
// for the life) and condition 10 is a passive species check — only 7
// (fertility) and 8 (muscle spasms) are genuine avoidance conditions
// that can realistically go either direction during a life.
struct PrimeConditionLabel {
    const wchar_t* gainMessage;
    const wchar_t* lossMessage;
};

static const PrimeConditionLabel kPrimeConditionLabels[10] = {
    /* cond1  Visit Sanctuary as Juvenile   */ { L"Visited Sanctuary",              L"Sanctuary Visit No Longer Counted" },
    /* cond2  Get Nested In                 */ { L"Was Nested In",                  L"Nested-In Status No Longer Counted" },
    /* cond3  Perfect Diet                  */ { L"Achieved a Perfect Diet",        L"Diet Became Unbalanced" },
    /* cond4  Visit Mass Migration Zone     */ { L"Visited a Mass Migration Zone",  L"Mass Migration Visit No Longer Counted" },
    /* cond5  Visit 2 Migration Zones       */ { L"Visited 2 Migration Zones",      L"Second Migration Zone No Longer Counted" },
    /* cond6  Visit 4 Patrol Zones          */ { L"Visited 4 Patrol Zones",         L"Fourth Patrol Zone No Longer Counted" },
    /* cond7  Never Infertile (avoidance)   */ { L"Regained Fertility",             L"Became Infertile" },
    /* cond8  Never Muscle Spasms (avoid.)  */ { L"Muscle Spasms Subsided",         L"Developed Muscle Spasms" },
    /* cond9  Reach Subadult                */ { L"Reached Subadult",               nullptr },
    /* cond10 Qualifying small species      */ { nullptr,                          nullptr },
};

} // namespace

void CheckPrimeConditions(const std::wstring& steamId64, uintptr_t pawnPtr, const DinoFullSnapshot& snap)
{
    using ETUM::features::FeatureId;
    using ETUM::features::g_features;

    // FeatureId::PrimeConditionNotifications (global) —
    // each of the 10 per-slot sub-toggles below already requires this one
    // via its own dependency edge (mod_features.cpp), so this single
    // check is enough to short-circuit all ten at once when the whole
    // thing is off.
    if (!g_features.IsEnabled(FeatureId::PrimeConditionNotifications)) return;

    const std::wstring key = MakeKey(steamId64, pawnPtr);
    std::vector<std::wstring> lines;

    {
        std::lock_guard<std::mutex> lk(g_mtx);
        DinoRewardState& st = g_state[key];

        if (!st.seeded) {
            // Mirrors the other two Check* functions' own seeding — see
            // SeedPrimeConditions's own comment for why each function
            // must be able to seed this independently.
            st.seeded = true;
            st.lastGrowth = snap.growth;
            st.primeAwarded = false;
            st.lastUnlockedRequirements = snap.mutationRequirements.unlockRequiredMutations;
            SeedPrimeConditions(st.lastPrimeConditions, snap);
            return;
        }

        const bool current[10] = {
            snap.eligiblePrime.cond1, snap.eligiblePrime.cond2, snap.eligiblePrime.cond3,
            snap.eligiblePrime.cond4, snap.eligiblePrime.cond5, snap.eligiblePrime.cond6,
            snap.eligiblePrime.cond7, snap.eligiblePrime.cond8, snap.eligiblePrime.cond9,
            snap.eligiblePrime.cond10,
        };
        // Index i's sub-toggle — see mod_features.h's own comment on
        // these for the slot-number-to-meaning mapping.
        static const FeatureId kSlotFeature[10] = {
            FeatureId::PrimeCondition1, FeatureId::PrimeCondition2, FeatureId::PrimeCondition3,
            FeatureId::PrimeCondition4, FeatureId::PrimeCondition5, FeatureId::PrimeCondition6,
            FeatureId::PrimeCondition7, FeatureId::PrimeCondition8, FeatureId::PrimeCondition9,
            FeatureId::PrimeCondition10,
        };

        for (int i = 0; i < 10; ++i) {
            const bool was = st.lastPrimeConditions[i];
            const bool now = current[i];
            // State always advances below regardless of this slot's own
            // toggle — same "always track, conditionally surface"
            // principle as CheckVitalsWarnings's MaybeWarnVital, so
            // re-enabling a slot mid-life doesn't miss/misfire on a swap
            // that happened while it was off (it just never gets a
            // notification for that specific missed swap, same as any
            // other disabled-at-the-time transition elsewhere in this
            // file).
            if (was != now && g_features.IsEnabled(kSlotFeature[i])) {
                // A slot with a custom task uses that task's wording instead of
                // the game's own condition text.
                const bool custom6 = ETUM::custom_prime::SlotActive((int)i);
                if (now) {
                    // Gain — always notifies (no growth gate; as specified this only applies to losses).
                    if (custom6)
                        lines.push_back(ETUM::custom_prime::SlotName((int)i));
                    else if (kPrimeConditionLabels[i].gainMessage)
                        lines.push_back(kPrimeConditionLabels[i].gainMessage);
                } else {
                    // Loss — only notifies below the 75% growth mark, per
                    // the project's own rule and the community guide's own
                    // "locks in and gets evaluated at 75%" timing: a flag
                    // changing after that point doesn't affect anything.
                    if (snap.growth < 0.75f) {
                        if (custom6) {
                            // A completed custom task is never taken back, so
                            // there is normally no loss wording.
                            if (ETUM::custom_prime::LossMessage()[0])
                                lines.push_back(ETUM::custom_prime::LossMessage());
                        }
                        else if (kPrimeConditionLabels[i].lossMessage)
                            lines.push_back(kPrimeConditionLabels[i].lossMessage);
                    }
                }
            }
            st.lastPrimeConditions[i] = now;
        }
    }

    for (const auto& line : lines) {
        LOG_BASIC("[EventRewards] %ls: prime condition -> %ls", steamId64.c_str(), line.c_str());
        ShowNotification(steamId64, line);
    }
}

} // namespace ETUM
