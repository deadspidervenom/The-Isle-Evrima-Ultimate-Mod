#pragma once
// ============================================================
// PURPOSE: Live migration / mass-migration / patrol /
//          sanctuary zone tracking, served to the companion app via
//          GET_MAP_ZONES.
//
// Notes:
//   Every zone in the level is an ATIEdibleSpawner subclass —
//   BP_EdiblePlantsSpawnable_C on Gateway, of which the reference
//   dump has 80 live instances. There is no separate "zone"
//   actor type; a spawner IS a zone, and which KIND it is comes
//   from four booleans on it rather than from its class.
//   TWO-PHASE by design, because the costs are wildly different:
//             Discovery walks all ~140,000 UObjects to find the spawners.
//             Expensive, so it runs rarely and caches the pointers.
//             Refresh re-reads flags and position from those cached
//             pointers. ~80 actors x a few reads, cheap enough to run per
//             request.
//   Doing discovery per request would mean a full object-array
//   walk every few seconds for every connected admin.
//   Cached pointers CAN go stale (level change, server travel).
//   Every use re-verifies the object still derives from
//   TIEdibleSpawner before reading anything off it — the same
//   lesson as the admin free-cam crash, where reading typed
//   offsets off an object that turned out to be something else
//   corrupted memory. A failed verification triggers rediscovery
//   rather than a bad read.
//   Positions are RAW WORLD UNITS, the same space
//   GET_LIVE_MAP_POSITIONS uses, so the client's existing
//   calibration applies unchanged.
// ============================================================
#include <cstdint>
#include <string>
#include <vector>
#include <utility>
#include <mutex>
#include <thread>
#include <atomic>
#include <functional>
#include <unordered_map>

namespace ETUM::companion {

enum class ZoneShape : uint8_t { None = 0, Sphere = 1, Box = 2, Spline = 3 };

struct MapZone {
    double    worldX = 0.0;
    double    worldY = 0.0;
    ZoneShape shape  = ZoneShape::None;
    double    radius = 0.0;      // Sphere only
    double    extentX = 0.0;     // Box only — HALF-extents, as UE stores them
    double    extentY = 0.0;

    // Spline only: the zone outline as world-space XY, ready to draw as a
    // closed polygon. Sourced from ATIEdibleSpawner::SplineShapePointsList,
    // a TArray<FVector_NetQuantize>, rather than from the USplineComponent's
    // own FInterpCurve data — the spawner keeps the shape as a plain point
    // list, which needs no curve evaluation and no knowledge of the
    // component's internal layout.
    std::vector<std::pair<double, double>> outline;

    // What kind of zone this is. Not mutually exclusive: the flags are
    // independent booleans on the spawner, and a zone can legitimately be
    // both (a nesting patrol zone, for instance).
    bool isSanctuary     = false; // bJuvenilesZone

    // Added with the species and player migration system. Read-only for now:
    // the zone log shows how the game flags these, and the overlay will use
    // them once that is understood.
    bool eligibleForSpeciesMigration = false; // bEligibleForSpeciesMigration
    bool eligibleForPlayerMigration  = false; // bEligibleForPlayerMigration
    std::vector<uint8_t> speciesMigrationDinoTypes; // SpeciesMigrationDinoTypes

    // EShapes as a raw byte. Reported rather than interpreted because the
    // enum's numeric values are not in the object dump; the CDO defaults it
    // to E_Sphere, so whatever value most zones report IS sphere. Kept in
    // the payload so the mapping can be confirmed from real data instead of
    // guessed, and so shape selection can move onto this field — the
    // authoritative one — once it is known.
    uint8_t areaShapeRaw = 0;

    /// bShouldUseMigration (0x2E8). CONFIGURATION, not state: whether this
    /// spawner takes part in the migration system at all. Defaults true in
    /// the CDO.
    ///
    /// This is what a zone with no kind flags actually IS. Sanctuary,
    /// nesting and patrol are roles layered onto a spawner; a spawner with
    /// none of them and bShouldUseMigration set is a plain migration zone,
    /// which is dormant most of the time and hosts a migration when the
    /// manager picks it. Classifying off bMigrateHere instead made those
    /// zones change identity every time a migration moved.
    bool usesMigration = false;

    /// The actor this was read from, so the manager's
    /// LastSetMassMigrationZone pointer can be matched back to a zone.
    uintptr_t actorPtr = 0;

    /// True when the migration manager names this as its most recent mass
    /// migration zone, whether or not bBecameMassMigration is currently
    /// set on it.
    bool isLastMassMigrationZone = false;

    // Live state, as opposed to configuration.
    bool isMigrating      = false; // bMigrateHere — currently a migration target
    bool isMassMigration  = false; // bBecameMassMigration
    bool isActive         = false; // bStayActive


    /// AllHerbivoresList (0x2F0) — the game's own roster of which
    /// ETIFoodTypes count as herbivores, read off the spawner rather than
    /// hardcoded here. It is level configuration, identical on every
    /// spawner, and it is what lets the server decide whether a given
    /// player is on the herbivore side of the migration rules without this
    /// mod keeping its own species table to drift out of date.
    std::vector<uint8_t> herbivoreRoster;

    /// MasterMigrationZone (0x510). A migration is not one zone: the
    /// manager picks a master and assigns satellites to it
    /// (AssignedSpawnAreas / SetupNewMigrationHere). Satellites can carry
    /// bMigrateHere with an EMPTY MigrationDinoTypes, since the scoping
    /// lives on the master, so a satellite read in isolation looks like an
    /// unscoped migration. Kept so the scoping can be inherited from the
    /// master instead of guessed.
    uintptr_t masterMigrationZone = 0;

    /// True when this zone's MigrationDinoTypes was empty and the list
    /// below was inherited from masterMigrationZone instead.
    bool inheritedDinoTypes = false;

    /// MigrationVisitorIDs (0x490) and NumberOfActivations (0x4A0), as
    /// counts. Diagnostic only for now: prime credit is tracked per zone
    /// per visitor, so these are what would confirm whether a player has
    /// already been counted somewhere.
    int32_t migrationVisitorCount = 0;


    /// MigrationVisitorIDs, same treatment. These are ATICharacterBase::ID
    /// values — the game's record of who has already been counted at this
    /// migration zone, which is the prime-visit ledger.
    std::vector<int32_t> visitorIds4;
    std::vector<int32_t> visitorIds8;
    int32_t numberOfActivations   = 0;

    // How many ETIFoodType entries MigrationDinoTypes holds.
    //
    // A basic migration is PER DINO TYPE: this list says which types it is
    // for, so it is only relevant to some players. A mass migration is
    // global and applies to everyone, which is why the two are worth
    // distinguishing in the overlay rather than colouring alike.
    //
    // [Correction] "Naming them needs ETIFoodType's numeric values, which
    // the dump doesn't carry" was wrong — the dump DOES carry the enum, at
    // /Script/TheIsle.ETIFoodType, and it is not a diet classification but
    // a per-SPECIES identity (Tenontosaurus=3, Tyrannosaurus=13,
    // Ceratosaurus=14), continuing on past the dinosaurs into critters,
    // carcass parts and plants. FoodTypeName below decodes it.
    int32_t migrationDinoTypeCount = 0;

    /// The ETIFoodType values themselves, not just how many. Needed to
    /// answer "is this migration for MY species", which is the difference
    /// between the overlay telling a player something actionable and
    /// telling them a migration exists somewhere for someone else.
    std::vector<uint8_t> migrationDinoTypes;
};

/// ETIFoodType -> name, for logs and for the client's zone labels.
/// Returns "Type<n>" for a value outside the enum rather than an empty
/// string, so an offset drift shows up as a visibly wrong name instead of
/// a silently blank one.
const char* FoodTypeName(uint8_t v);

/// A snapshot of ATIMigrationManager — the actor that decides which
/// migrations exist at all. Every zone points at it (MigrationManager,
/// 0x540), so it costs one pointer hop off a spawner already verified.
///
/// This is here because the zone-level flags cannot answer "why is nothing
/// happening". A zone reads bMigrateHere=0 identically whether the manager
/// hasn't picked it yet, or migrations are switched off server-side. The
/// manager holds the difference.
struct MigrationSystemStatus {
    bool     valid = false;          // false when no manager pointer was reachable

    int32_t  allEdibleSpawners    = 0;   // AllEdibleSpawners, 0x2D0
    int32_t  allHerbivoresToCheck = 0;   // AllHerbivoresToCheck, 0x310

    /// LastSetMassMigrationZone (0x300). Non-null means a mass migration
    /// has been set at least once this session, and names which zone.
    /// Null with massMigrationEnabled true means one simply hasn't fired
    /// yet; null with it false means one never will.
    uintptr_t lastMassMigrationZone = 0;

    bool  massMigrationEnabled = false;  // bShouldHaveMassMigration, 0x370
    bool  migrationSystemEnabled = false; // bMigrationSystemEnabled
    bool  eventuallyRemoveAll  = false;  // bShouldEventuallyRemoveAllMigrations, 0x384

    float timeToCheckMassMigration = 0.f; // 0x374
    float timeBetweenMigrationChecks = 0.f; // 0x380
};

class MapZoneTracker {
public:
    // Returns the current zone set, rediscovering first if the cache is
    // empty or stale. Safe to call from any IOCP thread.
    std::vector<MapZone> GetZones();

    // Forces the next GetZones to re-walk the object array. Called when a
    // cached pointer fails verification.
    void Invalidate();

    /// Last read migration-manager state. Refreshed by GetZones; returns
    /// valid=false until a refresh has found a manager.
    MigrationSystemStatus GetSystemStatus();

    /// Starts a background watcher that re-reads the DISCRETE state of every
    /// cached zone on a short interval and calls back with the zones whose
    /// state changed. Nothing is sent when nothing changed.
    ///
    /// Zone state is a handful of booleans plus a species list. It doesn't
    /// interpolate and it doesn't drift — it flips, and between flips it is
    /// worth exactly nothing to re-send. Polling it on the client's refresh
    /// timer meant paying for 82 zones every 15 seconds to learn nothing,
    /// while a mass migration configured to a one-minute window could open
    /// and close between two samples and never be observed at all. The
    /// watcher inverts that: cheap when idle, immediate when it matters.
    ///
    /// Position and rotation stay on the poll, where interpolation and a
    /// fixed cadence are the point.
    void StartWatch(std::function<void(const std::vector<MapZone>&)> onChanged,
                    unsigned intervalMs = 1000);
    void StopWatch();

private:
    // Kicks off the object-array walk on its own thread and returns
    // immediately. Caller must hold m_mtx; the thread reacquires it to
    // publish its result.
    void startBackgroundDiscovery();
    bool readZone(uintptr_t actor, MapZone& out) const;

    mutable std::mutex     m_mtx;
    std::vector<uintptr_t> m_actors;
    uint64_t               m_lastDiscoveryMs = 0;
    bool                   m_discovered = false;

    // Discovery walks ~140,000 objects and probes each for readability,
    // which takes long enough to be felt if it happens on the thread
    // serving a request. It runs on its own thread instead; callers get
    // whatever is cached (initially nothing) until it finishes. An
    // overlay that appears a second late is a much better trade than a
    // stalled companion connection for everyone on the server.
    bool                   m_discoveryRunning = false;

    // One-shot: the raw-read sample is logged once, not per request.
    bool                   m_loggedSample = false;
    bool                   m_loggedRoster = false;

    // ── Change watcher ───────────────────────────────────────────────────
    std::thread              m_watchThread;
    std::atomic<bool>        m_watchRunning{false};
    std::function<void(const std::vector<MapZone>&)> m_onChanged;
    unsigned                 m_watchIntervalMs = 1000;

    /// actorPtr -> fingerprint of the last state pushed for that zone.
    std::unordered_map<uintptr_t, uint64_t> m_lastState;

    void watchLoop();
    MigrationSystemStatus  m_status;
    uintptr_t              m_lastSeenMassMigZone = 0;


    // Reads the manager off a spawner's MigrationManager field.
    bool readSystemStatus(uintptr_t anySpawner, MigrationSystemStatus& out) const;
};

extern MapZoneTracker g_mapZones;

// Registers the zone/migration layout values with the layout loader (mod_layouts.h).
void RegisterMapZoneLayouts();

} // namespace ETUM::companion
