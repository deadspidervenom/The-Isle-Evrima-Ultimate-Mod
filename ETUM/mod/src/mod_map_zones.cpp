// ============================================================
// PURPOSE: mod_map_zones.h implementation.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cmath>
#include <cstring>  // memcpy — the patrol byte-diff probe
#include <cstdio>   // snprintf — FoodTypeName's fallback and the live-zone log
#include <string>
#include <thread>
#include <chrono>
#include <utility>

#include "mod_map_zones.h"
#include "mod_offset_scanner.h"
#include "mod_companion_config.h"
#include "mod_config.h"
#include "mod_layouts.h"
#include "mod_memory.h"
#include "mod_logger.h"

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::companion {

// ETIFoodType, straight from /Script/TheIsle.ETIFoodType in the object
// dump. Worth reading once: this is a SPECIES enum, not a diet class, and
// it runs dinosaurs, then critters, then carcass parts, then plants. That
// single fact is what explains the carnivore bug — MigrationDinoTypes
// naming "Tenontosaurus, Dryosaurus" is naming herbivores, and no
// carnivore species is ever added to it.
namespace {
struct FoodTypeEntry { uint8_t value; const char* name; };
constexpr FoodTypeEntry kFoodTypes[] = {
    {  0, "None" },
    {  1, "Human" },
    {  2, "Omniraptor" },
    {  3, "Tenontosaurus" },
    {  4, "Dryosaurus" },
    {  5, "Carnotaurus" },
    {  6, "Stegosaurus" },
    {  7, "Hypsilophodon" },
    {  8, "Deinosuchus" },
    {  9, "Pteranodon" },
    { 10, "Pachycephalosaurus" },
    { 11, "Psittacosaurus" },
    { 12, "Troodon" },
    { 13, "Tyrannosaurus" },
    { 14, "Ceratosaurus" },
    { 15, "Gallimimus" },
    { 16, "Compsognathus" },
    { 17, "Pterodactylus" },
    { 18, "Beipiaosaurus" },
    { 19, "Herrerasaurus" },
    { 20, "Dilophosaurus" },
    { 21, "Diabloceratops" },
    { 22, "Triceratops" },
    { 23, "Maiasaura" },
    { 24, "Allosaurus" },
    { 25, "Austroraptor" },
    { 26, "Kentrosaurus" },
    { 27, "Baryonyx" },
    { 28, "Avaceratops" },
    { 29, "Oviraptor" },
    { 30, "Camarasaurus" },
    { 31, "Quetzalcoatlus" },
    { 32, "Crab" },
    { 33, "Bullfrog" },
    { 34, "Rabbit" },
    { 35, "Boar" },
    { 36, "Deer" },
    { 37, "Seaturtle" },
    { 38, "Goat" },
    { 39, "Chicken" },
    { 40, "Pigeon" },
    { 41, "Dragonfly" },
    { 42, "Rat" },
    { 43, "Fox" },
    { 44, "Clam" },
    { 45, "Carcass" },
    { 46, "Rotten" },
    { 47, "Bones" },
    { 48, "Heart" },
    { 49, "Lungs" },
    { 50, "Intestines" },
    { 51, "Stomach" },
    { 52, "Eggs" },
    { 53, "Clintonia" },
    { 54, "RedCurrant" },
    { 55, "ApollanKRedCurrant" },
    { 56, "Trillium" },
    { 57, "MountainAsh" },
    { 58, "RadishFlower" },
    { 59, "RadishRoot" },
    { 60, "WildPotatoVine" },
    { 61, "WildPotatoRoot" },
    { 62, "HornedMelon" },
    { 63, "Coconut" },
    { 64, "Agave" },
    { 65, "VariegatedOrange" },
    { 66, "Marigold" },
    { 67, "SunchokeFlowers" },
    { 68, "SunchokeRoots" },
    { 69, "Sumac" },
    { 70, "Mango" },
    { 71, "ChanterelleMushroom" },
    { 72, "Pumpkin" },
    { 73, "Fireweed" },
    { 74, "Papaya" },
    { 75, "Dulse" },
    { 76, "Fiddlehead" },
    { 77, "Russula" },
    { 78, "Brazilnuts" },
    { 79, "Banana" },
    { 80, "Cashew" },
    { 81, "Jackfruit" },
    { 82, "CrimsonApollanKTrifolium" },
    { 83, "AzureApollanKTrifolium" },
    { 84, "VioletApollanKTrifolium" },
    { 85, "JuvMushroom" },
    { 86, "EliteFish" },
    { 87, "SchoolingFish" },
    { 88, "Lizard" },
    { 89, "Grasshopper" },
};
} // namespace

const char* FoodTypeName(uint8_t v)
{
    for (const auto& e : kFoodTypes)
        if (e.value == v) return e.name;

    // Deliberately not "" or "Unknown": if the MigrationDinoTypes offset
    // ever drifts, the log should show "Type200" and make that obvious,
    // not print a blank and look like an empty migration.
    static thread_local char buf[16];
    snprintf(buf, sizeof(buf), "Type%u", (unsigned)v);
    return buf;
}

MapZoneTracker g_mapZones;

namespace {

// ATIEdibleSpawner member offsets. The values here are only the defaults for the
// current game build: the real ones are read from offsets.ini (see
// RegisterMapZoneLayouts below) and refreshed from a UE4SS dump by the offsets
// updater after a game update. If they drift, the shape and flag sanity checks
// in readZone reject the zone instead of reporting nonsense.
uintptr_t OFF_SPAWNER_Box = 0x2D8; // UBoxComponent*
uintptr_t OFF_SPAWNER_Sphere = 0x2E0; // USphereComponent*
uintptr_t OFF_SPAWNER_AreaSpline = 0x2E8; // USplineComponent*
uintptr_t OFF_SPAWNER_bShouldUseMigration = 0x2F8;
uintptr_t OFF_SPAWNER_AreaShape = 0x2F9; // EShapes, 1 byte (0 sphere, 1 box, 2 custom)
uintptr_t OFF_SPAWNER_bJuvenilesZone = 0x313;
// TArray<ETIFoodType>: which dino types a basic migration is FOR. Empty on
// a mass migration, which is global rather than species-scoped.
uintptr_t OFF_SPAWNER_MigrationDinoTypes = 0x3D0;
uintptr_t OFF_SPAWNER_bBecameMassMig = 0x3F0;
uintptr_t OFF_SPAWNER_bStayActive = 0x3F1;
uintptr_t OFF_SPAWNER_bMigrateHere = 0x509;
// TArray<ETIFoodType>: the game's own list of which food types are
// herbivores. Level configuration, the same on every spawner.
uintptr_t OFF_SPAWNER_AllHerbivoresList = 0x300;
// ATIEdibleSpawner*: the master zone of a multi-zone migration, or null.
uintptr_t OFF_SPAWNER_MasterMigrationZone = 0x4D0;
// TArray<int32> of visitor IDs, and an activation counter. Diagnostic.
uintptr_t OFF_SPAWNER_MigrationVisitorIDs = 0x490;
uintptr_t OFF_SPAWNER_NumberOfActivations = 0x4A0;
// ATIMigrationManager*: every spawner points at the one manager.
uintptr_t OFF_SPAWNER_MigrationManager = 0x500;
// Added with the species and player migration system. Read only for now.
uintptr_t OFF_SPAWNER_bEligibleForSpeciesMigration = 0x311;
uintptr_t OFF_SPAWNER_bEligibleForPlayerMigration = 0x312;
// TArray<ETIFoodType>: species this zone is being used for in species migration.
uintptr_t OFF_SPAWNER_SpeciesMigrationDinoTypes = 0x3E0;

// ── ATIMigrationManager ──────────────────────────────────────────────────
// The actor that decides which migrations exist. Offsets come from the same
// place as the spawner's.
uintptr_t OFF_MGR_AllEdibleSpawners = 0x2C8; // TArray<ATIEdibleSpawner*>
uintptr_t OFF_MGR_LastSetMassMigZone = 0x2D8; // ATIEdibleSpawner*
uintptr_t OFF_MGR_AllHerbivoresToCheck = 0x2E8; // TArray<ETIFoodType>
uintptr_t OFF_MGR_bShouldHaveMassMig = 0x348;
uintptr_t OFF_MGR_TimeToCheckMassMig = 0x34C; // float
uintptr_t OFF_MGR_TimeBetweenMigChecks = 0x350; // float
uintptr_t OFF_MGR_bEventuallyRemoveAll = 0x354;
uintptr_t OFF_MGR_bMigrationSystemEnabled = 0x364;
// TMap<ETIFoodType, ATIEdibleSpawner*>: the zone each species is migrating to.
// Registered so the offset stays current, but not read yet.
uintptr_t OFF_MGR_ActiveZonePerSpecies = 0x3D8;
// TArray<FVector_NetQuantize> — {T* Data; int32 Num; int32 Max}. The element
// derives from FVector with nothing added, so it is 3 doubles / 24 bytes on
// this LWC build (confirmed by USceneComponent::RelativeLocation at 0x148
// with RelativeRotation at 0x160, exactly 0x18 later).
uintptr_t OFF_SPAWNER_SplinePoints = 0x400;
constexpr size_t    SPLINE_POINT_STRIDE        = 24;

// Cap on how many outline points to read. A real zone outline is a handful
// of points; a count far above this means the TArray header was misread, and
// honouring it would mean chasing a bogus pointer thousands of times.
// (the limit is companion.ini [map] zone_max_spline_points)

// USphereComponent::SphereRadius and UBoxComponent::BoxExtent both sit at
// 0x530 — they are each the first member added after UShapeComponent, so
// the shared value is expected rather than a coincidence to be suspicious
// of. SphereRadius is a float; BoxExtent is an FVector of doubles.
uintptr_t OFF_SHAPE_SphereRadius = 0x530;
uintptr_t OFF_SHAPE_BoxExtent = 0x530;

// Rediscovery interval. Zones are level-placed actors that do not come and
// go during play, so this only needs to be often enough to recover from a
// map change — not often enough to track anything.
// Externalized to companion.ini [map]
// zone_rediscover_interval_ms.

// A zone smaller than this is almost certainly a misread rather than a real
// area, and drawing it would put a meaningless dot on the map.
// (the limit is companion.ini [map] zone_min_radius)

struct DiscoverCtx {
    std::vector<uintptr_t>* out;
    uintptr_t spawnerClass;
};

void DiscoverVisitor(uintptr_t objAddr, void* ctxRaw)
{
    auto* ctx = static_cast<DiscoverCtx*>(ctxRaw);
    if (!OffsetScanner::IsInstanceOf(objAddr, ctx->spawnerClass)) return;

    // Skip class-default objects. A CDO is an instance of the class but has
    // no place in the world, and reading a position off one yields (0,0,0)
    // — which would render as a zone sitting at the map's world origin.
    uintptr_t root = 0;
    if (!mem::safeRead(objAddr + ETUM::g_cfg.offsets.actor_RootComponent, root) || !root) return;

    ctx->out->push_back(objAddr);
}

double ReadDouble(uintptr_t addr)
{
    double v = 0.0;
    return mem::safeRead(addr, v) ? v : 0.0;
}

} // anonymous namespace

void MapZoneTracker::Invalidate()
{
    std::lock_guard<std::mutex> lk(m_mtx);
    m_discovered = false;
    m_actors.clear();
}

void MapZoneTracker::startBackgroundDiscovery()
{
    // Caller holds m_mtx.
    if (m_discoveryRunning) return;
    m_discoveryRunning = true;

    std::thread([this] {
        std::vector<uintptr_t> found;
        uintptr_t spawnerClass = g_scanResults.edibleSpawnerClassObj;

        if (!spawnerClass) {
            LOG_WARN("[MapZones] TIEdibleSpawner class was not found at startup — zone tracking is unavailable this session.");
        }
        else if (!g_scanResults.structSuperStructOffset) {
            LOG_WARN("[MapZones] UStruct::SuperStruct was never calibrated, so class membership can't be tested — "
                     "zone tracking is unavailable this session. See the CalibrateSuperStructOffset warning at startup.");
        }
        else {
            uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            DiscoverCtx ctx{ &found, spawnerClass };
            int visited = OffsetScanner::IterateObjects(imageBase, DiscoverVisitor, &ctx);
                    LOG_DIAG("[MapZones] Discovered %zu zone actor(s) from %d objects scanned.",
                found.size(), visited);
        }

        std::lock_guard<std::mutex> lk(m_mtx);
        m_actors = std::move(found);
        m_discovered = true;
        m_lastDiscoveryMs = GetTickCount64();
        m_discoveryRunning = false;
    }).detach();
}

// Element stride for TArray<ETIFoodType> on this build.
//
// [Correction] This was assumed to be 1, "because ETIFoodType is a
// uint8-backed UENUM". It is not, and the live data says so in a way that
// leaves no room for argument. AllHerbivoresList's CDO does
// AddDefaulted(10), so Num=10 is a real element count — and reading 10
// bytes from it produced exactly two species, at byte 0 and byte 8, with
// Nones between. Every MigrationDinoTypes list showed the same signature:
// values at 0, 8, 16 and padding in between. That regularity is a stride,
// not data; nothing fills index 0 and index 8 of every array on the map.
//
// The consequence was severe and quiet. Reading Num BYTES of an array
// whose elements are 8 bytes apart yields the first Num/8 entries and
// discards the rest, so a zone naming 18 species reported 3. Those first
// entries happened to be herbivores, which is why carnivores looked
// absent from migrations entirely — they were in the lists all along,
// past the end of what was being read.
//
// Empirically derived rather than read off the dump, which gives offsets
// but not ElementSize. If the species lists ever come back truncated or
// padded again, this is the first constant to re-check.
constexpr size_t FOODTYPE_STRIDE = 8;

// Reads a TArray<ETIFoodType> into a vector, one entry per element.
// Rejects implausible counts rather than trusting Num: a drifted offset
// reads a pointer or a float as a length, and a 2-billion-element loop off
// a bad pointer is how this crashes the game server rather than degrading
// one overlay.
static void ReadFoodTypeArray(uintptr_t arrayAddr, std::vector<uint8_t>& out)
{
    out.clear();

    int32_t num = 0;
    if (!mem::safeRead(arrayAddr + 8, num)) return;
    if (num <= 0 || num > 128) return;

    uintptr_t data = 0;
    if (!mem::safeRead(arrayAddr, data) || !data) return;

    out.reserve((size_t)num);
    for (int32_t i = 0; i < num; ++i) {
        uint8_t v = 0;
        // The enum sits in the low byte of each element; the remaining
        // seven are padding and are not read.
        if (!mem::safeRead(data + (size_t)i * FOODTYPE_STRIDE, v)) break;
        out.push_back(v);
    }
}


// Reads the migration manager's globals off a spawner that has ALREADY
// passed IsInstanceOf. That verification is what makes this safe without a
// second class check: if the spawner is a real ATIEdibleSpawner
// then its MigrationManager field is a real ATIMigrationManager* or null,
// because the field's type is fixed by the class layout we just verified.
bool MapZoneTracker::readSystemStatus(uintptr_t anySpawner, MigrationSystemStatus& out) const
{
    out = MigrationSystemStatus{};

    uintptr_t mgr = 0;
    if (!mem::safeRead(anySpawner + OFF_SPAWNER_MigrationManager, mgr) || !mgr)
        return false;

    mem::safeRead(mgr + OFF_MGR_AllEdibleSpawners + 8,     out.allEdibleSpawners);
    mem::safeRead(mgr + OFF_MGR_AllHerbivoresToCheck + 8,  out.allHerbivoresToCheck);
    mem::safeRead(mgr + OFF_MGR_LastSetMassMigZone,        out.lastMassMigrationZone);

    mem::safeRead(mgr + OFF_MGR_bShouldHaveMassMig,  out.massMigrationEnabled);
    mem::safeRead(mgr + OFF_MGR_bMigrationSystemEnabled, out.migrationSystemEnabled);
    mem::safeRead(mgr + OFF_MGR_bEventuallyRemoveAll, out.eventuallyRemoveAll);

    mem::safeRead(mgr + OFF_MGR_TimeToCheckMassMig,   out.timeToCheckMassMigration);
    mem::safeRead(mgr + OFF_MGR_TimeBetweenMigChecks, out.timeBetweenMigrationChecks);

    // Sanity, not trust. A drifted offset shows up as a spawner count that
    // can't be right, and reporting valid=false is better than logging a
    // confident wrong answer about why migrations aren't running.
    if (out.allEdibleSpawners < 0 || out.allEdibleSpawners > 10000) return false;

    out.valid = true;
    return true;
}

MigrationSystemStatus MapZoneTracker::GetSystemStatus()
{
    std::lock_guard<std::mutex> lk(m_mtx);
    return m_status;
}

bool MapZoneTracker::readZone(uintptr_t actor, MapZone& out) const
{
    // Re-verified on every read, not just at discovery. A stale
    // pointer after a level change could otherwise have spawner offsets
    // applied to whatever object now occupies that address.
    if (!OffsetScanner::IsInstanceOf(actor, g_scanResults.edibleSpawnerClassObj))
        return false;

    uintptr_t root = 0;
    if (!mem::safeRead(actor + ETUM::g_cfg.offsets.actor_RootComponent, root) || !root)
        return false;

    double baseX = ReadDouble(root + ETUM::g_cfg.offsets.sc_TranslationX);
    double baseY = ReadDouble(root + ETUM::g_cfg.offsets.sc_TranslationY);

    // Flags are read as raw bytes and only 1 counts as set. Reading straight
    // into a bool would turn any other nonzero byte into "true", which is how
    // a wrong offset can make every zone look flagged. A byte that is neither
    // 0 nor 1 is logged once per flag, since it means the offset is wrong.
    auto readFlag = [&](uintptr_t off, const char* name) -> bool {
        uint8_t raw = 0;
        if (!mem::safeRead(actor + off, raw)) return false;
        if (raw > 1) {
            static std::atomic<unsigned> reported{0};
            const unsigned bit = (name[1] == 'B') ? 1u : (name[1] == 'M') ? 2u : (name[1] == 'S') ? 4u : 8u;
            if (!(reported.fetch_or(bit) & bit))
                LOG_WARN("[MapZones] %s at +0x%llX holds %u, not 0 or 1, so it is treated as unset. "
                    "The offset is probably wrong for this game build.",
                    name, (unsigned long long)off, (unsigned)raw);
            return false;
        }
        return raw == 1;
    };
    out.isSanctuary     = readFlag(OFF_SPAWNER_bJuvenilesZone, "bJuvenilesZone");
    out.isMigrating     = readFlag(OFF_SPAWNER_bMigrateHere,   "bMigrateHere");
    out.isMassMigration = readFlag(OFF_SPAWNER_bBecameMassMig, "bBecameMassMigration");
    out.isActive        = readFlag(OFF_SPAWNER_bStayActive,    "bStayActive");

    mem::safeRead(actor + OFF_SPAWNER_bEligibleForSpeciesMigration, out.eligibleForSpeciesMigration);
    mem::safeRead(actor + OFF_SPAWNER_bEligibleForPlayerMigration,  out.eligibleForPlayerMigration);
    mem::safeRead(actor + OFF_SPAWNER_bShouldUseMigration, out.usesMigration);
    out.actorPtr = actor;
    mem::safeRead(actor + OFF_SPAWNER_MasterMigrationZone, out.masterMigrationZone);

    // Diagnostic counts. TArray is {T* Data; int32 Num; int32 Max}, so the
    // count sits 8 bytes in; nothing dereferences Data here.
    mem::safeRead(actor + OFF_SPAWNER_MigrationVisitorIDs + 8, out.migrationVisitorCount);
    mem::safeRead(actor + OFF_SPAWNER_NumberOfActivations, out.numberOfActivations);

    // Values, not just the count — and at BOTH plausible strides. int32 in a
    // TArray should be 4 bytes apart, but ETIFoodType "should" have been 1
    // and was 8, so the assumption gets tested rather than made. Whichever
    // column turns out to hold the player's id is the real stride.
    auto readIdArray = [](uintptr_t arrayAddr, int32_t count,
                          std::vector<int32_t>& s4, std::vector<int32_t>& s8) {
        s4.clear();
        s8.clear();
        if (count <= 0 || count > 64) return;
        uintptr_t data = 0;
        if (!mem::safeRead(arrayAddr, data) || !data) return;
        for (int32_t i = 0; i < count; ++i) {
            int32_t v4 = 0, v8 = 0;
            if (mem::safeRead(data + (size_t)i * 4, v4)) s4.push_back(v4);
            if (mem::safeRead(data + (size_t)i * 8, v8)) s8.push_back(v8);
        }
    };

    readIdArray(actor + OFF_SPAWNER_MigrationVisitorIDs, out.migrationVisitorCount,
                out.visitorIds4, out.visitorIds8);
    if (out.migrationVisitorCount < 0 || out.migrationVisitorCount > 4096) out.migrationVisitorCount = 0;
    if (out.numberOfActivations   < 0 || out.numberOfActivations   > 100000) out.numberOfActivations = 0;

    // The herbivore roster. Level configuration rather than live state, but
    // read per zone because a spawner is the only thing that carries it and
    // there is no cheaper place to get it from.
    ReadFoodTypeArray(actor + OFF_SPAWNER_AllHerbivoresList, out.herbivoreRoster);

    // Which species this migration is scoped to.
    //
    // [Correction] The old comment here said naming the types "needs
    // ETIFoodType's numeric values, which aren't in the dump". They are in
    // the dump, and reading them is what showed the list holds HERBIVORE
    // species — see FoodTypeName.
    ReadFoodTypeArray(actor + OFF_SPAWNER_MigrationDinoTypes, out.migrationDinoTypes);
    ReadFoodTypeArray(actor + OFF_SPAWNER_SpeciesMigrationDinoTypes, out.speciesMigrationDinoTypes);

    // A satellite zone of a multi-zone migration carries bMigrateHere with
    // an empty list, because SetupNewMigrationHere puts the DinoTypes on
    // the master. Read in isolation that looks like an unscoped migration
    // that applies to everyone, which is the opposite of the truth. Follow
    // the master pointer instead — verified as a spawner first, same as any
    // other cached pointer.
    if (out.migrationDinoTypes.empty() && out.masterMigrationZone &&
        out.masterMigrationZone != actor &&
        OffsetScanner::IsInstanceOf(out.masterMigrationZone, g_scanResults.edibleSpawnerClassObj))
    {
        ReadFoodTypeArray(out.masterMigrationZone + OFF_SPAWNER_MigrationDinoTypes,
                          out.migrationDinoTypes);
        out.inheritedDinoTypes = !out.migrationDinoTypes.empty();
    }

    out.migrationDinoTypeCount = (int32_t)out.migrationDinoTypes.size();

    // [Correction] Shape now comes from the spawner's own fields rather than
    // from "which component has a big enough size".
    //
    // That earlier approach was wrong, and TIEdibleSpawner's constructor
    // shows why: Box, Sphere AND AreaSpline are ALL created
    // unconditionally on every spawner, so all three pointers are always
    // non-null. Inferring from size then just picks whichever happens to
    // have been left above the threshold — and with UE's 32-unit defaults
    // for both an unset sphere and an unset box, most zones would have
    // fallen through every branch and been reported as splines.
    //
    // AreaShape (EShapes: 0 sphere, 1 box, 2 custom) says which shape is
    // meant. It took over from the old bToggleBox switch, which the game
    // removed. SplineShapePointsList is only populated by
    // GenerateSplineAreaPoints on spline zones, so a non-empty list is
    // positive evidence of one.
    uintptr_t sphere = 0, box = 0, spline = 0;
    mem::safeRead(actor + OFF_SPAWNER_Sphere,     sphere);
    mem::safeRead(actor + OFF_SPAWNER_Box,        box);
    mem::safeRead(actor + OFF_SPAWNER_AreaSpline, spline);

    // EShapes: 0 = E_Sphere, 1 = E_Box, 2 = E_Custom (the spline outline).
    mem::safeRead(actor + OFF_SPAWNER_AreaShape, out.areaShapeRaw);
    const bool toggleBox = (out.areaShapeRaw == 1);

    int32_t splinePointCount = 0;
    mem::safeRead(actor + OFF_SPAWNER_SplinePoints + 8, splinePointCount);
    const bool looksSpline = splinePointCount >= 3 && splinePointCount <= g_companionCfg.mapZoneMaxSplinePoints;

    if (!looksSpline && !toggleBox && sphere) {
        float radius = 0.0f;
        if (mem::safeRead(sphere + OFF_SHAPE_SphereRadius, radius) &&
            std::isfinite(radius) && radius >= g_companionCfg.mapZoneMinRadius)
        {
            // The shape component may sit at an offset from the actor root.
            out.worldX = baseX + ReadDouble(sphere + ETUM::g_cfg.offsets.sc_TranslationX);
            out.worldY = baseY + ReadDouble(sphere + ETUM::g_cfg.offsets.sc_TranslationY);
            out.shape  = ZoneShape::Sphere;
            out.radius = radius;
            return true;
        }
    }

    if (!looksSpline && box) {
        double ex = ReadDouble(box + OFF_SHAPE_BoxExtent);
        double ey = ReadDouble(box + OFF_SHAPE_BoxExtent + 8);
        if (std::isfinite(ex) && std::isfinite(ey) &&
            ex >= g_companionCfg.mapZoneMinRadius && ey >= g_companionCfg.mapZoneMinRadius)
        {
            out.worldX  = baseX + ReadDouble(box + ETUM::g_cfg.offsets.sc_TranslationX);
            out.worldY  = baseY + ReadDouble(box + ETUM::g_cfg.offsets.sc_TranslationY);
            out.shape   = ZoneShape::Box;
            out.extentX = ex;
            out.extentY = ey;
            return true;
        }
    }

    if (spline) {
        out.worldX = baseX;
        out.worldY = baseY;
        out.shape  = ZoneShape::Spline;

        uintptr_t data = 0;
        int32_t   num  = 0;
        if (mem::safeRead(actor + OFF_SPAWNER_SplinePoints, data) &&
            mem::safeRead(actor + OFF_SPAWNER_SplinePoints + 8, num) &&
            data && num > 0 && num <= g_companionCfg.mapZoneMaxSplinePoints)
        {
            std::vector<std::pair<double, double>> pts;
            pts.reserve((size_t)num);
            double sumX = 0.0, sumY = 0.0;

            for (int32_t i = 0; i < num; ++i) {
                uintptr_t p = data + (size_t)i * SPLINE_POINT_STRIDE;
                double px = 0.0, py = 0.0;
                if (!mem::safeRead(p, px) || !mem::safeRead(p + 8, py)) break;
                if (!std::isfinite(px) || !std::isfinite(py)) break;
                pts.emplace_back(px, py);
                sumX += px; sumY += py;
            }

            // The list could plausibly hold either world positions or
            // offsets from the actor, and the dump can't tell us which.
            // Decided from the data instead: if the points' centroid is
            // already near the actor, they are world-space; if it sits near
            // the origin while the actor is far from it, they are local and
            // need the actor's position added. Logged once per discovery so
            // the interpretation is visible rather than assumed.
            if (pts.size() >= 3) {
                double cx = sumX / (double)pts.size();
                double cy = sumY / (double)pts.size();
                double distToActor = std::hypot(cx - baseX, cy - baseY);
                double distToOrigin = std::hypot(cx, cy);

                if (distToActor > distToOrigin) {
                    for (auto& pt : pts) { pt.first += baseX; pt.second += baseY; }
                }
                out.outline = std::move(pts);
            }
        }
        return true;
    }

    return false; // no usable shape — omitted rather than drawn at a guess
}


// The discrete state of a zone, folded into one integer so "did anything
// change" is a comparison rather than a field-by-field diff.
//
// Deliberately covers ONLY the flip-flop state: the flags, the species
// list, and whether the manager currently names this as the mass migration
// zone. Position, radius and outline are level geometry and never move, so
// including them would just add cost. If a zone's geometry ever does
// change, that arrives via rediscovery, not here.
static uint64_t ZoneStateFingerprint(const MapZone& z)
{
    uint64_t h = 1469598103934665603ull; // FNV-1a offset basis
    auto mix = [&h](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };

    mix(z.isMigrating       ? 1u : 0u);
    mix(z.isMassMigration   ? 1u : 0u);
    mix(z.isActive          ? 1u : 0u);
    mix(z.eligibleForSpeciesMigration ? 1u : 0u);
    mix(z.eligibleForPlayerMigration ? 1u : 0u);
    for (uint8_t sp : z.speciesMigrationDinoTypes) mix((uint64_t)sp);
    mix(z.isLastMassMigrationZone ? 1u : 0u);
    mix(z.usesMigration     ? 1u : 0u);
    mix((uint64_t)z.numberOfActivations);
    // Patrol ownership changes are state changes: a zone becoming yours is
    // exactly the event the overlay needs to react to.

    // Order matters here and that is fine — the game rebuilds this list
    // rather than shuffling it, so a reorder means a real change.
    for (uint8_t t : z.migrationDinoTypes) mix((uint64_t)t + 0x100);

    return h;
}

void MapZoneTracker::StartWatch(std::function<void(const std::vector<MapZone>&)> onChanged,
                                unsigned intervalMs)
{
    if (m_watchRunning.exchange(true)) return; // already watching

    m_onChanged = std::move(onChanged);
    m_watchIntervalMs = intervalMs ? intervalMs : 1000;
    m_watchThread = std::thread(&MapZoneTracker::watchLoop, this);

    LOG_DIAG("[MapZones] Change watcher started (%u ms).", m_watchIntervalMs);
}

void MapZoneTracker::StopWatch()
{
    if (!m_watchRunning.exchange(false)) return;
    if (m_watchThread.joinable()) m_watchThread.join();
    LOG_DIAG("[MapZones] Change watcher stopped.");
}

void MapZoneTracker::watchLoop()
{
    // The first pass establishes the baseline and pushes nothing. Otherwise
    // every zone would look "changed" the moment the watcher starts and the
    // first tick would be a full broadcast.
    bool primed = false;

    while (m_watchRunning.load(std::memory_order_relaxed))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(m_watchIntervalMs));
        if (!m_watchRunning.load(std::memory_order_relaxed)) break;

        std::vector<MapZone> changed;
        {
            std::lock_guard<std::mutex> lk(m_mtx);

            // Never triggers discovery — that is GetZones' job and it is
            // expensive. If nothing has been discovered yet, the watcher has
            // nothing to watch and simply waits.
            if (!m_discovered || m_actors.empty()) continue;

            // The watcher folds isLastMassMigrationZone into each
            // zone's fingerprint, and that flag comes from m_status — which
            // used to be refreshed only by GetZones. Slowing the poll to
            // 120s left the watcher comparing live zone flags against a
            // manager snapshot up to two minutes old, so the flag flipped
            // on and off as the two disagreed and every flip pushed. That
            // is the mass migration zone appearing and vanishing far faster
            // than its configured window: mostly churn, not the game.
            //
            // One extra pointer chase per tick, against a spawner already
            // verified.
            for (uintptr_t a : m_actors)
                if (readSystemStatus(a, m_status)) break;

            for (uintptr_t actor : m_actors) {
                MapZone z;
                if (!readZone(actor, z)) continue;

                // Same match the refresh does, so a mass migration that the
                // flag sampling misses still registers as a change here.
                if (m_status.valid && m_status.lastMassMigrationZone == actor)
                    z.isLastMassMigrationZone = true;

                const uint64_t fp = ZoneStateFingerprint(z);
                auto it = m_lastState.find(actor);
                if (it == m_lastState.end()) {
                    m_lastState.emplace(actor, fp);
                    if (primed) changed.push_back(z);   // newly discovered zone
                } else if (it->second != fp) {
                    it->second = fp;
                    changed.push_back(z);
                }
            }
        }

        if (!primed) { primed = true; continue; }
        if (changed.empty()) continue;

        // bStayActive is how a mass migration marks zones, so this is the
        // clearest window onto mass migration timing.
        for (const auto& z : changed) {
            if (z.isActive)
                LOG_DIAG("[MapZones] bStayActive SET on zone (%.0f, %.0f) — "
                    "sanctuary=%d migrating=%d.",
                    z.worldX, z.worldY, (int)z.isSanctuary, (int)z.isMigrating);
        }

        LOG_BASIC("[MapZones] %zu zone(s) changed state — pushing.", changed.size());

        // Called outside the lock: the callback reaches into the companion
        // server's session map and enqueues sends, and holding a zone lock
        // across that is how deadlocks get built.
        if (m_onChanged) m_onChanged(changed);
    }
}

std::vector<MapZone> MapZoneTracker::GetZones()
{
    std::lock_guard<std::mutex> lk(m_mtx);

    if (!m_discovered ||
        (GetTickCount64() - m_lastDiscoveryMs) > (uint64_t)ETUM::companion::g_companionCfg.mapZoneRediscoverIntervalMs)
    {
        // Kicked off in the background and NOT waited for — see
        // m_discoveryRunning. The first request after enabling the overlay
        // returns an empty list; the one after it has the zones.
        startBackgroundDiscovery();
    }

    std::vector<MapZone> zones;
    zones.reserve(m_actors.size());

    size_t failed = 0;
    for (uintptr_t actor : m_actors) {
        MapZone z;
        if (readZone(actor, z)) zones.push_back(z);
        else ++failed;
    }

    // A sample of the raw reads, logged once per discovery rather than per
    // request. Lets the offsets be checked against the game independently
    // of the client — if a radius reads as single digits here, the problem
    // is the offset, not the rendering.
    if (!m_loggedSample && !zones.empty()) {
        m_loggedSample = true;

        // Distribution across ALL zones, not just the sample. Five samples
        // turned out to be badly unrepresentative — the first two were
        // template actors sitting at (0,0) with every flag clear — and the
        // combinations that actually occur are what decide whether the
        // overlay's categories make sense.
        size_t nSanct = 0, nMig = 0, nMass = 0, nActive = 0, nAtOrigin = 0,
               nSpecies = 0, nPlayer = 0, nSpeciesTypes = 0;
        for (const auto& z : zones) {
            if (z.isSanctuary) ++nSanct;
            if (z.isMigrating) ++nMig;
            if (z.isMassMigration) ++nMass;
            if (z.isActive) ++nActive;
            if (z.eligibleForSpeciesMigration) ++nSpecies;
            if (z.eligibleForPlayerMigration) ++nPlayer;
            if (!z.speciesMigrationDinoTypes.empty()) ++nSpeciesTypes;
            if (z.worldX == 0.0 && z.worldY == 0.0) ++nAtOrigin;
        }
        size_t nUsesMig = 0, nMigOnly = 0;
        for (const auto& z : zones) {
            if (z.usesMigration) ++nUsesMig;
            if (z.usesMigration && !z.isSanctuary) ++nMigOnly;
        }
        LOG_DIAG("[MapZones] bShouldUseMigration set on %zu zones; %zu of those are not "
            "sanctuaries.", nUsesMig, nMigOnly);

        LOG_DIAG("[MapZones] Flags across %zu zones: sanctuary=%zu | migrating=%zu "
            "massMigration=%zu active=%zu | speciesEligible=%zu playerEligible=%zu "
            "speciesTypesSet=%zu | at-origin=%zu",
            zones.size(), nSanct, nMig, nMass, nActive, nSpecies, nPlayer,
            nSpeciesTypes, nAtOrigin);

        size_t n = zones.size() < 5 ? zones.size() : 5;
        for (size_t i = 0; i < n; ++i) {
            const auto& z = zones[i];
            LOG_DIAG("[MapZones] sample %zu: shape=%d areaShapeRaw=%u pos=(%.0f, %.0f) "
                "radius=%.0f extent=(%.0f, %.0f) sanctuary=%d "
                "migrating=%d mass=%d active=%d dinoTypes=%d speciesEligible=%d "
                "playerEligible=%d speciesTypes=%zu outlinePts=%zu",
                i, (int)z.shape, (unsigned)z.areaShapeRaw, z.worldX, z.worldY,
                z.radius, z.extentX, z.extentY,
                (int)z.isSanctuary,
                (int)z.isMigrating, (int)z.isMassMigration, (int)z.isActive,
                z.migrationDinoTypeCount, (int)z.eligibleForSpeciesMigration,
                (int)z.eligibleForPlayerMigration, z.speciesMigrationDinoTypes.size(),
                z.outline.size());
        }
    }

    // MIGRATION zones, per refresh, tallied by species.
    //
    // [Correction] This block used to treat bStayActive as a third kind of
    // "live", lumping it in with bMigrateHere and bBecameMassMigration. It
    // isn't one. bStayActive is a patrol or sanctuary zone holding itself
    // open; it says nothing about a migration, and counting it inflated
    // the live total with zones nobody was asking about. A migration zone
    // is bMigrateHere or bBecameMassMigration, full stop. Stay-active
    // zones are still counted, separately and clearly labelled, because
    // "82 zones, 0 migrations, 9 merely stay-active" is a different
    // diagnosis from "82 zones, nothing happening at all".
    //
    // The per-species tally is the point of the whole block: it produces
    // exactly the number a player reads off the in-game map, so the two
    // can be compared directly. If the game shows six Hypsilophodon
    // migrations and this line says one, the read is wrong. If it says
    // six too, the read is right and the overlay is what's losing them.
    {
        std::string migLine;
        size_t nMigration = 0, nStayActiveOnly = 0, nMass = 0, nStaged = 0;

        // ETIFoodType -> how many migration zones name it. Fixed-size
        // rather than a map: the enum tops out at 90 and this runs on
        // every refresh.
        int perSpecies[256] = {0};

        for (const auto& z : zones) {
            const bool isMigration = z.isMigrating || z.isMassMigration;
            if (!isMigration) {
                if (z.isActive) ++nStayActiveOnly;
                continue;
            }

            ++nMigration;
            if (z.isMassMigration) ++nMass;

            // Flagged but never activated: bMigrateHere set, no species
            // named, NumberOfActivations still zero. Counted apart from
            // running migrations because conflating the two is what made
            // every species look like it had zones it didn't.
            if (z.migrationDinoTypes.empty()) ++nStaged;

            for (uint8_t t : z.migrationDinoTypes) if (t) ++perSpecies[t];

            char buf[512];
            snprintf(buf, sizeof(buf),
                " | (%.0f,%.0f) mig=%d mass=%d stay=%d "
                "master=%s inherited=%d visitors=%d activations=%d types=[",
                z.worldX, z.worldY, (int)z.isMigrating, (int)z.isMassMigration,
                (int)z.isActive,
                z.masterMigrationZone ? "yes" : "no", (int)z.inheritedDinoTypes,
                z.migrationVisitorCount, z.numberOfActivations);
            migLine += buf;

            // None entries are unfilled slots, not species. They match no
            // player and only made these lines unreadable.
            bool firstT = true;
            for (uint8_t t : z.migrationDinoTypes) {
                if (t == 0) continue;
                if (!firstT) migLine += ",";
                firstT = false;
                migLine += FoodTypeName(t);
            }
            migLine += "]";
        }

        // Refreshed here so it reflects the same instant as the zone flags
        // just read, and so "no migrations" always arrives with the reason.
        //
        // This used to try m_actors.front() alone and reported the
        // manager unreachable on every refresh. The first two discovered
        // actors sit at (0,0) with every flag clear — they are template or
        // unplaced spawners, and their MigrationManager was never wired up.
        // A placed spawner has it. Walking until one answers costs at most
        // a handful of null reads and only runs once per refresh.
        for (uintptr_t a : m_actors)
            if (readSystemStatus(a, m_status)) break;

        // Match the manager's LastSetMassMigrationZone back to a zone.
        //
        // A mass migration configured down to a one-minute window can start
        // and finish between two 15-second polls, so bBecameMassMigration
        // may never be observed set. This pointer outlives the flag — the
        // manager keeps naming the last zone it chose — so it catches mass
        // migrations the flag sampling misses entirely, and a change in it
        // is logged the moment it is seen.
        if (m_status.valid && m_status.lastMassMigrationZone) {
            for (auto& z : zones)
                if (z.actorPtr == m_status.lastMassMigrationZone)
                    z.isLastMassMigrationZone = true;

            if (m_status.lastMassMigrationZone != m_lastSeenMassMigZone) {
                m_lastSeenMassMigZone = m_status.lastMassMigrationZone;
                double mx = 0, my = 0; bool flagStillSet = false;
                for (const auto& z : zones)
                    if (z.isLastMassMigrationZone) {
                        mx = z.worldX; my = z.worldY; flagStillSet = z.isMassMigration;
                    }
                LOG_BASIC("[MapZones] Mass migration zone CHANGED to (%.0f, %.0f) — "
                    "bBecameMassMigration currently %s. If that reads 0, the window "
                    "opened and closed between polls.",
                    mx, my, flagStillSet ? "set" : "clear");
            }
        }

        if (m_status.valid) {
            LOG_DIAG("[MapZones] Manager: migrationSystem=%s massMigration=%s removeAll=%s | "
                "spawners=%d herbivoresTracked=%d | lastMassMigZone=%s | "
                "checks: migration=%.0fs massMigration=%.0fs",
                m_status.migrationSystemEnabled ? "ENABLED" : "DISABLED",
                m_status.massMigrationEnabled ? "ENABLED" : "DISABLED",
                m_status.eventuallyRemoveAll ? "yes" : "no",
                m_status.allEdibleSpawners,
                m_status.allHerbivoresToCheck,
                m_status.lastMassMigrationZone ? "set" : "never set",
                m_status.timeBetweenMigrationChecks,
                m_status.timeToCheckMassMigration);
        } else {
            LOG_WARN("[MapZones] Migration manager unreachable — cannot say whether "
                "migrations are disabled or merely idle.");
        }

        if (nMigration == 0) {
            LOG_DIAG("[MapZones] No migration zones this refresh "
                "(%zu zones total, %zu merely stay-active).",
                zones.size(), nStayActiveOnly);
        } else {
            // "staged" rather than "never activated": migration zones move
            // when the food at the current one is eaten, not on a timer
            // (TimeBetweenMigrationChecks is a check interval, not a
            // rotation). On a quiet server nothing is eaten, so nothing
            // rotates and the initial draw simply persists. A zone with no
            // species list is one that has not been drawn, which is a
            // normal resting state, not a fault.
            LOG_DIAG("[MapZones] %zu migration zone(s) of %zu — %zu drawn, %zu undrawn "
                "(flagged, no species list), %zu mass; "
                "%zu other zones stay-active:%s",
                nMigration, zones.size(), nMigration - nStaged, nStaged, nMass,
                nStayActiveOnly, migLine.c_str());

            // The line to hold against the in-game map.
            std::string tally;
            for (int v = 0; v < 256; ++v) {
                if (!perSpecies[v]) continue;
                if (!tally.empty()) tally += " ";
                tally += FoodTypeName((uint8_t)v);
                tally += "=";
                tally += std::to_string(perSpecies[v]);
            }
            if (tally.empty())
                LOG_WARN("[MapZones] %zu migration zone(s) but NOT ONE names a species — "
                    "MigrationDinoTypes is empty everywhere, so no player can match.",
                    nMigration);
            else
                LOG_DIAG("[MapZones] Migration zones per species: %s", tally.c_str());
        }

        // The herbivore roster is level config, so it only needs saying
        // once. It no longer decides anything in GET_MAP_ZONES — see the
        // reverted branch there — but it is still the cheapest check that
        // FOODTYPE_STRIDE is right, because its length is known from the
        // CDO's AddDefaulted(10). Ten entries, ten species: stride correct.
        // Ten entries, two species: stride wrong again.
        if (!m_loggedRoster && !zones.empty() && !zones[0].herbivoreRoster.empty()) {
            m_loggedRoster = true;
            std::string roster;
            for (uint8_t t : zones[0].herbivoreRoster) {
                if (t == 0) continue;
                if (!roster.empty()) roster += ",";
                roster += FoodTypeName(t);
            }
            // "10 entries, all None" is the failure this is really
            // watching for: the CDO does AllHerbivoresList.AddDefaulted(10),
            // so an array of Nones means the level never populated it and
            // the herbivore test in GET_MAP_ZONES is falling back to the
            // species check.
            size_t nReal = 0;
            for (uint8_t t : zones[0].herbivoreRoster) if (t != 0) ++nReal;
            LOG_DIAG("[MapZones] AllHerbivoresList (%zu entries, %zu populated): %s",
                zones[0].herbivoreRoster.size(), nReal, roster.c_str());
            if (nReal == 0)
                LOG_WARN("[MapZones] AllHerbivoresList is all None — level never set it.");
        }
    }

    // If most of the cached pointers stopped verifying, the level almost
    // certainly changed underneath us. Rediscover once, immediately, rather
    // than serving an empty overlay until the next scheduled pass.
    if (!m_actors.empty() && failed > m_actors.size() / 2) {
        LOG_WARN("[MapZones] %zu of %zu cached zone actors failed verification — rediscovering.",
            failed, m_actors.size());
        // Background again, for the same reason. The caller keeps the zones
        // that DID verify this time rather than getting nothing at all.
        startBackgroundDiscovery();
    }

    return zones;
}

void RegisterMapZoneLayouts()
{
    ETUM::layouts::Add("TIEdibleSpawner", "Box", &OFF_SPAWNER_Box);
    ETUM::layouts::Add("TIEdibleSpawner", "Sphere", &OFF_SPAWNER_Sphere);
    ETUM::layouts::Add("TIEdibleSpawner", "AreaSpline", &OFF_SPAWNER_AreaSpline);
    ETUM::layouts::Add("TIEdibleSpawner", "bShouldUseMigration", &OFF_SPAWNER_bShouldUseMigration);
    ETUM::layouts::Add("TIEdibleSpawner", "AreaShape", &OFF_SPAWNER_AreaShape);
    ETUM::layouts::Add("TIEdibleSpawner", "bJuvenilesZone", &OFF_SPAWNER_bJuvenilesZone);
    ETUM::layouts::Add("TIEdibleSpawner", "MigrationDinoTypes", &OFF_SPAWNER_MigrationDinoTypes);
    ETUM::layouts::Add("TIEdibleSpawner", "bBecameMassMig", &OFF_SPAWNER_bBecameMassMig);
    ETUM::layouts::Add("TIEdibleSpawner", "bStayActive", &OFF_SPAWNER_bStayActive);
    ETUM::layouts::Add("TIEdibleSpawner", "bMigrateHere", &OFF_SPAWNER_bMigrateHere);
    ETUM::layouts::Add("TIEdibleSpawner", "AllHerbivoresList", &OFF_SPAWNER_AllHerbivoresList);
    ETUM::layouts::Add("TIEdibleSpawner", "MasterMigrationZone", &OFF_SPAWNER_MasterMigrationZone);
    ETUM::layouts::Add("TIEdibleSpawner", "MigrationVisitorIDs", &OFF_SPAWNER_MigrationVisitorIDs);
    ETUM::layouts::Add("TIEdibleSpawner", "NumberOfActivations", &OFF_SPAWNER_NumberOfActivations);
    ETUM::layouts::Add("TIEdibleSpawner", "MigrationManager", &OFF_SPAWNER_MigrationManager);
    ETUM::layouts::Add("TIMigrationManager", "AllEdibleSpawners", &OFF_MGR_AllEdibleSpawners);
    ETUM::layouts::Add("TIMigrationManager", "LastSetMassMigZone", &OFF_MGR_LastSetMassMigZone);
    ETUM::layouts::Add("TIMigrationManager", "AllHerbivoresToCheck", &OFF_MGR_AllHerbivoresToCheck);
    ETUM::layouts::Add("TIMigrationManager", "bShouldHaveMassMig", &OFF_MGR_bShouldHaveMassMig);
    ETUM::layouts::Add("TIMigrationManager", "TimeToCheckMassMig", &OFF_MGR_TimeToCheckMassMig);
    ETUM::layouts::Add("TIMigrationManager", "TimeBetweenMigChecks", &OFF_MGR_TimeBetweenMigChecks);
    ETUM::layouts::Add("TIMigrationManager", "bEventuallyRemoveAll", &OFF_MGR_bEventuallyRemoveAll);
    ETUM::layouts::Add("TIMigrationManager", "bMigrationSystemEnabled", &OFF_MGR_bMigrationSystemEnabled);
    ETUM::layouts::Add("TIMigrationManager", "ActiveZonePerSpecies", &OFF_MGR_ActiveZonePerSpecies);
    ETUM::layouts::Add("TIEdibleSpawner", "SplinePoints", &OFF_SPAWNER_SplinePoints);
    ETUM::layouts::Add("TIEdibleSpawner", "bEligibleForSpeciesMigration", &OFF_SPAWNER_bEligibleForSpeciesMigration);
    ETUM::layouts::Add("TIEdibleSpawner", "bEligibleForPlayerMigration", &OFF_SPAWNER_bEligibleForPlayerMigration);
    ETUM::layouts::Add("TIEdibleSpawner", "SpeciesMigrationDinoTypes", &OFF_SPAWNER_SpeciesMigrationDinoTypes);
    ETUM::layouts::Add("SphereComponent", "SphereRadius", &OFF_SHAPE_SphereRadius);
    ETUM::layouts::Add("BoxComponent", "BoxExtent", &OFF_SHAPE_BoxExtent);
}

} // namespace ETUM::companion
