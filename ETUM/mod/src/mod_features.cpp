// ============================================================
// PURPOSE: Feature toggle architecture implementation.
//          See mod_features.h for the full design rationale.
//
// Notes:
//   DependencyTable() is intentionally a function returning a
//   function-local static, not a global initializer list at
//   namespace scope, to sidestep static-initialization-order
//   concerns — this table has no dependency on any other global,
//   but the pattern is kept consistent with the rest of this
//   project's "lazy-init global" style (see e.g. plg_config.cpp).
//   Resolve() is intentionally simple (single pass, roots first,
//   dependents second) rather than a general topological sort —
//   the current graph is exactly two layers deep (roots, then
//   dependents that only reference roots, never each other). If a
//   future feature needs to depend on another DEPENDENT feature
//   (not just a root), this function's single-pass assumption
//   breaks and Resolve() will need an actual multi-pass/topo-sort
//   — flagged here so that need doesn't get missed silently.
// ============================================================

#include <string>

#include "mod_features.h"
#include "mod_logger.h"
#include "mod_ini_reader.h"   // feature_toggle.ini

namespace ETUM::features {

FeatureManager g_features;
FeatureToggleFile g_featureToggles;

const char* FeatureName(FeatureId id)
{
    switch (id) {
    case FeatureId::PresenceTracking:        return "PresenceTracking";
    case FeatureId::ChatHook:                return "ChatHook";
    case FeatureId::TcpServer:               return "TcpServer";
    case FeatureId::ChannelRouting:          return "ChannelRouting";
    case FeatureId::MySQLMirroring:          return "MySQLMirroring";
    case FeatureId::RCON:                    return "RCON";
    case FeatureId::CompanionServer:         return "CompanionServer";
    case FeatureId::SnapshotCapture:         return "SnapshotCapture";
    case FeatureId::DinoStorage:             return "DinoStorage";
    case FeatureId::DinoRestore:             return "DinoRestore";
    case FeatureId::Skins:                   return "Skins";
    case FeatureId::AnimatedSkins:           return "AnimatedSkins";
    case FeatureId::Points:                  return "Points";
    case FeatureId::PointShop:               return "PointShop";
    case FeatureId::ContentCreators:         return "ContentCreators";
    case FeatureId::KillFeed:                return "KillFeed";
    case FeatureId::MapZones:                return "MapZones";
    case FeatureId::MapHeatmap:              return "MapHeatmap";
    case FeatureId::MapParty:                return "MapParty";
    case FeatureId::MapSpecies:              return "MapSpecies";
    case FeatureId::Map:                     return "Map";
    case FeatureId::Waypoints:               return "Waypoints";
    case FeatureId::LogRelay:                return "LogRelay";
    case FeatureId::Bans:                    return "Bans";
    case FeatureId::VOIP:                    return "VOIP";
    case FeatureId::PointShopStorageSlot:    return "PointShopStorageSlot";
    case FeatureId::PointShopSkinPreset:     return "PointShopSkinPreset";
    case FeatureId::PointShopCustomSkinSlot: return "PointShopCustomSkinSlot";
    case FeatureId::EventRewards:            return "EventRewards";
    case FeatureId::RewardGrowthMilestone:   return "RewardGrowthMilestone";
    case FeatureId::NotifyGrowthMilestone:   return "NotifyGrowthMilestone";
    case FeatureId::RewardFullGrowth:        return "RewardFullGrowth";
    case FeatureId::NotifyFullGrowth:        return "NotifyFullGrowth";
    case FeatureId::RewardMutationRequirementUnlock: return "RewardMutationRequirementUnlock";
    case FeatureId::NotifyMutationRequirementUnlock: return "NotifyMutationRequirementUnlock";
    case FeatureId::RewardPrimeAchieved:     return "RewardPrimeAchieved";
    case FeatureId::NotifyPrimeAchieved:     return "NotifyPrimeAchieved";
    case FeatureId::VitalsWarnings:          return "VitalsWarnings";
    case FeatureId::VitalsWarningHunger:     return "VitalsWarningHunger";
    case FeatureId::VitalsWarningThirst:     return "VitalsWarningThirst";
    case FeatureId::VitalsWarningOxygen:     return "VitalsWarningOxygen";
    case FeatureId::VitalsWarningBlood:      return "VitalsWarningBlood";
    case FeatureId::VitalsWarningNutrient:   return "VitalsWarningNutrient";
    case FeatureId::PrimeConditionNotifications: return "PrimeConditionNotifications";
    case FeatureId::PrimeCondition1:         return "PrimeCondition1";
    case FeatureId::PrimeCondition2:         return "PrimeCondition2";
    case FeatureId::PrimeCondition3:         return "PrimeCondition3";
    case FeatureId::PrimeCondition4:         return "PrimeCondition4";
    case FeatureId::PrimeCondition5:         return "PrimeCondition5";
    case FeatureId::PrimeCondition6:         return "PrimeCondition6";
    case FeatureId::PrimeCondition7:         return "PrimeCondition7";
    case FeatureId::PrimeCondition8:         return "PrimeCondition8";
    case FeatureId::PrimeCondition9:         return "PrimeCondition9";
    case FeatureId::PrimeCondition10:        return "PrimeCondition10";
    case FeatureId::MiscAdminTools:          return "MiscAdminTools";
    case FeatureId::CustomPrimeCondition:    return "CustomPrimeCondition";
    default:                                 return "Unknown";
    }
}

std::string BuildFeaturesJson()
{
    std::string out = "{";
    for (size_t i = 0; i < kFeatureCount; ++i) {
        if (i > 0) out += ",";
        out += "\"";
        out += FeatureName(static_cast<FeatureId>(i));
        out += "\":";
        out += g_features.IsEnabled(static_cast<FeatureId>(i)) ? "true" : "false";
    }
    out += "}";
    return out;
}

const std::vector<FeatureDependency>& DependencyTable()
{
    // See mod_features.h — core roots (PresenceTracking, ChatHook,
    // TcpServer, CompanionServer) deliberately have no entry here.
    static const std::vector<FeatureDependency> table = {
        // Channel routing is delivered to the Mumble plugin entirely via
        // the TCP GETCONFIG/GETPOS protocol — no
        // TCP server means no routing config/state ever reaches a client.
        { FeatureId::ChannelRouting, { FeatureId::TcpServer } },

        // MySQL storage (experimental) — mod_player_store.cpp talks to
        // mod_mysql_client.h/.cpp. Stores data that originates from the
        // presence/connect pipeline (onConnect/onMumbleLink events).
        { FeatureId::MySQLMirroring, { FeatureId::PresenceTracking } },

        // RCON is a standalone integration — independent of
        // presence/chat/TCP by design, so it has no required roots. Listed
        // here explicitly (with an empty list) so it still participates in
        // Resolve()'s logging/summary pass rather than being silently
        // absent from the feature registry.
        { FeatureId::RCON, {} },

    
        // ── Subsystems built after this table was written ────
        //
        // The shape worth understanding: most of these split into a
        // SERVER-SIDE half that runs regardless, and a SURFACE that needs
        // the companion app to reach. Where they split, the dependency is
        // on what the feature actually IS, not on what shows it.

        // Capture is the root of everything dino-shaped. It needs to know
        // who is online, which is presence — NOT the companion server: the
        // capture loop runs and files snapshots whether or not anybody has
        // the app open.
        { FeatureId::SnapshotCapture, { FeatureId::PresenceTracking } },

        // Storage and restore are both player/admin ACTIONS, so unlike
        // capture they genuinely need the app, and they operate on what
        // capture produced.
        { FeatureId::DinoStorage, { FeatureId::SnapshotCapture, FeatureId::CompanionServer } },
        { FeatureId::DinoRestore, { FeatureId::SnapshotCapture, FeatureId::CompanionServer } },

        // Skins auto-apply on login and respawn with no app involvement, so
        // presence is the real dependency. The Skin Shop below is the part
        // that needs the app.
        { FeatureId::Skins, { FeatureId::PresenceTracking } },

        // Animated skins are an extra layer on the skin system: the preset registry, the player's owned
        // presets and the live-pawn write all come from Skins.
        { FeatureId::AnimatedSkins, { FeatureId::Skins } },

        // Points accrue from playtime and watch time server-side; spending
        // them is an app action.
        { FeatureId::Points,    { FeatureId::PresenceTracking } },
        { FeatureId::PointShop, { FeatureId::Points, FeatureId::CompanionServer } },

        // Content creators: the roster and watch-time accrual are
        // app-driven end to end (the viewer lives in the app), so unlike
        // points this has no meaningful server-only half.
        { FeatureId::ContentCreators, { FeatureId::Points, FeatureId::CompanionServer } },

        // The kill feed RECORDS deaths regardless of anyone being connected
        // — it writes howDied into the snapshot and appends to
        // killfeed.ndjson — so it depends on capture, not on the app. The
        // admin panel is a view of a file that exists either way.
        { FeatureId::KillFeed, { FeatureId::SnapshotCapture } },

        // Everything map-shaped exists only as something the app renders.
        // Map is the new whole-map parent — every sub-feature
        // below now also requires it, so turning Map off forces all five
        // off via the normal cascade, while each can still be turned off
        // individually while Map stays on.
        { FeatureId::Map,        { FeatureId::CompanionServer } },
        { FeatureId::MapZones,   { FeatureId::Map } },
        { FeatureId::MapHeatmap, { FeatureId::Map, FeatureId::PresenceTracking } },
        { FeatureId::MapParty,   { FeatureId::Map, FeatureId::PresenceTracking } },
        { FeatureId::MapSpecies, { FeatureId::Map, FeatureId::PresenceTracking } },
        { FeatureId::Waypoints,  { FeatureId::Map } },

        // Log relay streams to connected admin clients; with no clients
        // there is nothing to relay to.
        { FeatureId::LogRelay, { FeatureId::CompanionServer } },

        // Bans are enforced at connect time, which is a presence event.
        // They are NOT an app feature — an admin managing them uses the
        // app, but enforcement happens whether or not anyone is connected
        // to the companion server.
        { FeatureId::Bans, { FeatureId::PresenceTracking } },

        // Anti-cheat is deliberately NOT in this table any more. It's a hardcoded
        // compile-time constant now (see mod_companion_credentials.cpp), not a
        // runtime-toggleable feature, so disabling it requires a rebuild.

        // VOIP is the Mumble-facing feature set: it needs the transport
        // that reaches the plugin and the identity link that makes a
        // session mean a player.
        { FeatureId::VOIP, { FeatureId::TcpServer, FeatureId::PresenceTracking } },

        // ── Point Shop sub-toggles ────────────────────────────
        // Each purchasable thing, gated on the shop itself being on.
        { FeatureId::PointShopStorageSlot,    { FeatureId::PointShop } },
        { FeatureId::PointShopSkinPreset,     { FeatureId::PointShop } },
        { FeatureId::PointShopCustomSkinSlot, { FeatureId::PointShop } },

        // ── Event-reward types — reward/notify split ──────────
        // Both halves need SnapshotCapture (the growth/mutation/prime data
        // all comes from a snapshot); Reward additionally needs Points
        // (it's depositing into that ledger) while Notify does not — a
        // server with Points off entirely can still tell a player their
        // dino hit Prime, it just won't pay out for it.
        // EventRewards is the new whole-system parent — every
        // one of the 8 below also requires it now.
        { FeatureId::EventRewards, { FeatureId::SnapshotCapture } },
        { FeatureId::RewardGrowthMilestone, { FeatureId::EventRewards, FeatureId::SnapshotCapture, FeatureId::Points } },
        { FeatureId::NotifyGrowthMilestone, { FeatureId::EventRewards, FeatureId::SnapshotCapture } },
        { FeatureId::RewardFullGrowth,      { FeatureId::EventRewards, FeatureId::SnapshotCapture, FeatureId::Points } },
        { FeatureId::NotifyFullGrowth,      { FeatureId::EventRewards, FeatureId::SnapshotCapture } },
        { FeatureId::RewardMutationRequirementUnlock, { FeatureId::EventRewards, FeatureId::SnapshotCapture, FeatureId::Points } },
        { FeatureId::NotifyMutationRequirementUnlock, { FeatureId::EventRewards, FeatureId::SnapshotCapture } },
        { FeatureId::RewardPrimeAchieved,   { FeatureId::EventRewards, FeatureId::SnapshotCapture, FeatureId::Points } },
        { FeatureId::NotifyPrimeAchieved,   { FeatureId::EventRewards, FeatureId::SnapshotCapture } },

        // ── Vitals warnings — global + per-vital ──────────────
        { FeatureId::VitalsWarnings,        { FeatureId::SnapshotCapture } },
        { FeatureId::VitalsWarningHunger,   { FeatureId::VitalsWarnings } },
        { FeatureId::VitalsWarningThirst,   { FeatureId::VitalsWarnings } },
        { FeatureId::VitalsWarningOxygen,   { FeatureId::VitalsWarnings } },
        { FeatureId::VitalsWarningBlood,    { FeatureId::VitalsWarnings } },
        { FeatureId::VitalsWarningNutrient, { FeatureId::VitalsWarnings } },

        // ── Prime condition swap notifications — global + per-slot ─
        { FeatureId::PrimeConditionNotifications, { FeatureId::SnapshotCapture } },
        { FeatureId::PrimeCondition1,  { FeatureId::PrimeConditionNotifications } },
        { FeatureId::PrimeCondition2,  { FeatureId::PrimeConditionNotifications } },
        { FeatureId::PrimeCondition3,  { FeatureId::PrimeConditionNotifications } },
        { FeatureId::PrimeCondition4,  { FeatureId::PrimeConditionNotifications } },
        { FeatureId::PrimeCondition5,  { FeatureId::PrimeConditionNotifications } },
        { FeatureId::PrimeCondition6,  { FeatureId::PrimeConditionNotifications } },
        { FeatureId::PrimeCondition7,  { FeatureId::PrimeConditionNotifications } },
        { FeatureId::PrimeCondition8,  { FeatureId::PrimeConditionNotifications } },
        { FeatureId::PrimeCondition9,  { FeatureId::PrimeConditionNotifications } },
        { FeatureId::PrimeCondition10, { FeatureId::PrimeConditionNotifications } },

        // Companion app's admin Config/Offsets viewer — a
        // catch-all for small admin-only tools with no feature of their
        // own to attach to (see this FeatureId's own header comment).
        { FeatureId::MiscAdminTools, { FeatureId::CompanionServer } },
    };
    return table;
}

void FeatureManager::Resolve(const std::array<bool, kFeatureCount>& rawWanted)
{
    // Pass 1: ROOTS — anything with no entry in DependencyTable().
    //
    // This used to name the three original roots by hand. When
    // CompanionServer was added as a fourth root it was therefore never
    // copied from rawWanted, stayed default-false, and forced ten
    // dependents off — with warnings that read as real while the companion
    // server was demonstrably listening. Deriving roots from the table
    // instead means adding a root can never again be a silent no-op.
    std::array<bool, kFeatureCount> isDependent{};
    for (const auto& dep : DependencyTable())
        isDependent[(size_t)dep.feature] = true;

    for (size_t i = 0; i < kFeatureCount; ++i)
        if (!isDependent[i]) m_effective[i] = rawWanted[i];

    // Pass 2: DEPENDENTS — effective = wanted AND every required root
    // effectively enabled.
    //
    // Iterated to a fixpoint rather than in one sweep, because dependents
    // can now depend on other dependents (DinoStorage needs
    // SnapshotCapture, PointShop needs Points). A single pass would give
    // the right answer only while the table happened to be in dependency
    // order — correct today, quietly wrong the first time someone appends
    // an entry in the natural place. The graph is tiny, so a fixpoint costs
    // nothing and removes the ordering trap entirely.
    for (const auto& dep : DependencyTable())
        m_effective[(size_t)dep.feature] = rawWanted[(size_t)dep.feature];

    // kFeatureCount is a hard ceiling on iterations: each pass either
    // changes something or stops, and no chain can be longer than the
    // number of features. A cycle in the table therefore terminates here
    // rather than hanging, and is reported below.
    bool changed = true;
    size_t guard = 0;
    while (changed && guard++ < kFeatureCount) {
        changed = false;
        for (const auto& dep : DependencyTable()) {
            const size_t idx = (size_t)dep.feature;
            if (!m_effective[idx]) continue;   // already off; nothing to lose

            for (FeatureId root : dep.requiredRoots) {
                if (!m_effective[(size_t)root]) {
                    m_effective[idx] = false;
                    changed = true;
                    break;
                }
            }
        }
    }

    // Reporting is a separate pass so each forced-off feature names the
    // root that actually caused it, after the graph has settled.
    for (const auto& dep : DependencyTable()) {
        const size_t idx = (size_t)dep.feature;
        if (!rawWanted[idx] || m_effective[idx]) continue;

        FeatureId failingRoot = FeatureId::Count;
        for (FeatureId root : dep.requiredRoots) {
            if (!m_effective[(size_t)root]) { failingRoot = root; break; }
        }

        LOG_WARN("[Features] %hs requested enabled but forced OFF — required "
            "root '%hs' is disabled. Enable that root (or disable %hs in "
            "feature_toggle.ini to silence this warning) to use this feature.",
            FeatureName(dep.feature),
            failingRoot == FeatureId::Count ? "(unresolved)" : FeatureName(failingRoot),
            FeatureName(dep.feature));
    }

    m_resolved = true;

    // The summary used to list ten features by hand, so everything
    // added since was invisible in the one line an operator actually reads.
    // Built from the enum now — it cannot fall behind.
    std::string summary;
    int onCount = 0;
    for (size_t i = 0; i < kFeatureCount; ++i) {
        if (!summary.empty()) summary += " ";
        summary += FeatureName(static_cast<FeatureId>(i));
        summary += m_effective[i] ? "=1" : "=0";
        if (m_effective[i]) ++onCount;
    }
    LOG_BASIC("[Features] %d of %zu features effectively enabled.", onCount, kFeatureCount);
    LOG_DIAG("[Features] Resolved effective feature states: %hs", summary.c_str());
}

bool FeatureManager::IsEnabled(FeatureId id) const
{
    if (!m_resolved) {
        // Resolve() hasn't run yet (e.g. called too early during startup).
        // Fail safe: treat as disabled rather than silently allowing a
        // feature to run with unvalidated dependencies.
        LOG_WARN("[Features] IsEnabled(%s) queried before Resolve() has run "
            "— returning false", FeatureName(id));
        return false;
    }
    return m_effective[(size_t)id];
}


// ── feature_toggle.ini ─────────────────────────────────────────────────────

const char* FeatureConfigKey(FeatureId id)
{
    // lower_snake_case of FeatureName. Kept as an explicit switch rather
    // than derived from the name string so that renaming one without the
    // other is a compile-visible mismatch instead of a silently-ignored
    // config key.
    switch (id) {
    case FeatureId::PresenceTracking:        return "presence_tracking";
    case FeatureId::ChatHook:                return "chat_hook";
    case FeatureId::TcpServer:               return "tcp_server";
    case FeatureId::CompanionServer:         return "companion_server";
    case FeatureId::ChannelRouting:          return "channel_routing";
    case FeatureId::MySQLMirroring:          return "mysql_mirroring";
    case FeatureId::RCON:                    return "rcon";
    case FeatureId::SnapshotCapture:         return "snapshot_capture";
    case FeatureId::DinoStorage:             return "dino_storage";
    case FeatureId::DinoRestore:             return "dino_restore";
    case FeatureId::Skins:                   return "skins";
    case FeatureId::AnimatedSkins:           return "animated_skins";
    case FeatureId::Points:                  return "points";
    case FeatureId::PointShop:               return "point_shop";
    case FeatureId::ContentCreators:         return "content_creators";
    case FeatureId::KillFeed:                return "kill_feed";
    case FeatureId::MapZones:                return "map_zones";
    case FeatureId::MapHeatmap:              return "map_heatmap";
    case FeatureId::MapParty:                return "map_party";
    case FeatureId::MapSpecies:              return "map_species";
    case FeatureId::Map:                     return "map";
    case FeatureId::Waypoints:               return "waypoints";
    case FeatureId::LogRelay:                return "log_relay";
    case FeatureId::Bans:                    return "bans";
    case FeatureId::VOIP:                    return "voip";
    case FeatureId::PointShopStorageSlot:    return "point_shop_storage_slot";
    case FeatureId::PointShopSkinPreset:     return "point_shop_skin_preset";
    case FeatureId::PointShopCustomSkinSlot: return "point_shop_custom_skin_slot";
    case FeatureId::EventRewards:            return "event_rewards";
    case FeatureId::RewardGrowthMilestone:   return "reward_growth_milestone";
    case FeatureId::NotifyGrowthMilestone:   return "notify_growth_milestone";
    case FeatureId::RewardFullGrowth:        return "reward_full_growth";
    case FeatureId::NotifyFullGrowth:        return "notify_full_growth";
    case FeatureId::RewardMutationRequirementUnlock: return "reward_mutation_requirement_unlock";
    case FeatureId::NotifyMutationRequirementUnlock: return "notify_mutation_requirement_unlock";
    case FeatureId::RewardPrimeAchieved:     return "reward_prime_achieved";
    case FeatureId::NotifyPrimeAchieved:     return "notify_prime_achieved";
    case FeatureId::VitalsWarnings:          return "vitals_warnings";
    case FeatureId::VitalsWarningHunger:     return "vitals_warning_hunger";
    case FeatureId::VitalsWarningThirst:     return "vitals_warning_thirst";
    case FeatureId::VitalsWarningOxygen:     return "vitals_warning_oxygen";
    case FeatureId::VitalsWarningBlood:      return "vitals_warning_blood";
    case FeatureId::VitalsWarningNutrient:   return "vitals_warning_nutrient";
    case FeatureId::PrimeConditionNotifications: return "prime_condition_notifications";
    case FeatureId::PrimeCondition1:         return "prime_condition_1";
    case FeatureId::PrimeCondition2:         return "prime_condition_2";
    case FeatureId::PrimeCondition3:         return "prime_condition_3";
    case FeatureId::PrimeCondition4:         return "prime_condition_4";
    case FeatureId::PrimeCondition5:         return "prime_condition_5";
    case FeatureId::PrimeCondition6:         return "prime_condition_6";
    case FeatureId::PrimeCondition7:         return "prime_condition_7";
    case FeatureId::PrimeCondition8:         return "prime_condition_8";
    case FeatureId::PrimeCondition9:         return "prime_condition_9";
    case FeatureId::PrimeCondition10:        return "prime_condition_10";
    case FeatureId::MiscAdminTools:          return "misc_admin_tools";
    case FeatureId::CustomPrimeCondition:    return "custom_prime_condition";
    default:                                 return "unknown";
    }
}

bool FeatureToggleFile::Load(const std::wstring& path)
{
    m_value = {};
    m_present = {};
    m_loaded = false;

    // ETUM::ini::IniReader, not ETUM::IniReader — the reader lives in its
    // own nested namespace (mod_ini_reader.h). Every other caller writes
    // "ini::IniReader" from inside namespace ETUM; this file is inside
    // ETUM::features, so it needs the full path.
    ETUM::ini::IniReader r;
    if (!r.load(path)) {
        LOG_BASIC("[Features] %ls not found — every feature falls back to its legacy flag "
                  "or built-in default. This is the pre-existing behaviour, not an error.",
                  path.c_str());
        return false;
    }

    int found = 0;
    for (size_t i = 0; i < kFeatureCount; ++i) {
        const FeatureId id = static_cast<FeatureId>(i);
        const char* key = FeatureConfigKey(id);
        // hasKey, not getBool-with-default: "absent" and "explicitly false"
        // must stay distinguishable, or a file that omits a feature would
        // silently disable it.
        if (!r.hasKey("features", key)) continue;
        m_present[i] = true;
        m_value[i]   = r.getBool("features", key, true);
        ++found;
    }

    m_loaded = true;
    LOG_BASIC("[Features] Loaded %ls — %d of %zu features named explicitly; the rest fall back.",
              path.c_str(), found, kFeatureCount);
    return true;
}

bool FeatureToggleFile::Get(FeatureId id, bool legacyOrDefault) const
{
    const size_t i = static_cast<size_t>(id);
    if (i >= kFeatureCount) return legacyOrDefault;
    if (!m_present[i]) return legacyOrDefault;

    if (m_value[i] != legacyOrDefault) {
        // Worth a line: this is the case where the new file is overriding a
        // legacy flag, which is exactly what an operator will want to see
        // confirmed after adding the file.
        LOG_BASIC("[Features] %hs: feature_toggle.ini says %hs, overriding the legacy value (%hs).",
                  FeatureName(id), m_value[i] ? "on" : "off",
                  legacyOrDefault ? "on" : "off");
    }
    return m_value[i];
}

} // namespace ETUM::features
