#pragma once
// ============================================================
// PURPOSE: Feature toggle architecture — "Core Features"
//          vs. "Features". Presence Tracking, the Chat Hook, and the TCP
//          Server and the Companion Server are the FOUR core-tier roots;
//          everything else (channel
//          routing, MySQL storage, RCON) hangs off one or
//          more of those roots and must be logged explicitly when a
//          dependency forces it off rather than failing silently.
//
// Notes:
//   This header only defines the enum/registry/query surface.
//   Root- and dependent-level ENABLE INTENT still comes from the
//   existing per-subsystem config flags already in InjConfig (e.g.
//   g_cfg.rconEnabled, g_cfg.routingEnabled,
//   plus the three new core-root toggles in mod_config.h's
//   [features] section). FeatureManager's job is purely to combine
//   "what the operator asked for" with "what its dependencies allow"
//   into an EFFECTIVE enabled state, and to log clearly whenever
//   those two disagree — it does not own or replace any config flag.
//   Dependency edges (DependencyTable() in mod_features.cpp) are
//   this project's own explicit design decision, not something
//   dictated verbatim by the bugfix plan beyond "everything else
//   hangs off one of the three roots" — see the table's own
//   comments for the reasoning behind each edge.
//   Call Resolve() once after config load (mod_main.cpp, right
//   after loadConfig()) and again after any hot-reload path that
//   could change a root's raw-wanted state. Every call site that
//   currently gates behavior on a raw InjConfig bool directly
//   (g_cfg.rconEnabled, g_cfg.routingEnabled,
//   the chat-hook install, TcpServer::start, SetAdminCred hook
//   install) should be migrated to check
//   g_features.IsEnabled(FeatureId::X) instead over time — this is
//   groundwork; see mod_main.cpp for the first three (core-root)
//   call sites already wired as of this change.
// ============================================================

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ETUM::features {

// ── Feature identifiers ───────────────────────────────────────────────────
enum class FeatureId : uint8_t {
    // ── Core-tier roots ───────────────────────────────────────
    PresenceTracking = 0,   // SetAdminCred hook + PresenceRegistry
    ChatHook,               // UpdateChat / GetChatMessage (whichever is configured)
    TcpServer,              // IOCP TCP server (USERPRESENT/GETCONFIG/GETPOS/HEARTBEAT)

    // FOURTH CORE ROOT, added because the registry had drifted
    // badly: it knew about ten features, all from the VOIP-plan era, while
    // roughly sixteen subsystems built since were absent entirely.
    //
    // The companion server is a root, not a dependent. It is a SEPARATE
    // IOCP server from TcpServer above — TcpServer serves the Mumble
    // plugin, this serves the desktop app — and almost every player- or
    // admin-facing feature is unreachable without it.
    CompanionServer,

    // ── Dependent features — see DependencyTable() in mod_features.cpp ────
    ChannelRouting,             // config.ini [channels] routing_enabled
    MySQLMirroring,             // feature_toggle.ini mysql_mirroring. EXPERIMENTAL: tested, but not extensively.
    RCON,                       // config.ini [rcon] rcon_enabled

    // ── Everything built since the registry was written ──────
    // Listed so the dependency cascade covers them and so this enum is a
    // truthful inventory of what the mod does. Entries marked (no toggle)
    // have no config flag of their own yet — their raw-wanted is hardcoded
    // true, so the registry currently gives them the DEPENDENCY cascade and
    // its logging but not operator control. Closing that gap is what Core
    // Principle 1 ("everything is optional") still wants; see
    // .
    SnapshotCapture,        // (no toggle) periodic dino capture — the root of storage/restore
    DinoStorage,            // (no toggle) store/load pipeline + slot caps
    DinoRestore,            // (no toggle) admin restore + gift destination
    Skins,                  // companion.ini [skins] — presets, custom skins, auto-apply
    AnimatedSkins,          // animated skin presets — the animator thread + the unlock/toggle commands; needs Skins
    Points,                 // (no toggle) playtime + watch accrual, ledger
    PointShop,              // (no toggle) spending points
    ContentCreators,        // (no toggle) affiliate roster, watch tracking, OAuth chat
    KillFeed,               // companion.ini [killfeed] enabled
    // Map — new parent over the five map sub-features below,
    // as specified ("every feature and unique
    // function should be able to be toggled off on its own or as a
    // whole"). Turning this off forces all five off via the normal
    // cascade; each can also be turned off individually while this stays
    // on. MapSpecies is new here too — it previously had a raw config
    // flag (mapSpeciesModeEnabled) but no FeatureId at all, so
    // feature_toggle.ini could never actually control it.
    Map,                    // parent — whole map on/off
    MapZones,               // companion.ini [map] zones_enabled
    MapHeatmap,             // companion.ini [map] heatmap
    MapParty,               // companion.ini [map] party mode
    MapSpecies,             // companion.ini [map] mapSpeciesModeEnabled — species color-coding mode
    Waypoints,              // companion.ini [map] waypoints
    LogRelay,               // (no toggle) live server-log relay to admin clients
    Bans,                   // (no toggle) ban list enforcement
    // AntiCheat REMOVED from this registry — the project owner's
    // own explicit call was that IP-match anti-cheat must be a compile-time
    // decision (hardcoded constant, requires a rebuild to change), NOT a
    // runtime ini toggle at all, so an ini edit alone can never disable it.
    // See mod_companion_credentials.cpp's kAntiCheatIpMatchEnabled.
    VOIP,                   // companion.ini voip_enabled — Mumble-facing feature set

    // ── Sub-toggles for features breakable into parts ──
    // As specified: any feature that can be split
    // into distinct player/admin-facing actions gets its own toggle per
    // action, in ADDITION to (not instead of) the feature's own overall
    // toggle above — turning the parent off still forces every child off
    // via the normal dependency cascade; these let an operator turn off
    // ONE part while leaving the rest of the parent feature on.
    PointShopStorageSlot,   // point_shop_storage_slot — BUY_STORAGE_SLOT
    PointShopSkinPreset,    // point_shop_skin_preset — BUY_SKIN_PRESET
    PointShopCustomSkinSlot,// point_shop_custom_skin_slot — BUY_CUSTOM_SKIN_SLOT

    // ── Event-reward types — reward/notify split ──────────────
    // As specified: every point-awarding notification type
    // gets TWO toggles — Reward (award the points at all) and Notify (show
    // a message at all; when Reward is also on, the message includes the
    // "+N points" line, and when Reward is off but Notify is on, the same
    // message shows with that line omitted). See mod_event_rewards.cpp.
    // NOTE: there is deliberately no "mutation unlock" (slot1..4) entry
    // here — as specified, an ordinary
    // slot1..4 fill is NEVER rewarded or notified; only
    // MutationRequirementUnlock (the hidden/secret mutation) is.
    // EventRewards is a new parent over all 8 below, same
    // "whole or parts" rule as Map above — an operator can kill every
    // reward/notify type at once here, or leave this on and control each
    // of the 8 individually.
    EventRewards,           // parent — whole event-rewards system on/off
    RewardGrowthMilestone, NotifyGrowthMilestone,
    RewardFullGrowth, NotifyFullGrowth,
    RewardMutationRequirementUnlock, NotifyMutationRequirementUnlock,
    RewardPrimeAchieved, NotifyPrimeAchieved,

    // ── Vitals warnings — global + per-vital ──────────────────
    // As specified: split further than the single blanket
    // toggle these previously had, but keep a global on top. A vital's
    // effective state is global AND its own sub-toggle — both must be on.
    VitalsWarnings,             // global — was vitalsWarningEnabled
    VitalsWarningHunger,
    VitalsWarningThirst,
    VitalsWarningOxygen,
    VitalsWarningBlood,
    VitalsWarningNutrient,

    // ── Prime condition swap notifications — global + per-slot ─
    // Same split as vitals above. Slot meanings (see mod_event_rewards.cpp's
    // kPrimeConditionLabels): 1 Sanctuary, 2 Nested In, 3 Perfect Diet,
    // 4 Mass Migration Zone, 5 2 Migration Zones, 6 4 Patrol Zones,
    // 7 Fertility, 8 Muscle Spasms, 9 Reach Subadult (the game changed it from raising a child),
    // 10 Qualifying Species (tracked regardless; never actually notifies
    // either direction per its own earlier design — toggle kept for
    // consistency, since it CAN in principle be split even though it
    // won't visibly do anything).
    PrimeConditionNotifications,   // global — was primeConditionNotificationsEnabled
    PrimeCondition1, PrimeCondition2, PrimeCondition3, PrimeCondition4, PrimeCondition5,
    PrimeCondition6, PrimeCondition7, PrimeCondition8, PrimeCondition9, PrimeCondition10,

    // Companion app's Admin > Config/Offsets viewer — a raw
    // diagnostic tool with no natural feature of its own to attach to.
    // Person's own instruction: "attach it to a misc toggle" — this is
    // that toggle, meant as a general home for small admin-only tools
    // that don't fit any other feature, not exclusively for this one.
    MiscAdminTools,

    // Replaces the game's own prime condition 6 (patrol zones, which no longer
    // exist) with a task chosen in custom_prime.ini. Off by default because it
    // writes to the dinosaur's prime data. See mod_custom_prime.h.
    CustomPrimeCondition,

    Count
};

// DinoCreation (the companion app's admin dino-creation
// panel) is DELIBERATELY not a separate FeatureId — the project's own
// instruction was that it should be gated exactly like DinoRestore, not
// given its own toggle. The app's DinoCreationViewModel sets
// RequiredFeature to FeatureId::DinoRestore directly, AND
// mod_companion_server.cpp's kCommandFeatures table gates
// ADMIN_CREATE_DINO on FeatureId::DinoRestore too — same as every other
// panel in this project, hiding it client-side alone would be purely
// cosmetic without matching server-side enforcement.

constexpr size_t kFeatureCount = static_cast<size_t>(FeatureId::Count);

// Human-readable name for logging.
const char* FeatureName(FeatureId id);

// Serializes g_features's current resolved state for EVERY
// FeatureId into a JSON object, keyed by FeatureName(id) — e.g.
// {"DinoStorage":true,"PointShop":false,...}. Used by
// mod_companion_server.cpp's handleGetSessionInfo so the companion app can
// hide/disable whatever the server has turned off, panel by panel, rather
// than the player discovering it by trying and getting FEATURE_DISABLED
// back. Sends every feature generically (not a hand-picked subset) so a
// future new FeatureId shows up here automatically with no second place to
// remember to update. Assumes g_features.Resolve() has already run this
// tick (mod_main.cpp calls it well before any companion command can be
// dispatched).
std::string BuildFeaturesJson();

// ── Dependency graph ───────────────────────────────────────────────────────
// One entry per DEPENDENT feature. Core roots (PresenceTracking, ChatHook,
// TcpServer) intentionally have NO entry here — they are the roots the
// graph bottoms out at, not dependents of anything else.
struct FeatureDependency {
    FeatureId                    feature;
    std::vector<FeatureId>       requiredRoots;   // ALL must be enabled
};

// Declared in mod_features.cpp — the single source of truth for the
// dependency edges described in the bugfix plan.
const std::vector<FeatureDependency>& DependencyTable();

// ── FeatureManager ─────────────────────────────────────────────────────────
// Computes and caches the EFFECTIVE enabled state for every FeatureId given
// the raw "wanted" state (sourced from existing InjConfig flags by the
// caller — see mod_main.cpp's call to Resolve()) and the dependency table
// above. A dependent feature that is "wanted" but whose required root(s)
// are not effectively enabled is forced off, with a LOG_WARN explaining
// exactly which root caused it (see Resolve()'s implementation).
class FeatureManager {
public:
    // rawWanted must be indexed by FeatureId (i.e. rawWanted[i] is the
    // operator's raw configured intent for FeatureId(i)) and MUST already
    // reflect the raw per-feature config flags (g_cfg.rconEnabled, etc.)
    // for every entry, including the three core roots.
    void Resolve(const std::array<bool, kFeatureCount>& rawWanted);

    bool IsEnabled(FeatureId id) const;

private:
    std::array<bool, kFeatureCount> m_effective{};
    bool                             m_resolved = false;
};

// ── feature_toggle.ini ─────────────────────────────────────────────────────
//
// ONE file, one key per FeatureId, as the single place an operator turns
// anything on or off. Before this, enable flags were scattered across
// config.ini and companion.ini and ten features had no flag at all, so
// "everything is optional" (Core Principle 1) was not actually true and
// there was nowhere to look to find out what could be switched.
//
// MIGRATION SAFETY is why this isn't a straight move. Several features
// already had a legacy flag in one of the other two files, and an operator
// who set `killfeed enabled=false` there must not have it silently
// re-enabled by a new file that doesn't mention it. So resolution is:
//
//   1. If feature_toggle.ini names the feature, that wins.
//   2. Otherwise fall back to the legacy flag the caller passes in.
//
// Legacy flags therefore keep working untouched, and feature_toggle.ini
// overrides them where present. New features have no legacy flag and simply
// default to the value the caller supplies.
class FeatureToggleFile {
public:
    // Missing file is NOT an error: every feature then falls back to its
    // legacy flag or default, which is exactly the pre-existing behaviour.
    // Returns false only so the caller can log which happened.
    bool Load(const std::wstring& path);

    // legacyOrDefault is used when the file has no opinion — see above.
    bool Get(FeatureId id, bool legacyOrDefault) const;

    bool Loaded() const { return m_loaded; }

private:
    std::array<bool, kFeatureCount> m_value{};
    std::array<bool, kFeatureCount> m_present{};
    bool                            m_loaded = false;
};

// The ini key for a feature — lower_snake_case of FeatureName, so the file
// reads like the enum and neither can drift without the other looking wrong.
const char* FeatureConfigKey(FeatureId id);

// Global instance — populated once during startup (mod_main.cpp), queried
// from any call site that needs to gate behavior on a feature/dependency.
extern FeatureManager g_features;
extern FeatureToggleFile g_featureToggles;

} // namespace ETUM::features
