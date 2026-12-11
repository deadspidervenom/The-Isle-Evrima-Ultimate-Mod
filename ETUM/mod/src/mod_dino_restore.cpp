// ============================================================
// PURPOSE: mod_dino_restore.h implementation. Track B (primary): parses
//          the full FTIPlayerData struct captured via the GetCharacterData
//          hook and writes one JSON snapshot file per fire. Track A
//          (fallback): the original ring-buffer implementation.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <unordered_map>
#include <mutex>
#include <algorithm>
#include <sstream>
#include <fstream>
#include <chrono>
#include <atomic>
#include <vector>

#include "mod_dino_restore.h"
#include "mod_dino_folders.h"   // per-dino-life folder lifecycle
#include "mod_memory.h"
#include "mod_offset_scanner.h"
#include "mod_config.h"
#include "mod_layouts.h"
#include "mod_companion_config.h"
#include "mod_features.h"        // SnapshotCapture gate in MaybeCaptureFromHeartbeat
#include "mod_event_rewards.h"   // CheckEventRewards, called from CallAndCaptureNow
#include "mod_custom_prime.h"
#include "mod_companion_json.h"   // json::JsonEscape
#include "mod_json_value.h"       // ETUM::json::Parse — nested-JSON tree parser for ParseJsonToSnapshot
#include "mod_killfeed.h"       // TakeLastHitter/AppendDeath — the death edge below is the only consumer
#include "mod_logger.h"

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::dino_restore {

// ETUM::companion::json is a SIBLING namespace to ETUM::dino_restore, not an
// ancestor — unqualified `json::JsonEscape(...)` below would NOT resolve
// without this alias (unqualified lookup only walks enclosing scopes,
// never sibling ones).
namespace json = ETUM::companion::json;

// off::* field-offset constants moved to mod_dino_restore.h so
// mod_dino_apply.cpp (the write/restore path) can share the exact same
// source-of-truth table instead of duplicating it — see mod_dino_restore.h.



namespace {

// Deliberately wall-clock, NOT GetTickCount64 like most of this project's
// internal timestamps (see e.g. mod_companion_bans.cpp's own note on why
// IT uses ticks) — the point is the project owner inspecting
// snapshot files directly to confirm capture is working, so both the
// filename and the JSON's capturedAtMs need to mean something at a
// glance (sortable, correlates to a real moment they can remember/check
// against), not just be internally self-consistent.
uint64_t WallClockEpochMs()
{
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// Cache of every FName (mutation slot etc.) this session has successfully
// decoded read-side, keyed by resolved string -> (ComparisonIndex, Number).
// Populated as a side effect of readFNameFieldA below — costs nothing extra
// since every capture already resolves these names. Exists so the WRITE
// side (mod_dino_apply.cpp, restoring a snapshot's mutation slots) can find
// an existing FName's index without needing a fresh FNamePool-interning
// capability of its own: any mutation name that has ever appeared on any
// player's dino this session (which is by definition every name a restore
// could plausibly need to write back) will already be here. A cache miss
// only happens for a name never seen this session (cold-start edge case,
// not the common path on a populated server) — callers must handle that by
// leaving the slot as "None" rather than guessing an index.
std::mutex s_fnameCacheMtx;
std::unordered_map<std::string, std::pair<int32_t, int32_t>> s_fnameCache;

// FCustomizerDataBase (the customizer/appearance struct
// nested inside both TISpawnData and TIPlayerData) is NOT a plain struct —
// per Shared-Solution-main's real FCustomizerDataBase.hpp, it inherits
// from Epic's own FTableRowBase, which declares a virtual destructor (and
// other virtuals in editor builds), meaning every instance carries a
// vtable pointer as its first 8 bytes. Building a fresh CustomizerData
// buffer from scratch (mod_dino_apply.cpp) left that gap at all-zero — a
// NULL vtable pointer — which is a very strong match for the SEH fault
// isolated to AddSpawnRequest (the only call in the restore sequence that
// actually touches this struct type, plausibly via something like the
// real ATIGameModeBase::ValidateAndSanitizeColors visible in that same
// repo, which takes an FCustomizerDataBase and would dereference its
// vtable).
//
// IMPORTANT — where this value comes from: NOT from GetCharacterData's
// return value. That return lands in our own locally-allocated,
// zero-initialized params buffer (see CallAndCaptureNow's `buf`), and
// UE's return-value marshaling is reflection-property-driven — it
// faithfully populates every UPROPERTY field (which is why bIsFemale,
// colors, etc. all read correctly from that buffer), but a vtable pointer
// is pure C++ ABI state, invisible to reflection entirely. That marshaled
// copy never receives a real vtable value — it reads as zero on every
// single capture, no matter how many run, which is exactly the bug: the
// first version of this cache tried to source it from readCustomizer's
// `base` (the marshaled buffer) and could never succeed.
//
// The value now comes from CaptureCustomizerVtableFromLiveCharacter,
// reading TICharacterBase::CustomizerData directly off the LIVE character
// object itself (confirmed via the UE4SS_ObjectDump.txt: StructProperty
// /Script/TheIsle.TICharacterBase:CustomizerData at offset 0x1470,
// completely separate from TIPlayerData's own CustomizedData field/offset
// — this is the live gameplay object's own direct property, genuinely
// constructed in place by the engine at spawn time, not a marshaled
// copy). The vtable pointer is a per-TYPE constant (same for every
// instance of this struct in the process), so one cached value correctly
// serves both write sites (TISpawnData.CustomizerData and
// PlayerData.CustomizedData — the same WriteCustomizer helper builds both).
std::mutex s_customizerVtableMtx;
uintptr_t  s_customizerVtable = 0;

// Live ATICharacterBase's own CustomizerData field — see s_customizerVtable's
// comment above for the full "why this offset, not off::CustomizedData" story.
// (the position of this field comes from offsets.ini: [ATICharacterBase] CustomizerData)

// Reads the vtable pointer directly off a LIVE character object's own
// CustomizerData field (NOT the marshaled GetCharacterData return value —
// see s_customizerVtable's comment for why that never works). Safe/cheap
// to call on every capture — no-ops immediately once cached.
// [Admin free-cam crash] True if `a` points inside the main module's mapped
// image. A C++ vtable for a /Script/TheIsle type is compiled data living in
// the game executable's .rdata, so a genuine FCustomizerDataBase vtable
// pointer always satisfies this; heap addresses (where UObject instances and
// their neighbours live) never do. Computed once from the PE headers.
static bool AddrInMainImage(uintptr_t a)
{
    static uintptr_t s_base = 0, s_end = 0;
    if (!s_end) {
        HMODULE h = GetModuleHandleW(nullptr);
        if (!h) return false;
        auto base = reinterpret_cast<uintptr_t>(h);
        auto dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        auto nt   = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
        s_base = base;
        s_end  = base + nt->OptionalHeader.SizeOfImage;
    }
    return a >= s_base && a < s_end;
}

// Reads the vtable pointer directly off a LIVE character object's own
// CustomizerData field.
//
// [Admin free-cam crash] The validation below is the second line of defence
// behind ClassifyPawn, and it earns its place because this cache is the
// single most dangerous piece of state in the mod: it is written once,
// cached for the whole session, and then stamped as a VTABLE POINTER into
// every struct handed back to the engine (WriteCustomizer, feeding both
// TISpawnData.CustomizerData and PlayerData.CustomizedData). A wrong value
// here does not fail locally — the engine calls a virtual through it and the
// server dies, potentially minutes later, in an unrelated player's restore.
//
// The specific way that happened: called with an admin free-cam pawn, this
// read 0x1470 off an object whose last property (BP_AdminPawn_C::Camera)
// ends at 0x3C8 — roughly 4KB past the end of the allocation, into whatever
// heap followed it. mem::safeRead succeeds there because the page is mapped,
// so a nonzero garbage value was cached permanently and silently. Requiring
// the value to look like a real vtable (itself in-image, and its first slot
// a code pointer that is also in-image) rejects that categorically, whatever
// the pawn turns out to be.
void CaptureCustomizerVtableFromLiveCharacter(uintptr_t characterPtr)
{
    std::lock_guard<std::mutex> lk(s_customizerVtableMtx);
    if (s_customizerVtable) return;
    uintptr_t vtbl = 0;
    if (!mem::safeRead(characterPtr + g_cfg.offsets.char_CustomizerData, vtbl) || !vtbl) return;

    uintptr_t firstSlot = 0;
    const bool looksLikeVtable =
        AddrInMainImage(vtbl) &&
        mem::safeRead(vtbl, firstSlot) &&
        AddrInMainImage(firstSlot);

    if (!looksLikeVtable) {
        LOG_WARN("[DinoRestore] Rejected implausible FCustomizerDataBase vtable 0x%llX "
                 "read from character 0x%llX (first slot 0x%llX) — not in the main "
                 "module image. NOT caching it; a bad value here corrupts every later "
                 "restore. If this repeats for real dinosaurs, [ATICharacterBase] CustomizerData "
                 "(0x%llX in offsets.ini) has drifted and needs refreshing from an object dump.",
                 (unsigned long long)vtbl, (unsigned long long)characterPtr,
                 (unsigned long long)firstSlot,
                 (unsigned long long)g_cfg.offsets.char_CustomizerData);
        return;
    }

    s_customizerVtable = vtbl;
    LOG_DIAG("[DinoRestore] Cached FCustomizerDataBase vtable 0x%llX (validated in-image).",
              (unsigned long long)vtbl);
}

// Read an FName field at `addr` (8 bytes: int32 ComparisonIndex + int32
// Number) and resolve it to a narrow string via the offset scanner's
// public resolver. Empty string = unset slot ("None") or resolve failure
// — both are valid/expected for most mutation slots most of the time.
std::string readFNameFieldA(uintptr_t addr)
{
    int32_t compIdx = 0, number = 0;
    if (!mem::safeRead(addr, compIdx)) return {};
    if (!mem::safeRead(addr + 0x04, number)) return {};
    if (!compIdx) return {}; // index 0 == "None"
    std::string resolved = OffsetScanner::ResolveFNameToStringA((uint32_t)compIdx, number);
    if (!resolved.empty()) {
        std::lock_guard<std::mutex> lk(s_fnameCacheMtx);
        s_fnameCache[resolved] = { compIdx, number };
    }
    return resolved;
}

LinearColorSnap readLinearColor(uintptr_t addr)
{
    LinearColorSnap c;
    mem::safeRead(addr + 0x00, c.r);
    mem::safeRead(addr + 0x04, c.g);
    mem::safeRead(addr + 0x08, c.b);
    mem::safeRead(addr + 0x0C, c.a);
    return c;
}

CustomizerSnapshot readCustomizer(uintptr_t base)
{
    CustomizerSnapshot c;
    mem::safeRead(base + off::cust::bIsFemale, c.isFemale);
    mem::safeRead(base + off::cust::SkinVariation, c.skinVariation);
    mem::safeRead(base + off::cust::PatternIndex, c.patternIndex);
    mem::safeRead(base + off::cust::ThemeIndex, c.themeIndex);
    c.maleDisplayColor = readLinearColor(base + off::cust::MaleDisplayColor);
    c.markingsColor    = readLinearColor(base + off::cust::MarkingsColor);
    c.bodyColor        = readLinearColor(base + off::cust::BodyColor);
    c.flankColor       = readLinearColor(base + off::cust::FlankColor);
    c.underbellyColor  = readLinearColor(base + off::cust::UnderbellyColor);
    c.teethColor       = readLinearColor(base + off::cust::TeethColor);
    c.mouthColor       = readLinearColor(base + off::cust::MouthColor);
    c.clawsColor       = readLinearColor(base + off::cust::ClawsColor);
    c.detail1Color     = readLinearColor(base + off::cust::Detail1Color);
    c.eyesColor        = readLinearColor(base + off::cust::EyesColor);
    c.skinCode         = mem::readFStringA(base + off::cust::SkinCode);
    return c;
}

NutrientsSnapshot readNutrients(uintptr_t base)
{
    NutrientsSnapshot n;
    mem::safeRead(base + off::nutr::CarbValue, n.carbValue);
    mem::safeRead(base + off::nutr::ProteinValue, n.proteinValue);
    mem::safeRead(base + off::nutr::LipidValue, n.lipidValue);
    mem::safeRead(base + off::nutr::LastNutrientEaten, n.lastNutrientEaten);
    mem::safeRead(base + off::nutr::bMalnutrition, n.malnutrition);
    mem::safeRead(base + off::nutr::BonesValue, n.bonesValue);
    mem::safeRead(base + off::nutr::CannibalValue, n.cannibalValue);
    mem::safeRead(base + off::nutr::MagyValue, n.magyValue);
    mem::safeRead(base + off::nutr::RottenFleshValue, n.rottenFleshValue);
    mem::safeRead(base + off::nutr::MushroomsValue, n.mushroomsValue);
    return n;
}

NegativeEffectsSnapshot readNegativeEffects(uintptr_t base)
{
    NegativeEffectsSnapshot e;
    mem::safeRead(base + off::neg::bSlovenly, e.slovenly);
    mem::safeRead(base + off::neg::bFluidDeficient, e.fluidDeficient);
    mem::safeRead(base + off::neg::bHasCataracts, e.hasCataracts);
    mem::safeRead(base + off::neg::bGlassBones, e.glassBones);
    mem::safeRead(base + off::neg::bIsSickState, e.isSickState);
    mem::safeRead(base + off::neg::bIsHeadFractured, e.isHeadFractured);
    mem::safeRead(base + off::neg::bIsBodyFractured, e.isBodyFractured);
    mem::safeRead(base + off::neg::bIsLegsFractured, e.isLegsFractured);
    return e;
}

MutationsSnapshot readMutations(uintptr_t base)
{
    MutationsSnapshot m;
    m.slot1 = readFNameFieldA(base + off::mut::MutationSlot1);
    m.slot2 = readFNameFieldA(base + off::mut::MutationSlot2);
    m.slot3 = readFNameFieldA(base + off::mut::MutationSlot3);
    m.slot4 = readFNameFieldA(base + off::mut::MutationSlot4);
    m.parentSlot1 = readFNameFieldA(base + off::mut::ParentMutationSlot1);
    m.parentSlot2 = readFNameFieldA(base + off::mut::ParentMutationSlot2);
    m.parentSlot3 = readFNameFieldA(base + off::mut::ParentMutationSlot3);
    m.parentSlot4 = readFNameFieldA(base + off::mut::ParentMutationSlot4);
    m.elderSlot1A = readFNameFieldA(base + off::mut::ElderMutationSlot1A);
    m.elderSlot2A = readFNameFieldA(base + off::mut::ElderMutationSlot2A);
    m.elderSlot3A = readFNameFieldA(base + off::mut::ElderMutationSlot3A);
    m.elderSlot4A = readFNameFieldA(base + off::mut::ElderMutationSlot4A);
    m.elderSlot1B = readFNameFieldA(base + off::mut::ElderMutationSlot1B);
    m.elderSlot2B = readFNameFieldA(base + off::mut::ElderMutationSlot2B);
    m.elderSlot3B = readFNameFieldA(base + off::mut::ElderMutationSlot3B);
    m.elderSlot4B = readFNameFieldA(base + off::mut::ElderMutationSlot4B);
    mem::safeRead(base + off::mut::PhotosyntheticTissueStatAdder, m.photosyntheticTissueStatAdder);
    mem::safeRead(base + off::mut::PhotosynthesisStatAdder, m.photosynthesisStatAdder);
    mem::safeRead(base + off::mut::NocturnalStatAdder, m.nocturnalStatAdder);
    mem::safeRead(base + off::mut::FeatherweightTimeReducer, m.featherweightTimeReducer);
    mem::safeRead(base + off::mut::HydrodynamicSwimSpeedAdder, m.hydrodynamicSwimSpeedAdder);
    mem::safeRead(base + off::mut::CanPitOrgan, m.canPitOrgan);
    mem::safeRead(base + off::mut::WaderMultiplier, m.waderMultiplier);
    mem::safeRead(base + off::mut::bCanDeciferHumanWriting, m.canDeciferHumanWriting);
    return m;
}

MutationRequirementsSnapshot readMutationRequirements(uintptr_t base)
{
    MutationRequirementsSnapshot r;
    mem::TArrayHeader hdr;
    if (mem::readTArrayHeader(base + off::mutreq::UnlockRequiredMutations, hdr, 64)) {
        r.unlockRequiredMutations.reserve((size_t)hdr.num);
        for (int32_t i = 0; i < hdr.num; ++i) {
            std::string name = readFNameFieldA(hdr.data + (uintptr_t)i * 8);
            if (!name.empty()) r.unlockRequiredMutations.push_back(name);
        }
    }
    mem::safeRead(base + off::mutreq::FractureMovementTime, r.fractureMovementTime);
    return r;
}

SkinEffectsSnapshot readSkinEffects(uintptr_t base)
{
    SkinEffectsSnapshot s;
    mem::safeRead(base + off::skinfx::WetAmount, s.wetAmount);
    mem::safeRead(base + off::skinfx::DuckweedAmount, s.duckweedAmount);
    mem::safeRead(base + off::skinfx::DryDuckweedAmount, s.dryDuckweedAmount);
    mem::safeRead(base + off::skinfx::MudAmount, s.mudAmount);
    mem::safeRead(base + off::skinfx::DryMudAmount, s.dryMudAmount);
    mem::safeRead(base + off::skinfx::BloodAmount, s.bloodAmount);
    mem::safeRead(base + off::skinfx::DryBloodAmount, s.dryBloodAmount);
    mem::safeRead(base + off::skinfx::DirtAmount, s.dirtAmount);
    mem::safeRead(base + off::skinfx::DustAmount, s.dustAmount);
    mem::safeRead(base + off::skinfx::VomitAmount, s.vomitAmount);
    return s;
}

EligiblePrimeSnapshot readEligiblePrime(uintptr_t base)
{
    // 11 sequential bools — field order
    // (see mod_dino_restore.h's own caveat on this).
    EligiblePrimeSnapshot p;
    bool vals[11] = {};
    for (int i = 0; i < 11; ++i) mem::safeRead(base + (uintptr_t)i, vals[i]);
    p.cond1 = vals[0];  p.cond2 = vals[1];  p.cond3 = vals[2];  p.cond4 = vals[3];
    p.cond5 = vals[4];  p.cond6 = vals[5];  p.cond7 = vals[6];  p.cond8 = vals[7];
    p.cond9 = vals[8];  p.cond10 = vals[9]; p.isEligiblePrime = vals[10];
    return p;
}

// ── Parse the full struct ───────────────────────────────────────────────────
DinoFullSnapshot ParseFullSnapshot(uintptr_t base, uintptr_t characterPtr)
{
    DinoFullSnapshot s;
    s.capturedAtMs = WallClockEpochMs();
    s.characterPtr = characterPtr;

    s.steamId = mem::readFStringA(base + off::SteamId);
    mem::safeRead(base + off::Key, s.key);
    mem::safeRead(base + off::ID, s.id);
    mem::safeRead(base + off::MateId, s.mateId);
    s.mateName  = mem::readFStringA(base + off::MateName);
    s.classPath = mem::readFStringA(base + off::Class);

    {
        mem::TArrayHeader hdr;
        if (mem::readTArrayHeader(base + off::Ancestors, hdr, 4096)) {
            s.ancestors.reserve((size_t)hdr.num);
            for (int32_t i = 0; i < hdr.num; ++i) {
                int32_t v = 0;
                if (mem::safeRead(hdr.data + (uintptr_t)i * 4, v)) s.ancestors.push_back(v);
            }
        }
    }

    s.customizer = readCustomizer(base + off::CustomizedData);

    mem::safeRead(base + off::Location + 0x00, s.locX);
    mem::safeRead(base + off::Location + 0x08, s.locY);
    mem::safeRead(base + off::Location + 0x10, s.locZ);
    mem::safeRead(base + off::Yaw, s.yaw);
    mem::safeRead(base + off::Growth, s.growth);
    mem::safeRead(base + off::Health, s.health);
    mem::safeRead(base + off::Stamina, s.stamina);
    mem::safeRead(base + off::Hunger, s.hunger);
    mem::safeRead(base + off::Thirst, s.thirst);
    mem::safeRead(base + off::Oxygen, s.oxygen);
    mem::safeRead(base + off::Blood, s.blood);
    mem::safeRead(base + off::LockedDamage, s.lockedDamage);
    mem::safeRead(base + off::MaxStamina, s.maxStamina);
    mem::safeRead(base + off::MaxHunger, s.maxHunger);
    mem::safeRead(base + off::MaxThirst, s.maxThirst);
    mem::safeRead(base + off::GroupId, s.groupId);
    mem::safeRead(base + off::MouthGore, s.mouthGore);

    {
        mem::TArrayHeader hdr;
        if (mem::readTArrayHeader(base + off::BleedingDamages, hdr, 256)) {
            s.bleedingDamages.reserve((size_t)hdr.num);
            for (int32_t i = 0; i < hdr.num; ++i) {
                float v = 0;
                if (mem::safeRead(hdr.data + (uintptr_t)i * 4, v)) s.bleedingDamages.push_back(v);
            }
        }
    }
    {
        mem::TArrayHeader hdr;
        if (mem::readTArrayHeader(base + off::BleedingTimers, hdr, 256)) {
            s.bleedingTimers.reserve((size_t)hdr.num);
            for (int32_t i = 0; i < hdr.num; ++i) {
                float v = 0;
                if (mem::safeRead(hdr.data + (uintptr_t)i * 4, v)) s.bleedingTimers.push_back(v);
            }
        }
    }

    mem::safeRead(base + off::VomitDuration, s.vomitDuration);
    s.nutrients = readNutrients(base + off::SavedNutrientsStruct);
    mem::safeRead(base + off::HeadFracturedHealth, s.headFracturedHealth);
    mem::safeRead(base + off::BodyFracturedHealth, s.bodyFracturedHealth);
    mem::safeRead(base + off::LegsFracturedHealth, s.legsFracturedHealth);
    mem::safeRead(base + off::DietMeter, s.dietMeter);
    mem::safeRead(base + off::Special1, s.special1);
    mem::safeRead(base + off::HallucinationMeter, s.hallucinationMeter);

    s.negativeEffects      = readNegativeEffects(base + off::NegativeEffects);
    s.mutations             = readMutations(base + off::Mutations);
    s.mutationRequirements  = readMutationRequirements(base + off::MutationRequirements);

    mem::safeRead(base + off::MutationProlificReproductionChild, s.mutationProlificReproductionChild);

    s.skinEffects = readSkinEffects(base + off::SavedSkinEffects);

    mem::safeRead(base + off::WetDirection, s.wetDirection);
    mem::safeRead(base + off::bIsSheltered, s.isSheltered);
    mem::safeRead(base + off::bCanUseSpawnCode, s.canUseSpawnCode);
    mem::safeRead(base + off::SpawnCodeTimesUsed, s.spawnCodeTimesUsed);
    mem::safeRead(base + off::ElderReplicationStacksAmount, s.elderReplicationStacksAmount);

    s.eligiblePrime = readEligiblePrime(base + off::EligiblePrimeData);

    {
        // FTIEgg: bExists(bool,0x00), Progress(float,0x04),
        // ProteinContent(float,0x08), LipidContent(float,0x0C),
        // CarbContent(float,0x10) — confirmed via Shared-Solution-main's
        // _simple_structs.hpp (see EggSnapshot's own comment). Same
        // TArray-read pattern as Ancestors/BleedingDamages/BleedingTimers
        // above. Only the first 4 elements are kept — see
        // DinoFullSnapshot::eggs's own comment.
        mem::TArrayHeader hdr;
        if (mem::readTArrayHeader(base + off::Eggs, hdr, 64)) {
            int32_t n = hdr.num < 4 ? hdr.num : 4;
            for (int32_t i = 0; i < n; ++i) {
                uintptr_t eggBase = hdr.data + (uintptr_t)i * off::egg::Stride;
                mem::safeRead(eggBase + off::egg::bExists, s.eggs[i].exists);
                mem::safeRead(eggBase + off::egg::Progress, s.eggs[i].progress);
                mem::safeRead(eggBase + off::egg::ProteinContent, s.eggs[i].protein);
                mem::safeRead(eggBase + off::egg::LipidContent, s.eggs[i].lipid);
                mem::safeRead(eggBase + off::egg::CarbContent, s.eggs[i].carb);
            }
        }
    }

    return s;
}

// ── JSON serialization ──────────────────────────────────────────────────────

std::string colorJson(const LinearColorSnap& c)
{
    std::ostringstream o;
    o << "{\"r\":" << c.r << ",\"g\":" << c.g << ",\"b\":" << c.b << ",\"a\":" << c.a << "}";
    return o.str();
}

std::string floatArrJson(const std::vector<float>& v)
{
    std::ostringstream o;
    o << "[";
    for (size_t i = 0; i < v.size(); ++i) { if (i) o << ","; o << v[i]; }
    o << "]";
    return o.str();
}

std::string intArrJson(const std::vector<int32_t>& v)
{
    std::ostringstream o;
    o << "[";
    for (size_t i = 0; i < v.size(); ++i) { if (i) o << ","; o << v[i]; }
    o << "]";
    return o.str();
}

std::string strArrJson(const std::vector<std::string>& v)
{
    std::ostringstream o;
    o << "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) o << ",";
        o << "\"" << json::JsonEscape(v[i]) << "\"";
    }
    o << "]";
    return o.str();
}

std::string SerializeToJson(const DinoFullSnapshot& s)
{
    std::ostringstream o;
    o << "{";
    o << "\"capturedAtMs\":" << s.capturedAtMs << ",";
    o << "\"captureReason\":\"" << json::JsonEscape(s.captureReason) << "\",";
    o << "\"steamId\":\"" << json::JsonEscape(s.steamId) << "\",";
    o << "\"characterPtr\":\"0x" << std::hex << s.characterPtr << std::dec << "\",";
    o << "\"key\":" << s.key << ",";
    o << "\"id\":" << s.id << ",";
    o << "\"mateId\":" << s.mateId << ",";
    o << "\"mateName\":\"" << json::JsonEscape(s.mateName) << "\",";
    o << "\"classPath\":\"" << json::JsonEscape(s.classPath) << "\",";
    o << "\"ancestors\":" << intArrJson(s.ancestors) << ",";

    o << "\"customizer\":{";
    o << "\"isFemale\":" << (s.customizer.isFemale ? "true" : "false") << ",";
    o << "\"skinVariation\":" << s.customizer.skinVariation << ",";
    o << "\"patternIndex\":" << s.customizer.patternIndex << ",";
    o << "\"themeIndex\":" << s.customizer.themeIndex << ",";
    o << "\"maleDisplayColor\":" << colorJson(s.customizer.maleDisplayColor) << ",";
    o << "\"markingsColor\":" << colorJson(s.customizer.markingsColor) << ",";
    o << "\"bodyColor\":" << colorJson(s.customizer.bodyColor) << ",";
    o << "\"flankColor\":" << colorJson(s.customizer.flankColor) << ",";
    o << "\"underbellyColor\":" << colorJson(s.customizer.underbellyColor) << ",";
    o << "\"teethColor\":" << colorJson(s.customizer.teethColor) << ",";
    o << "\"mouthColor\":" << colorJson(s.customizer.mouthColor) << ",";
    o << "\"clawsColor\":" << colorJson(s.customizer.clawsColor) << ",";
    o << "\"detail1Color\":" << colorJson(s.customizer.detail1Color) << ",";
    o << "\"eyesColor\":" << colorJson(s.customizer.eyesColor) << ",";
    o << "\"skinCode\":\"" << json::JsonEscape(s.customizer.skinCode) << "\"";
    o << "},";

    o << "\"location\":{\"x\":" << s.locX << ",\"y\":" << s.locY << ",\"z\":" << s.locZ << "},";
    o << "\"yaw\":" << s.yaw << ",";
    o << "\"growth\":" << s.growth << ",";
    o << "\"health\":" << s.health << ",";
    o << "\"stamina\":" << s.stamina << ",";
    o << "\"hunger\":" << s.hunger << ",";
    o << "\"thirst\":" << s.thirst << ",";
    o << "\"oxygen\":" << s.oxygen << ",";
    o << "\"blood\":" << s.blood << ",";
    o << "\"lockedDamage\":" << s.lockedDamage << ",";
    o << "\"maxStamina\":" << s.maxStamina << ",";
    o << "\"maxHunger\":" << s.maxHunger << ",";
    o << "\"maxThirst\":" << s.maxThirst << ",";
    o << "\"groupId\":" << s.groupId << ",";
    o << "\"mouthGore\":" << s.mouthGore << ",";
    o << "\"bleedingDamages\":" << floatArrJson(s.bleedingDamages) << ",";
    o << "\"bleedingTimers\":" << floatArrJson(s.bleedingTimers) << ",";
    o << "\"vomitDuration\":" << s.vomitDuration << ",";

    o << "\"nutrients\":{";
    o << "\"carbValue\":" << s.nutrients.carbValue << ",";
    o << "\"proteinValue\":" << s.nutrients.proteinValue << ",";
    o << "\"lipidValue\":" << s.nutrients.lipidValue << ",";
    o << "\"lastNutrientEaten\":" << (int)s.nutrients.lastNutrientEaten << ",";
    o << "\"malnutrition\":" << (s.nutrients.malnutrition ? "true" : "false") << ",";
    o << "\"bonesValue\":" << s.nutrients.bonesValue << ",";
    o << "\"cannibalValue\":" << s.nutrients.cannibalValue << ",";
    o << "\"magyValue\":" << s.nutrients.magyValue << ",";
    o << "\"rottenFleshValue\":" << s.nutrients.rottenFleshValue << ",";
    o << "\"mushroomsValue\":" << s.nutrients.mushroomsValue;
    o << "},";

    o << "\"headFracturedHealth\":" << s.headFracturedHealth << ",";
    o << "\"bodyFracturedHealth\":" << s.bodyFracturedHealth << ",";
    o << "\"legsFracturedHealth\":" << s.legsFracturedHealth << ",";
    o << "\"dietMeter\":" << s.dietMeter << ",";
    o << "\"special1\":" << s.special1 << ",";
    o << "\"hallucinationMeter\":" << s.hallucinationMeter << ",";

    o << "\"negativeEffects\":{";
    o << "\"slovenly\":" << (s.negativeEffects.slovenly ? "true" : "false") << ",";
    o << "\"fluidDeficient\":" << (s.negativeEffects.fluidDeficient ? "true" : "false") << ",";
    o << "\"hasCataracts\":" << (s.negativeEffects.hasCataracts ? "true" : "false") << ",";
    o << "\"glassBones\":" << (s.negativeEffects.glassBones ? "true" : "false") << ",";
    o << "\"isSickState\":" << (s.negativeEffects.isSickState ? "true" : "false") << ",";
    o << "\"isHeadFractured\":" << (s.negativeEffects.isHeadFractured ? "true" : "false") << ",";
    o << "\"isBodyFractured\":" << (s.negativeEffects.isBodyFractured ? "true" : "false") << ",";
    o << "\"isLegsFractured\":" << (s.negativeEffects.isLegsFractured ? "true" : "false");
    o << "},";

    const auto& m = s.mutations;
    o << "\"mutations\":{";
    o << "\"slot1\":\"" << json::JsonEscape(m.slot1) << "\",";
    o << "\"slot2\":\"" << json::JsonEscape(m.slot2) << "\",";
    o << "\"slot3\":\"" << json::JsonEscape(m.slot3) << "\",";
    o << "\"slot4\":\"" << json::JsonEscape(m.slot4) << "\",";
    o << "\"parentSlot1\":\"" << json::JsonEscape(m.parentSlot1) << "\",";
    o << "\"parentSlot2\":\"" << json::JsonEscape(m.parentSlot2) << "\",";
    o << "\"parentSlot3\":\"" << json::JsonEscape(m.parentSlot3) << "\",";
    o << "\"parentSlot4\":\"" << json::JsonEscape(m.parentSlot4) << "\",";
    o << "\"elderSlot1A\":\"" << json::JsonEscape(m.elderSlot1A) << "\",";
    o << "\"elderSlot2A\":\"" << json::JsonEscape(m.elderSlot2A) << "\",";
    o << "\"elderSlot3A\":\"" << json::JsonEscape(m.elderSlot3A) << "\",";
    o << "\"elderSlot4A\":\"" << json::JsonEscape(m.elderSlot4A) << "\",";
    o << "\"elderSlot1B\":\"" << json::JsonEscape(m.elderSlot1B) << "\",";
    o << "\"elderSlot2B\":\"" << json::JsonEscape(m.elderSlot2B) << "\",";
    o << "\"elderSlot3B\":\"" << json::JsonEscape(m.elderSlot3B) << "\",";
    o << "\"elderSlot4B\":\"" << json::JsonEscape(m.elderSlot4B) << "\",";
    o << "\"photosyntheticTissueStatAdder\":" << m.photosyntheticTissueStatAdder << ",";
    o << "\"photosynthesisStatAdder\":" << m.photosynthesisStatAdder << ",";
    o << "\"nocturnalStatAdder\":" << m.nocturnalStatAdder << ",";
    o << "\"featherweightTimeReducer\":" << m.featherweightTimeReducer << ",";
    o << "\"hydrodynamicSwimSpeedAdder\":" << m.hydrodynamicSwimSpeedAdder << ",";
    o << "\"canPitOrgan\":" << m.canPitOrgan << ",";
    o << "\"waderMultiplier\":" << m.waderMultiplier << ",";
    o << "\"canDeciferHumanWriting\":" << (m.canDeciferHumanWriting ? "true" : "false");
    o << "},";

    o << "\"mutationRequirements\":{";
    o << "\"unlockRequiredMutations\":" << strArrJson(s.mutationRequirements.unlockRequiredMutations) << ",";
    o << "\"fractureMovementTime\":" << s.mutationRequirements.fractureMovementTime;
    o << "},";

    o << "\"mutationProlificReproductionChild\":" << s.mutationProlificReproductionChild << ",";

    const auto& se = s.skinEffects;
    o << "\"skinEffects\":{";
    o << "\"wetAmount\":" << se.wetAmount << ",";
    o << "\"duckweedAmount\":" << se.duckweedAmount << ",";
    o << "\"dryDuckweedAmount\":" << se.dryDuckweedAmount << ",";
    o << "\"mudAmount\":" << se.mudAmount << ",";
    o << "\"dryMudAmount\":" << se.dryMudAmount << ",";
    o << "\"bloodAmount\":" << se.bloodAmount << ",";
    o << "\"dryBloodAmount\":" << se.dryBloodAmount << ",";
    o << "\"dirtAmount\":" << se.dirtAmount << ",";
    o << "\"dustAmount\":" << se.dustAmount << ",";
    o << "\"vomitAmount\":" << se.vomitAmount;
    o << "},";

    o << "\"wetDirection\":" << s.wetDirection << ",";
    o << "\"isSheltered\":" << (s.isSheltered ? "true" : "false") << ",";
    o << "\"canUseSpawnCode\":" << (s.canUseSpawnCode ? "true" : "false") << ",";
    o << "\"spawnCodeTimesUsed\":" << s.spawnCodeTimesUsed << ",";
    o << "\"elderReplicationStacksAmount\":" << s.elderReplicationStacksAmount << ",";

    const auto& p = s.eligiblePrime;
    o << "\"eligiblePrime\":{";
    o << "\"cond1\":" << (p.cond1?"true":"false") << ",\"cond2\":" << (p.cond2?"true":"false") << ",";
    o << "\"cond3\":" << (p.cond3?"true":"false") << ",\"cond4\":" << (p.cond4?"true":"false") << ",";
    o << "\"cond5\":" << (p.cond5?"true":"false") << ",\"cond6\":" << (p.cond6?"true":"false") << ",";
    o << "\"cond7\":" << (p.cond7?"true":"false") << ",\"cond8\":" << (p.cond8?"true":"false") << ",";
    o << "\"cond9\":" << (p.cond9?"true":"false") << ",\"cond10\":" << (p.cond10?"true":"false") << ",";
    o << "\"isEligiblePrime\":" << (p.isEligiblePrime?"true":"false");
    o << "},";

    // Eggs[0..3] — see DinoFullSnapshot's EggSnapshot comment (not
    // populated by capture yet; round-tripped so admin edits still work).
    // Keyed sub-objects ("egg0".."egg3"), NOT a JSON array — matches this
    // project's own established convention for small fixed-size groups
    // (see "mutations".slot1..slot4 above) specifically so
    // EditableSnapshotField's Path-based JsonObject walking (C# side,
    // object-only, no array-index support) can reach these without any
    // changes to that shared machinery.
    o << "\"eggs\":{";
    for (int i = 0; i < 4; ++i) {
        if (i) o << ",";
        const auto& eg = s.eggs[i];
        o << "\"egg" << i << "\":{\"exists\":" << (eg.exists?"true":"false")
          << ",\"progress\":" << eg.progress << ",\"carb\":" << eg.carb
          << ",\"lipid\":" << eg.lipid << ",\"protein\":" << eg.protein << "}";
    }
    o << "}";

    // [Dead Dinos detail view] Internal-format-only field — see
    // DinoFullSnapshot::howDied's own comment (mod_dino_restore.h) for why
    // this is deliberately NOT added to SerializeSnapshotToSaveString below
    // (the engine's save-string schema has no matching key, same
    // conservative posture as eggs.exists).
    o << ",\"howDied\":\"" << json::JsonEscape(s.howDied) << "\"";

    o << "}";
    return o.str();
}

} // namespace — closes the anonymous namespace opened above (line 53);
  // everything from here down needs EXTERNAL linkage (declared in
  // mod_dino_restore.h), starting with SerializeSnapshotToSaveString.
  // Reopened right after it, below, so WriteSnapshotFile and the rest of
  // this file's internal-only helpers stay correctly anonymous — see this
  // exact bug in the "Key learnings" section of the handoff doc (a version
  // of this mistake caused an LNK2001 before; it happened again here when
  // SerializeSnapshotToSaveString was first added, since it landed inside
  // this namespace instead of after it).


// ── Save-string JSON serialization (StringToPlayerData/PlayerDataToString
//    format) ───────────────────────────────────────────────────────────────
// Distinct from SerializeToJson above: this matches the ENGINE's own
// save-string schema exactly (see mod_dino_restore.h's declaration comment
// and the handoff doc's "Confirmed save-string JSON schema" section for the
// full sample this was transcribed from), not this project's own internal
// snapshot-file format. Every naming/nesting divergence from SerializeToJson
// is deliberate — see the per-field comments below and the header's own
// comment for the summary list. Never written to disk directly; consumed by
// StringToPlayerData via ProcessEvent (mod_dino_apply.cpp).
std::string SerializeSnapshotToSaveString(const DinoFullSnapshot& s)
{
    std::ostringstream o;
    o << "{";
    o << "\"Key\":" << s.key << ",";
    o << "\"SteamId\":\"" << json::JsonEscape(s.steamId) << "\",";
    o << "\"Id\":" << s.id << ",";
    o << "\"MateId\":" << s.mateId << ",";
    // "ERROR" no-mate sentinel is the engine's own literal (not something
    // we synthesize) — mateName is captured as-is from the live struct, so
    // it already carries "ERROR" when unset. Pass through unchanged.
    o << "\"MateName\":\"" << json::JsonEscape(s.mateName) << "\",";
    o << "\"Class\":\"" << json::JsonEscape(s.classPath) << "\",";
    o << "\"Ancestors\":" << intArrJson(s.ancestors) << ",";

    const auto& c = s.customizer;
    o << "\"CustomizedData\":{";
    o << "\"bIsFemale\":" << (c.isFemale ? "true" : "false") << ",";
    o << "\"skinVariation\":" << c.skinVariation << ",";
    o << "\"patternIndex\":" << c.patternIndex << ",";
    o << "\"themeIndex\":" << c.themeIndex << ",";
    o << "\"maleDisplayColor\":" << colorJson(c.maleDisplayColor) << ",";
    o << "\"markingsColor\":" << colorJson(c.markingsColor) << ",";
    o << "\"bodyColor\":" << colorJson(c.bodyColor) << ",";
    o << "\"flankColor\":" << colorJson(c.flankColor) << ",";
    o << "\"underbellyColor\":" << colorJson(c.underbellyColor) << ",";
    o << "\"teethColor\":" << colorJson(c.teethColor) << ",";
    o << "\"mouthColor\":" << colorJson(c.mouthColor) << ",";
    o << "\"clawsColor\":" << colorJson(c.clawsColor) << ",";
    o << "\"detail1Color\":" << colorJson(c.detail1Color) << ",";
    o << "\"eyesColor\":" << colorJson(c.eyesColor) << ",";
    o << "\"skinCode\":\"" << json::JsonEscape(c.skinCode) << "\"";
    o << "},";

    // Flat X/Y/Z at the top level — NOT nested like SerializeToJson's own
    // "location":{"x":..,"y":..,"z":..}. Do not merge these two shapes.
    o << "\"X\":" << s.locX << ",\"Y\":" << s.locY << ",\"Z\":" << s.locZ << ",";
    o << "\"Yaw\":" << s.yaw << ",";
    o << "\"Growth\":" << s.growth << ",";

    const auto& n = s.nutrients;
    o << "\"SavedNutrientsStruct\":{";
    o << "\"carbValue\":" << n.carbValue << ",";
    o << "\"proteinValue\":" << n.proteinValue << ",";
    o << "\"lipidValue\":" << n.lipidValue << ",";
    // Only raw value 0 -> "EN_None" is actually confirmed (see handoff
    // doc's schema notes); the other 7 enum names are unverified guesses.
    // Conservatively emit "EN_None" regardless of the captured raw value
    // rather than risk a wrong name breaking StringToPlayerData's parse —
    // known, accepted minor fidelity gap (last-eaten nutrient type only).
    o << "\"lastNutrientEaten\":\"EN_None\",";
    o << "\"bMalnutrition\":" << (n.malnutrition ? "true" : "false") << ",";
    o << "\"bonesValue\":" << n.bonesValue << ",";
    o << "\"cannibalValue\":" << n.cannibalValue << ",";
    o << "\"magyValue\":" << n.magyValue << ",";
    o << "\"rottenFleshValue\":" << n.rottenFleshValue << ",";
    o << "\"mushroomsValue\":" << n.mushroomsValue;
    o << "},";

    o << "\"Health\":" << s.health << ",";
    o << "\"Stamina\":" << s.stamina << ",";
    o << "\"Hunger\":" << s.hunger << ",";
    o << "\"Thirst\":" << s.thirst << ",";
    o << "\"Oxygen\":" << s.oxygen << ",";
    o << "\"Blood\":" << s.blood << ",";
    o << "\"LockedDamage\":" << s.lockedDamage << ",";
    o << "\"MaxStamina\":" << s.maxStamina << ",";
    o << "\"MaxHunger\":" << s.maxHunger << ",";
    o << "\"MaxThirst\":" << s.maxThirst << ",";
    o << "\"MouthGore\":" << s.mouthGore << ",";
    o << "\"HeadFracturedHealth\":" << s.headFracturedHealth << ",";
    o << "\"BodyFracturedHealth\":" << s.bodyFracturedHealth << ",";
    o << "\"LegsFracturedHealth\":" << s.legsFracturedHealth << ",";
    o << "\"DietMeter\":" << s.dietMeter << ",";
    o << "\"Special1\":" << s.special1 << ",";
    // "HallucinationStatus" — NOT hallucinationMeter/HallucinationMeter
    // like this project's own internal field/offset names. Same value.
    o << "\"HallucinationStatus\":" << s.hallucinationMeter << ",";

    const auto& ne = s.negativeEffects;
    o << "\"NegativeEffects\":{";
    o << "\"bSlovenly\":" << (ne.slovenly ? "true" : "false") << ",";
    o << "\"bFluidDeficient\":" << (ne.fluidDeficient ? "true" : "false") << ",";
    o << "\"bHasCataracts\":" << (ne.hasCataracts ? "true" : "false") << ",";
    o << "\"bGlassBones\":" << (ne.glassBones ? "true" : "false") << ",";
    o << "\"bIsSickState\":" << (ne.isSickState ? "true" : "false") << ",";
    o << "\"bIsHeadFractured\":" << (ne.isHeadFractured ? "true" : "false") << ",";
    o << "\"bIsBodyFractured\":" << (ne.isBodyFractured ? "true" : "false") << ",";
    o << "\"bIsLegsFractured\":" << (ne.isLegsFractured ? "true" : "false");
    o << "},";

    const auto& m = s.mutations;
    o << "\"Mutations\":{";
    // Actual readable mutation NAME strings here (e.g. "Traumatic
    // Thrombosis"), not s_fnameCache indices — the engine's own
    // StringToPlayerData presumably does its own FName interning for
    // these (see handoff doc's schema notes; worth confirming once this
    // is actually tested end-to-end).
    o << "\"mutationSlot1\":\"" << json::JsonEscape(m.slot1) << "\",";
    o << "\"mutationSlot2\":\"" << json::JsonEscape(m.slot2) << "\",";
    o << "\"mutationSlot3\":\"" << json::JsonEscape(m.slot3) << "\",";
    o << "\"mutationSlot4\":\"" << json::JsonEscape(m.slot4) << "\",";
    o << "\"parentMutationSlot1\":\"" << json::JsonEscape(m.parentSlot1) << "\",";
    o << "\"parentMutationSlot2\":\"" << json::JsonEscape(m.parentSlot2) << "\",";
    o << "\"parentMutationSlot3\":\"" << json::JsonEscape(m.parentSlot3) << "\",";
    o << "\"parentMutationSlot4\":\"" << json::JsonEscape(m.parentSlot4) << "\",";
    o << "\"elderMutationSlot1A\":\"" << json::JsonEscape(m.elderSlot1A) << "\",";
    o << "\"elderMutationSlot2A\":\"" << json::JsonEscape(m.elderSlot2A) << "\",";
    o << "\"elderMutationSlot3A\":\"" << json::JsonEscape(m.elderSlot3A) << "\",";
    o << "\"elderMutationSlot4A\":\"" << json::JsonEscape(m.elderSlot4A) << "\",";
    o << "\"elderMutationSlot1B\":\"" << json::JsonEscape(m.elderSlot1B) << "\",";
    o << "\"elderMutationSlot2B\":\"" << json::JsonEscape(m.elderSlot2B) << "\",";
    o << "\"elderMutationSlot3B\":\"" << json::JsonEscape(m.elderSlot3B) << "\",";
    o << "\"elderMutationSlot4B\":\"" << json::JsonEscape(m.elderSlot4B) << "\",";
    o << "\"photosyntheticTissueStatAdder\":" << m.photosyntheticTissueStatAdder << ",";
    o << "\"photosynthesisStatAdder\":" << m.photosynthesisStatAdder << ",";
    o << "\"nocturnalStatAdder\":" << m.nocturnalStatAdder << ",";
    o << "\"featherweightTimeReducer\":" << m.featherweightTimeReducer << ",";
    o << "\"hydrodynamicSwimSpeedAdder\":" << m.hydrodynamicSwimSpeedAdder << ",";
    o << "\"canPitOrgan\":" << m.canPitOrgan << ",";
    o << "\"waderMultiplier\":" << m.waderMultiplier << ",";
    o << "\"bCanDeciferHumanWriting\":" << (m.canDeciferHumanWriting ? "true" : "false");
    o << "},";

    o << "\"MutationRequirements\":{";
    o << "\"unlockRequiredMutations\":" << strArrJson(s.mutationRequirements.unlockRequiredMutations) << ",";
    o << "\"fractureMovementTime\":" << s.mutationRequirements.fractureMovementTime;
    o << "},";

    o << "\"MutationProlificReproductionChild\":" << s.mutationProlificReproductionChild << ",";

    const auto& se = s.skinEffects;
    o << "\"SavedSkinEffects\":{";
    o << "\"wetAmount\":" << se.wetAmount << ",";
    o << "\"duckweedAmount\":" << se.duckweedAmount << ",";
    o << "\"dryDuckweedAmount\":" << se.dryDuckweedAmount << ",";
    o << "\"mudAmount\":" << se.mudAmount << ",";
    o << "\"dryMudAmount\":" << se.dryMudAmount << ",";
    o << "\"bloodAmount\":" << se.bloodAmount << ",";
    o << "\"dryBloodAmount\":" << se.dryBloodAmount << ",";
    o << "\"dirtAmount\":" << se.dirtAmount << ",";
    o << "\"dustAmount\":" << se.dustAmount << ",";
    o << "\"vomitAmount\":" << se.vomitAmount;
    o << "},";

    o << "\"WetDirection\":" << s.wetDirection << ",";
    o << "\"bIsSheltered\":" << (s.isSheltered ? "true" : "false") << ",";
    o << "\"bCanUseSpawnCode\":" << (s.canUseSpawnCode ? "true" : "false") << ",";
    o << "\"SpawnCodeTimesUsed\":" << s.spawnCodeTimesUsed << ",";
    o << "\"ElderReplicationStacksAmount\":" << s.elderReplicationStacksAmount << ",";

    const auto& p = s.eligiblePrime;
    // bPrimeCondition1..10 / bIsEligiblePrime — different key names than
    // this project's internal cond1..cond10/isEligiblePrime fields. Map
    // here rather than renaming ours (see handoff doc's schema notes:
    // that would touch a lot of already-working code for no benefit).
    o << "\"EligiblePrimeData\":{";
    o << "\"bPrimeCondition1\":" << (p.cond1?"true":"false") << ",\"bPrimeCondition2\":" << (p.cond2?"true":"false") << ",";
    o << "\"bPrimeCondition3\":" << (p.cond3?"true":"false") << ",\"bPrimeCondition4\":" << (p.cond4?"true":"false") << ",";
    o << "\"bPrimeCondition5\":" << (p.cond5?"true":"false") << ",\"bPrimeCondition6\":" << (p.cond6?"true":"false") << ",";
    o << "\"bPrimeCondition7\":" << (p.cond7?"true":"false") << ",\"bPrimeCondition8\":" << (p.cond8?"true":"false") << ",";
    o << "\"bPrimeCondition9\":" << (p.cond9?"true":"false") << ",\"bPrimeCondition10\":" << (p.cond10?"true":"false") << ",";
    o << "\"bIsEligiblePrime\":" << (p.isEligiblePrime?"true":"false");
    o << "},";

    o << "\"BleedingDamages\":" << floatArrJson(s.bleedingDamages) << ",";
    o << "\"BleedingTimers\":" << floatArrJson(s.bleedingTimers) << ",";
    o << "\"VomitDuration\":" << s.vomitDuration << ",";

    // Egg0..Egg3 Progress/Carb/Lipid/Protein — flattened per the confirmed
    // schema (the live struct's own Eggs field is a TArray<FTIEgg>, per
    // Shared-Solution-main's _simple_structs.hpp — not 4 flat scalar sets;
    // that's a save-string-only flattening done by the engine). Real
    // captured/edited values now (s.eggs, including live capture — see
    // ParseFullSnapshot). NOTE: FTIEgg's own bExists field is deliberately
    // NOT emitted here — no "ExistsN"/"bExistsN" key appears anywhere in
    // the confirmed save-string schema sample, so it's unclear how (or
    // whether) StringToPlayerData infers an egg slot's existence from
    // Progress/Carb/Lipid/Protein alone; fabricating a key not in the real
    // sample risks a rejected/mis-parsed string. See EggSnapshot's own
    // comment (mod_dino_restore.h) for the same point in more detail. This
    // means an egg with bExists=false but nonzero leftover Progress/etc.
    // could round-trip as if it existed — a known, unconfirmed edge case,
    // not something to silently "fix" by guessing at a filter here.
    for (int i = 0; i < 4; ++i) {
        const auto& eg = s.eggs[i];
        o << "\"Egg" << i << "Progress\":" << eg.progress << ",";
        o << "\"Egg" << i << "Carb\":" << eg.carb << ",";
        o << "\"Egg" << i << "Lipid\":" << eg.lipid << ",";
        o << "\"Egg" << i << "Protein\":" << eg.protein << ",";
    }

    // Inventory intentionally left empty on write — PersistentInventoryData/
    // Inventory is out of scope for this feature (see handoff doc's egg-
    // scope note); emitted only because the confirmed schema always
    // includes the key.
    o << "\"Inventory\":[]";

    o << "}";
    return o.str();
}

namespace { // reopened — everything below back to internal-only helpers
            // (WriteSnapshotFile, ParseFullSnapshot's own call site,
            // CallAndCaptureNow, etc.) until this file's second
            // deliberately-separate anonymous namespace further down (the
            // ReadIntArr/ReadFloatArr/etc. helpers for ParseJsonToSnapshot).
            // See the matching close-and-reopen comment above
            // SerializeSnapshotToSaveString for why this split exists.


// ── File persistence ────────────────────────────────────────────────────────
// players\<steamId>\dino_snapshots\<epochMs>.json — one file per snapshot,
// confirmed layout.
// Writes into the player's
// current active-dino folder via mod_dino_folders.h — see that file for
// the full per-dino-life folder scheme, caps, and death/store/load
// transitions. jsonText is passed in rather than re-serialized here so
// CallAndCaptureNow can reuse the same string for both this write and a
// death-transition's dead_dinos\ lookup file without serializing twice.
bool WriteSnapshotFile(const DinoFullSnapshot& s, const std::string& jsonText)
{
    if (s.steamId.empty()) return false;

    std::wstring steamIdW(s.steamId.begin(), s.steamId.end());
    // Growth goes in so the folder layer can tell a reused pawn pointer
    // apart from the same dino — see GetOrCreateActiveDinoFolder. The
    // snapshot already carries it, so this costs nothing to supply.
    std::wstring activeFolderName = ETUM::dino_folders::GetOrCreateActiveDinoFolder(
        steamIdW, s.characterPtr, s.classPath, s.capturedAtMs, s.growth);

    // Routed through dino_folders now
    // instead of building the path and writing it directly here — that's
    // what lets this write land in MySQL when it's the active store.
    // WriteActiveSnapshot strips the "_active" suffix and does the actual
    // file/DB write internally; the two-call contract with EnforceActiveCap
    // right after is unchanged.
    bool ok = ETUM::dino_folders::WriteActiveSnapshot(steamIdW, activeFolderName, s.capturedAtMs, jsonText);

    ETUM::dino_folders::EnforceActiveCap(steamIdW, activeFolderName);
    return ok;
}

// ── Per-player trigger tracking ─────────────────────────────────────────────
struct CaptureTrackState {
    uint64_t lastLiveUpdateMs   = 0;  // gates MaybeCaptureFromHeartbeat's call frequency
    uint64_t lastSnapshotMs     = 0;  // gates the periodic timestamped-snapshot cadence
    bool     hasCapturedLogin   = false;
    bool     wasDeadLastCapture = false; // edge-trigger for the death transition
    // Blood is a SECOND HEALTH BAR, not a
    // modifier on the first: when it reaches zero the dino dies outright,
    // and health is NOT driven to zero on the way. So a health<=0 test
    // alone silently misses every bleed-out death — no death edge, no
    // MarkCurrentDinoDead, no death snapshot. This flag makes the blood
    // half of that test safe to add.
    //
    // Why the flag is needed at all: a blood reading of zero is only
    // meaningful once a NON-zero one has been seen for this dino. Without
    // that, a species whose blood offset reads wrong, or a pawn read
    // during the window before its stats are initialised, would present as
    // a corpse on its very first capture — and filing a live dino as dead
    // is a far worse failure than missing a death. Requiring "was
    // positive, now zero" makes it a genuine transition rather than a
    // reading taken on faith.
    bool     hasSeenPositiveBlood = false;
    // Last pawn address MaybeCaptureFromHeartbeat
    // saw for this player. A change here (including 0 -> non-zero on
    // first pawn, or non-zero -> a DIFFERENT non-zero on respawn/entomb)
    // means this is a different dino life than whatever the cannibal-
    // mutation/species caches currently hold — see MaybeCaptureFromHeartbeat's
    // own comment on why that matters enough to force an immediate
    // out-of-band capture rather than waiting for the normal throttle.
    uintptr_t lastPawnPtr       = 0;
};
// Externalized to companion.ini [dino_restore]
// snapshot_interval_ms — disk usage scales directly with it.

std::mutex                                          s_captureTrackMtx;
std::unordered_map<std::wstring, CaptureTrackState> s_captureTrack;

// See HasCannibalMutationCached's own
// comment (mod_dino_restore.h) for why this is populated here rather than
// on its own call cadence. Separate mutex from s_captureTrackMtx purely
// so a map-poll-triggered read of this never contends with the
// (comparatively slow) engine call + disk I/O s_captureTrackMtx's own
// critical sections sit around — this map's own critical sections are
// just a hash lookup/insert.
std::mutex                             s_cannibalMutationMtx;
std::unordered_map<std::wstring, bool> s_cannibalMutationCache;

// Same piggyback pattern as s_cannibalMutationCache
// just above: populated at the death-edge computation below, on this
// file's own capture cadence, not a new call of its own. Separate mutex
// for the same contention reason as s_cannibalMutationMtx.
std::mutex                             s_aliveMtx;
std::unordered_map<std::wstring, bool> s_aliveCache;

// Same reasoning/cadence as
// s_cannibalMutationCache just above — species is likewise a
// permanent-for-this-dino's-life fact, so piggybacking on the existing
// periodic full capture (rather than a new live-pawn class→species
// resolution mechanism, which doesn't exist anywhere in this codebase
// yet) is the cheap, consistent choice. Reuses ExtractSpeciesName
// (mod_dino_folders.h), the same classPath→species-name logic the
// dead-dino roster already relies on as its own source of truth.
std::mutex                                 s_speciesMtx;
std::unordered_map<std::wstring, std::wstring> s_speciesCache;

// Last captured world position per player, straight from
// GetCharacterData's own TIPlayerData.Location.
//
// Why this exists rather than the map simply using the heartbeat's
// ETUMPlayerState::worldPosX/Y: those two paths read the position from
// completely different places, and only ONE of them has ever been checked
// against the game's own display. The heartbeat reads
// USceneComponent::RelativeLocation off the pawn's RootComponent — never
// validated against ground truth, and the only other consumer of it
// (Mumble positional audio) has not been tested either, so "it works for
// Mumble" was never evidence. GetCharacterData's Location has been
// verified directly: a live_dino.json capture read
// x=-40671.4 y=114039 z=72288.5 while the in-game Asset Location box
// showed Long -40,836.254 / Lat 114,065.843 / Alt 72,237.051 — the same
// point, moments apart, confirming both the values AND the axis mapping
// (Long = UE X, Lat = UE Y, Alt = UE Z).
//
// Freshness is a non-issue here: this refreshes every
// dinoLiveUpdateIntervalMs (5s by default) and the map panel polls every
// 4s, so the dot is never meaningfully staler than the request that draws
// it. Lower live_update_interval_ms in companion.ini if a tighter map
// refresh is ever wanted.
struct CachedWorldPos { double x = 0, y = 0, z = 0; long long capturedAtMs = 0; bool valid = false; };
std::mutex                                       s_positionMtx;
std::unordered_map<std::wstring, CachedWorldPos> s_positionCache;

// ── CallAndCaptureNow ────────────────────────────────────────────────────────
// Calls TISaveManager:GetCharacterData
// via ProcessEvent (see mod_dino_restore.h for why hooking
// doesn't work here and why the CDO is the right/only call target), parses
// the result with the same offset table as before, and persists it.
//
// Params buffer layout matches the dump exactly: Character ptr @0x00 (8),
// bForceSafe @0x08 (1, padded), ReturnValue (FTIPlayerData) @0x10. The
// buffer is zero-initialized — UE's FString/TArray are safely
// zero-representable as "empty" (just a null Data pointer + zero Num/Max),
// which is what lets the engine populate them in place via normal
// assignment/Append calls without us needing to run their real
// constructors first. This is the same "manually invoke a struct-returning
// UFunction" technique used by external UE modding tooling generally, not
// something specific to this project.
//
// kReturnStructSize is deliberately larger (0x310) than the last known
// field's end (PersistentInventoryData at 0x2F0 + 16 bytes = 0x300) — a
// small safety margin against any trailing padding/alignment this
// project's offset dump didn't need to capture (nothing reads past 0x300,
// so extra zeroed slack is harmless either way).
// The buffer is 0x10 bytes of parameters plus off::ReturnBufferSize (offsets.ini).

typedef void(__fastcall* ProcessEventFn)(void*, void*, void*);

// ── CallAndCaptureNow_SEH (helper) ─────────────────────────────────────────────
// Separated to avoid C2712: __try cannot be used in functions with C++ objects.
// Returns true if successful, false on exception.
__declspec(noinline) static bool CallAndCaptureNow_SEH(ProcessEventFn pe, void* saveManagerCDO, void* getCharacterDataFuncObj, uint8_t* buf)
{
    __try {
        pe(saveManagerCDO, getCharacterDataFuncObj, buf);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallAndCaptureNow(const std::wstring& steamIdHint, uintptr_t characterPtr)
{
    if (!characterPtr) return false;
    if (!g_scanResults.saveManagerCDO || !g_scanResults.getCharacterDataFuncObj) {
        LOG_DIAG("[DinoRestore] Skipping capture for %ls — SaveManager CDO "
            "and/or GetCharacterData UFunction not resolved this session.",
            steamIdHint.c_str());
        return false;
    }
    if (!ETUM::g_cfg.offsets.rva_ProcessEvent) return false;
    // Must look like a live UObject — same defensive check
    // mod_camerapositionmath.cpp's CallGetFloatValue already uses.
    if (!mem::safeReadBytes(characterPtr, 0x10)) return false;

    // [Admin free-cam crash] The single choke point for "is this pointer
    // actually a dinosaur". Deliberately here rather than only at the
    // heartbeat call site: this function has three independent callers
    // (MaybeCaptureFromHeartbeat, ForceCaptureNow's admin-restore path, and
    // the customizer-vtable warming loop in mod_companion_server.cpp that
    // walks OTHER online players' pawns), and only the first ever had a
    // pawn-type check at all. Guarding the callers one at a time is how
    // this stayed broken — the next caller added would have inherited the
    // same hole.
    //
    // Everything below reads TICharacterBase/TIDinosaurBase offsets off
    // this pointer and hands it to GetCharacterData as an ATICharacter.
    // An admin free-cam pawn is neither: BP_AdminPawn_C -> TIAdminPawn ->
    // SpectatorPawn shares no ancestor with TIDinosaurBase below Pawn, and
    // the object is ~4KB shorter than the offsets used here, so every one
    // of those reads lands in unrelated heap.
    {
        const auto kind = OffsetScanner::ClassifyPawn(characterPtr);
        if (kind == OffsetScanner::PawnKind::NotDinosaur) {
            LOG_EXCESSIVE("[DinoRestore] Skipping capture for %ls — pawn 0x%llX is not a "
                "TIDinosaurBase (admin free-cam or other non-dinosaur pawn).",
                steamIdHint.c_str(), (unsigned long long)characterPtr);
            return false;
        }
        if (kind == OffsetScanner::PawnKind::Unknown) {
            // [Admin free-cam crash — fallback direction corrected]
            //
            // This previously fell back to the BP_AdminPawn_C deny-list and,
            // if that didn't match, PROCEEDED. That is the unsafe direction,
            // and it is precisely the arrangement that crashed the server:
            // the deny-list misses whenever that blueprint wasn't loaded at
            // scan time, so "no match" does not mean "this is a dinosaur."
            //
            // The costs are wildly asymmetric. Refusing to capture a real
            // dinosaur loses one snapshot interval, self-corrects, and is
            // invisible to players. Capturing a non-dinosaur calls
            // GetCharacterData via ProcessEvent on an object that is ~4KB
            // smaller than the offsets involved, and takes the server down
            // with it. So Unknown now REFUSES.
            //
            // The deny-list is still consulted, but only to make the log
            // line more specific — never to grant permission.
            uintptr_t pawnClass = 0;
            bool matchedAdminPawn =
                g_scanResults.adminPawnClassObj &&
                mem::safeRead(characterPtr + ETUM::g_cfg.offsets.obj_ClassPrivate, pawnClass) &&
                pawnClass == g_scanResults.adminPawnClassObj;

            LOG_DIAG("[DinoRestore] Skipping capture for %ls — pawn 0x%llX could not be "
                "classified (%s). Captures are disabled for unclassifiable pawns; see the "
                "CalibrateSuperStructOffset warning at startup for why classification is "
                "unavailable this session.",
                steamIdHint.c_str(), (unsigned long long)characterPtr,
                matchedAdminPawn ? "matches BP_AdminPawn_C" : "class chain unreadable");
            return false;
        }
    }

    // See CaptureCustomizerVtableFromLiveCharacter's own
    // comment — reads directly off this live object, not the marshaled
    // GetCharacterData return value below (which can never carry a real
    // vtable pointer). Cheap no-op once cached.
    CaptureCustomizerVtableFromLiveCharacter(characterPtr);

    uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto pe = reinterpret_cast<ProcessEventFn>(imageBase + ETUM::g_cfg.offsets.rva_ProcessEvent);

    std::vector<uint8_t> buf((size_t)(fn::GetCharacterData_ReturnValue + off::ReturnBufferSize), 0);
    *reinterpret_cast<uintptr_t*>(buf.data() + fn::GetCharacterData_Character) = characterPtr;
    // bForceSafe = true: err toward whatever "safe" path the engine has
    // for a pawn in an edge state, since we're calling this on-demand
    // (including right as/after a dino dies) rather than on the engine's
    // own natural, presumably-always-safe-to-call cycle.
    *reinterpret_cast<bool*>(buf.data() + fn::GetCharacterData_bForceSafe) = true;

    if (!CallAndCaptureNow_SEH(pe, reinterpret_cast<void*>(g_scanResults.saveManagerCDO),
                               reinterpret_cast<void*>(g_scanResults.getCharacterDataFuncObj),
                               buf.data())) {
        LOG_WARN("[DinoRestore] SEH fault calling GetCharacterData for character 0x%llX",
            (unsigned long long)characterPtr);
        return false;
    }

    uintptr_t resultBase = reinterpret_cast<uintptr_t>(buf.data()) + fn::GetCharacterData_ReturnValue;
    DinoFullSnapshot snap = ParseFullSnapshot(resultBase, characterPtr);

    // [Save-string investigation] One-time diagnostic: round-trip THIS
    // capture's own just-returned PlayerData bytes through the engine's
    // own PlayerDataToString, and log the result — purely to see a REAL
    // example of the save-string format, since pursuing a StringToPlayerData-
    // based construction path (sidestepping this project's own hand-rolled
    // FString/FName/TArray writes, and the cross-CRT-heap risk that
    // carries — see mod_dino_apply.cpp's WriteFStringW) needs to know
    // that format first. Guarded to log only once per session (this can
    // be a large string) via s_loggedSaveStringExample below. Failure
    // here is silently ignored — this is diagnostic-only, never allowed
    // to affect the actual capture this function exists to do.
    //
    // Written to its own file (reportsDir\save_string_example.json)
    // rather than just logged — mod_logger.h's write() formats into a
    // fixed char msg[4096] buffer with _TRUNCATE, and this string (4955
    // chars in the first capture) silently truncated mid-content as a
    // result. The log line below is now just a short confirmation +
    // preview, never the thing to actually read the content from.
    {
        static std::atomic<bool> s_loggedSaveStringExample{false};
        bool expected = false;
        if (s_loggedSaveStringExample.compare_exchange_strong(expected, true) &&
            g_scanResults.playerDataToStringFuncObj)
        {
            std::vector<uint8_t> p2sBuf((size_t)(fn::PlayerDataToString_ReturnValue + 0x10), 0);   // + 0x10 = one FString
            std::memcpy(p2sBuf.data() + fn::PlayerDataToString_PlayerData, reinterpret_cast<void*>(resultBase), (size_t)off::StructSize);
            if (CallAndCaptureNow_SEH(pe, reinterpret_cast<void*>(g_scanResults.saveManagerCDO),
                                       reinterpret_cast<void*>(g_scanResults.playerDataToStringFuncObj),
                                       p2sBuf.data()))
            {
                struct UE_FString { wchar_t* Data; int32_t Num; int32_t Max; };
                auto* retStr = reinterpret_cast<UE_FString*>(p2sBuf.data() + fn::PlayerDataToString_ReturnValue);
                if (retStr->Data && retStr->Num > 0) {
                    std::wstring wide(retStr->Data, retStr->Data + (retStr->Num - 1));
                    std::string narrow(wide.begin(), wide.end()); // diagnostic-only, ASCII-adequate

                    std::wstring outPath = ETUM::companion::g_companionCfg.reportsDir + L"\\save_string_example.json";
                    std::ofstream f(outPath, std::ios::binary | std::ios::trunc);
                    if (f) {
                        f.write(narrow.data(), static_cast<std::streamsize>(narrow.size()));
                        f.close();
                        LOG_WARN("[SaveStringInvestigation] Wrote full PlayerDataToString example (len=%d) to %ls",
                            retStr->Num, outPath.c_str());
                    } else {
                        LOG_WARN("[SaveStringInvestigation] Could not open %ls for writing — falling back to a "
                            "truncated log preview (len=%d): %.500s",
                            outPath.c_str(), retStr->Num, narrow.c_str());
                    }
                } else {
                    LOG_WARN("[SaveStringInvestigation] PlayerDataToString returned an empty/null string.");
                }
            } else {
                LOG_WARN("[SaveStringInvestigation] SEH fault calling PlayerDataToString — diagnostic only, capture itself is unaffected.");
            }
        }
    }

    // NOTE ON MEMORY: buf's heap-backed FString/TArray fields (SteamId,
    // MateName, Class, SkinCode, Ancestors, BleedingDamages,
    // BleedingTimers, UnlockRequiredMutations) were allocated BY THE
    // ENGINE while populating our buffer, and are never freed here —
    // this project doesn't yet resolve GMalloc/FMemory::Free, and
    // guessing at the wrong free function on engine-owned heap memory
    // risks crashing the server, a worse outcome than a small, slow
    // leak. Deliberately accepted for now; resolving GMalloc properly is
    // a self-contained follow-up if actual memory growth is ever
    // observed in practice, not a blocker here. Now called far more
    // often than before (every dinoLiveUpdateIntervalMs, not just
    // login/60s-timer/death) — worth re-checking this tradeoff if actual
    // memory growth ever shows up, this is the thing that would cause it.

    if (!mem::isValidSteamId(snap.steamId)) {
        LOG_DIAG("[DinoRestore] GetCharacterData call succeeded but SteamId "
            "('%s') wasn't a valid SteamID64 — skipping (likely a "
            "non-player character, or bForceSafe returned a degraded/empty "
            "struct for this pawn's current state).", snap.steamId.c_str());
        return false;
    }

    std::wstring steamIdW(snap.steamId.begin(), snap.steamId.end());

    // See HasCannibalMutationCached's
    // own comment for why this piggybacks on this existing periodic
    // capture instead of a call of its own.
    //
    // [Correction] Checks ALL 12 mutation-name fields on MutationsSnapshot
    // (slot1..4, parentSlot1..4, elderSlot1A/B..4A/B) — NOT just slot1..4.
    // Per the project's own correction: entombing re-derives a dino's slot
    // layout while keeping its actual mutations, so "Cannibalistic" can
    // land somewhere other than slot1..4 after an entomb even though the
    // dino genuinely still has it. Cheap either way (a handful of string
    // compares on an already-in-hand struct), so checking every field
    // rather than trying to reason about which ones can/can't hold a
    // currently-active mutation is the safe default.
    {
        const auto& m = snap.mutations;
        bool hasCannibal =
            m.slot1 == "Cannibalistic" || m.slot2 == "Cannibalistic" ||
            m.slot3 == "Cannibalistic" || m.slot4 == "Cannibalistic" ||
            m.parentSlot1 == "Cannibalistic" || m.parentSlot2 == "Cannibalistic" ||
            m.parentSlot3 == "Cannibalistic" || m.parentSlot4 == "Cannibalistic" ||
            m.elderSlot1A == "Cannibalistic" || m.elderSlot1B == "Cannibalistic" ||
            m.elderSlot2A == "Cannibalistic" || m.elderSlot2B == "Cannibalistic" ||
            m.elderSlot3A == "Cannibalistic" || m.elderSlot3B == "Cannibalistic" ||
            m.elderSlot4A == "Cannibalistic" || m.elderSlot4B == "Cannibalistic";
        std::lock_guard<std::mutex> lk(s_cannibalMutationMtx);
        s_cannibalMutationCache[steamIdW] = hasCannibal;
    }

    // See s_speciesCache's own comment
    // just above for why this piggybacks on this same capture.
    {
        std::lock_guard<std::mutex> lk(s_speciesMtx);
        s_speciesCache[steamIdW] = ETUM::dino_folders::ExtractSpeciesName(snap.classPath);
    }

    // Same piggyback, same reasoning — see s_positionCache.
    {
        std::lock_guard<std::mutex> lk(s_positionMtx);
        s_positionCache[steamIdW] = CachedWorldPos{
            snap.locX, snap.locY, snap.locZ, (long long)GetTickCount64(), true };
    }

    // Same piggyback, same reasoning as the three
    // caches just above — this capture already has everything
    // CheckEventRewards needs (growth, mutations, prime eligibility), so
    // there's no reason for its own separate timer. Every successful
    // capture is checked, not just ones that go on to persist a snapshot
    // below (isSnapshotDue) — a reward earned between two persisted
    // snapshots shouldn't wait for the next one just because nothing
    // else needed this particular tick's data.
    // Called unconditionally now — companion.ini's old
    // eventRewardsEnabled blanket switch is gone; CheckEventRewards checks
    // each of its 4 types' own Reward/Notify FeatureId pair internally,
    // same pattern as CheckVitalsWarnings/CheckPrimeConditions below.
    ETUM::CheckEventRewards(steamIdW, characterPtr, snap);
    // Deliberately independent of CheckEventRewards above — vitals
    // warnings are notification-only (no points) and must work even when
    // every reward type is off. CheckVitalsWarnings checks its own
    // dedicated FeatureId::VitalsWarnings (+ per-vital sub-toggles)
    // internally; see mod_event_rewards.h's own header comment.
    ETUM::CheckVitalsWarnings(steamIdW, characterPtr, snap);
    // Same independence reasoning as CheckVitalsWarnings above —
    // CheckPrimeConditions checks its own dedicated
    // FeatureId::PrimeConditionNotifications (+ per-slot sub-toggles)
    // internally.
    // Decide the custom condition 6 first, so the notification check below
    // sees the byte it just wrote on the next capture.
    ETUM::custom_prime::Evaluate(steamIdW, characterPtr, snap);
    ETUM::CheckPrimeConditions(steamIdW, characterPtr, snap);

    // ── Decide what this capture should do (BEFORE serializing) ─────────
    // snap.captureReason must be set on `snap` itself so it round-trips
    // through SerializeToJson into both live_dino.json and any persisted
    // snapshot — see header for the reasoning behind each
    // trigger. Every capture updates live_dino.json below; only some also
    // persist a timestamped snapshot into the active folder.
    bool isLogin = false, isDeathEdge = false, isSnapshotDue = false;
    // Set at the death edge below when it was BLOOD that ran out, not
    // health — see the note there.
    bool diedFromBloodLoss = false;
    {
        std::lock_guard<std::mutex> lk(s_captureTrackMtx);
        auto& st = s_captureTrack[steamIdW];
        uint64_t now = snap.capturedAtMs;

        if (!st.hasCapturedLogin) {
            isLogin = true;
            st.hasCapturedLogin = true;
            st.lastSnapshotMs = now;
        }

        // Edge-triggered on the dino first reading as dead — NOT re-fired
        // every subsequent poll while the corpse stays that way. This is
        // the sole authoritative death signal for the snapshot system (see
        // mod_dino_folders.h's own note on why the heartbeat's
        // isAI/bIsDead-based detection was replaced).
        //
        // TWO bars, either of which is fatal on its own. Blood is a second
        // health bar rather than a stat feeding the first: hitting zero
        // kills the dino directly and leaves health untouched. Testing
        // health alone therefore missed every bleed-out death entirely —
        // not merely mislabelling them, but never filing them as deaths at
        // all, so the dino sat "active" until the next respawn and got
        // picked up by identity-change detection instead, with no death
        // snapshot and no kill-feed row.
        //
        // See CaptureTrackState::hasSeenPositiveBlood for why the blood
        // half is gated on having previously read a positive value.
        if (snap.blood > 0.0f) st.hasSeenPositiveBlood = true;

        const bool healthGone = (snap.health <= 0.0f);
        const bool bloodGone  = st.hasSeenPositiveBlood && (snap.blood <= 0.0f);
        const bool isDeadNow  = healthGone || bloodGone;

        // See GetCachedAlive's own comment (this
        // file's header) for why this is the SAME cadence as everything
        // else this capture populates, not a per-tick recomputation.
        {
            std::lock_guard<std::mutex> lk(s_aliveMtx);
            s_aliveCache[steamIdW] = !isDeadNow;
        }

        if (isDeadNow && !st.wasDeadLastCapture && !isLogin) {
            isDeathEdge = true;
            // Which bar ran out is the cause of death, known for certain
            // rather than inferred — so it is captured here, at the edge,
            // and not re-derived later from a corpse whose numbers may
            // have moved on. A blood death with health still intact is
            // unambiguously a bleed-out.
            diedFromBloodLoss = bloodGone && !healthGone;
        }
        st.wasDeadLastCapture = isDeadNow;

        if (isLogin || isDeathEdge) {
            st.lastSnapshotMs = now; // avoid a near-duplicate "timer" snapshot right after either
        }
        else if (now - st.lastSnapshotMs >= (uint64_t)ETUM::companion::g_companionCfg.snapshotIntervalMs) {
            isSnapshotDue = true;
            st.lastSnapshotMs = now;
        }
    }

    // "live" covers a capture that's none of the other three — i.e. this
    // call only updates live_dino.json, no timestamped snapshot follows.
    snap.captureReason = isDeathEdge ? "death" : (isLogin ? "login" : (isSnapshotDue ? "timer" : "live"));

    // The only place howDied is ever written. It has to happen
    // HERE, before SerializeToJson below, because the death-edge snapshot
    // is the one that gets moved into dead_dinos\ by MarkCurrentDinoDead —
    // writing it afterwards would mean editing a file that has already been
    // filed away, and the Dead Dinos panel reads that filed copy.
    //
    // The field has existed in the schema (and been rendered by the client
    // as "How You Died", falling back to "Unknown") since it was added as a
    // placeholder; this is what finally fills it in.

    // Sample blood while the dino is still ALIVE. This is the
    // only reading of blood that is any use: the death-edge snapshot is
    // taken up to live_update_interval_ms after death, by which point the
    // bleed has stopped and blood has recovered — see mod_killfeed.h's
    // PreDeathVitals for the observed per-stat breakdown of what does and
    // doesn't survive that gap.
    //
    // Gated on health > 0 so the death capture itself can never overwrite
    // the last living sample with the corpse's reading.
    if (!isDeathEdge && snap.health > 0.0f) {
        bool bleeding = false;
        for (float d : snap.bleedingDamages) { if (d > 0.f) { bleeding = true; break; } }
        ETUM::killfeed::NoteLiveVitals(steamIdW, snap.blood, bleeding);
    }

    ETUM::killfeed::DeathRecord deathRec;
    bool haveDeathRec = false;
    if (isDeathEdge) {
        ETUM::killfeed::HitRecord hit;
        const bool attributed =
            ETUM::killfeed::TakeLastHitter(characterPtr, steamIdW, hit);

        // Claimed unconditionally, on every path, before any branching.
        // The sample describes THIS life; leaving it behind on the paths
        // that don't consult it would let it survive into the player's
        // next dino and calibrate that one's blood peak against the wrong
        // animal. The TTL would eventually clear it, but a respawn is
        // usually much faster than the TTL.
        ETUM::killfeed::PreDeathVitals preDeath;
        ETUM::killfeed::TakePreDeathVitals(steamIdW, preDeath);

        // Five tiers, most authoritative first.
        //
        //   1. Our own ApplyDamage attribution. This is the primary source
        //      and stays the default — it is what has been working.
        //   2. The game's own kill line from the server log. Covers the one
        //      confirmed gap in tier 1: some AI attack paths never reach the
        //      hook, so an Omniraptor kill can arrive with no cached hit.
        //   3. The blood bar observed running out at the edge above.
        //   4. A depleted vital read off this snapshot.
        //   5. Nothing.
        //
        // Tier 2 outranks tiers 3 and 4 deliberately. A real death was
        // labelled "Bled out" by the vitals inference when the log showed an
        // Omniraptor had killed them — a named killer from the game's own
        // record beats a guess assembled from a corpse's leftover numbers.
        ETUM::killfeed::LoggedKill logged;
        bool haveLogged = false;

        if (attributed) {
            snap.howDied = ETUM::killfeed::FormatHowDied(hit);
        } else if ((haveLogged = ETUM::killfeed::TakeLoggedKill(steamIdW, logged))) {
            snap.howDied = ETUM::killfeed::FormatHowDiedFrom(logged.killer);
            LOG_DIAG("[KillFeed] No cached hit for %ls, but the server log names a killer — "
                "using it: %s", steamIdW.c_str(), snap.howDied.c_str());
        } else if (diedFromBloodLoss) {
            // Observed, not inferred: the blood bar reached zero while
            // health was still above it, and that kills a dino outright.
            snap.howDied = "Bled out";
        } else {
            ETUM::killfeed::DeathVitals vitals;
            vitals.hunger    = snap.hunger;
            vitals.maxHunger = snap.maxHunger;
            vitals.thirst    = snap.thirst;
            vitals.maxThirst = snap.maxThirst;
            vitals.oxygen    = snap.oxygen;
            vitals.blood     = snap.blood;
            vitals.preDeath  = preDeath;

            std::string inferred = ETUM::killfeed::InferEnvironmentalCause(vitals);
            snap.howDied = inferred.empty() ? ETUM::killfeed::kUnknownCause : inferred;
        }

        // A logged kill that tier 1 already covered is claimed and dropped
        // rather than left behind, so it cannot be mistaken for the next
        // life's death. Claiming is what TakeLoggedKill does, so this only
        // has to run on the path where it wasn't called.
        if (attributed) {
            ETUM::killfeed::LoggedKill discard;
            ETUM::killfeed::TakeLoggedKill(steamIdW, discard);
        }

        // Assembled now rather than after the folder move below: the
        // victim's base name comes from GetActiveDino, and
        // MarkCurrentDinoDead is exactly the call that stops that being
        // the ACTIVE dino. Reading it first is not an optimisation, it's
        // the only order that works.
        deathRec.atEpochMs      = snap.capturedAtMs;
        deathRec.victimSteamId64 = steamIdW;
        // Was read off the pawn's PlayerName field, which came back
        // empty on this build and left every kill-log row nameless — see
        // ResolveCombatant in mod_killfeed.cpp for why that offset isn't
        // trusted. Resolved from player_data.json instead, same as the
        // killer's name.
        deathRec.victimName     = ETUM::killfeed::ToWideName(
                                      ETUM::killfeed::ResolvePlayerName(steamIdW));
        // Derived from the snapshot in hand rather than from the species
        // cache: this is the exact same call ListMyDeadDinos makes when it
        // builds the Dead Dinos rows, so the kill log and the panel can
        // never disagree about what species a dino was.
        deathRec.victimSpecies  = ETUM::dino_folders::ExtractSpeciesName(snap.classPath);
        deathRec.victimGrowth   = snap.growth;
        // True when EITHER source named a killer — the admin lookup cares
        // that someone was credited, not which mechanism credited them.
        deathRec.attributed     = attributed || haveLogged;
        deathRec.howDied        = snap.howDied;
        if (haveLogged && !attributed) {
            deathRec.killer = logged.killer;
        }
        if (attributed) {
            deathRec.killer = hit.attacker;
            // The cache carries the attacker's steam id, not their name —
            // resolved here, once, rather than per hit.
            if (deathRec.killer.isPlayer)
                deathRec.killer.name = ETUM::killfeed::ToWideName(
                                           ETUM::killfeed::ResolvePlayerName(deathRec.killer.steamId64));
        }
        if (auto active = ETUM::dino_folders::GetActiveDino(steamIdW))
            deathRec.victimBaseName = active->baseName;
        haveDeathRec = true;

        // WHICH bar ran out is logged, not just the verdict. A blood edge
        // firing on a dino that health-wise is fine is the shape a
        // false-positive death would take — and a false positive is worse
        // than a miss here, because st.wasDeadLastCapture latches, so the
        // REAL death moments later would not re-fire the edge and would
        // never get attributed at all.
        LOG_BASIC("[KillFeed] Death edge for %ls — %s (health=%.1f blood=%.1f, "
            "triggered by %hs)",
            steamIdW.c_str(), snap.howDied.c_str(), snap.health, snap.blood,
            diedFromBloodLoss ? "BLOOD (health still above zero)" : "health");
    }

    std::string jsonText = SerializeToJson(snap);

    // Always current, as specified — this is the
    // whole point of this file existing (live reference data +
    // authoritative health<=0 death signal, see mod_dino_folders.h).
    ETUM::dino_folders::WriteLiveDinoFile(steamIdW, jsonText);

    bool snapshotOk = true;
    if (isLogin || isDeathEdge || isSnapshotDue) {
        snapshotOk = WriteSnapshotFile(snap, jsonText);
        if (snapshotOk && isDeathEdge) {
            ETUM::dino_folders::MarkCurrentDinoDead(steamIdW, jsonText);
        }

        // Written after the folder move so the log's
        // victimBaseName points at a dino that is already findable under
        // dead_dinos\ by the time an admin can query it. Deliberately
        // appended for UNATTRIBUTED deaths too: an admin looking at a
        // pattern needs the denominator, and a log that silently omitted
        // them would disagree with the player's own Dead Dinos list about
        // how many times they died.
        if (haveDeathRec) {
            ETUM::killfeed::AppendDeath(deathRec);
        }

        LOG_DIAG("[DinoRestore] Snapshot captured (%s) for %s: key=%d id=%d growth=%.3f "
            "health=%.1f groupId=%d elderStacks=%d mutations=[%s,%s,%s,%s] "
            "persisted=%d",
            snap.captureReason.c_str(), snap.steamId.c_str(), snap.key, snap.id, snap.growth, snap.health,
            snap.groupId, snap.elderReplicationStacksAmount,
            snap.mutations.slot1.c_str(), snap.mutations.slot2.c_str(),
            snap.mutations.slot3.c_str(), snap.mutations.slot4.c_str(),
            (int)snapshotOk);
    }
    else {
        LOG_EXCESSIVE("[DinoRestore] Live update for %s: growth=%.3f health=%.1f",
            snap.steamId.c_str(), snap.growth, snap.health);
    }

    return true;
}

} // anonymous namespace

// ── ParseJsonToSnapshot ──────────────────────────────────────────────────────
// Inverse of SerializeToJson above — mirrors its exact field list/nesting.
// Every field is read with a safe default (0/false/empty) if missing, so a
// snapshot written by an older/newer version of this schema degrades
// gracefully (missing fields end up at their zero-value) rather than
// failing the whole parse — only genuinely malformed JSON (mod_json_value.h
// ::Parse returning false) is treated as a hard failure.
namespace {
void ReadIntArr(const ETUM::json::JsonValue* v, std::vector<int32_t>& out)
{
    out.clear();
    if (!v || !v->isArray()) return;
    for (const auto& e : v->arrVal) out.push_back((int32_t)e.asNumber());
}
void ReadFloatArr(const ETUM::json::JsonValue* v, std::vector<float>& out)
{
    out.clear();
    if (!v || !v->isArray()) return;
    for (const auto& e : v->arrVal) out.push_back((float)e.asNumber());
}
void ReadStrArr(const ETUM::json::JsonValue* v, std::vector<std::string>& out)
{
    out.clear();
    if (!v || !v->isArray()) return;
    for (const auto& e : v->arrVal) out.push_back(e.asString());
}
LinearColorSnap ReadColor(const ETUM::json::JsonValue* v)
{
    LinearColorSnap c;
    if (!v) return c;
    c.r = (float)v->num("r"); c.g = (float)v->num("g");
    c.b = (float)v->num("b"); c.a = (float)v->num("a");
    return c;
}
} // anonymous namespace

bool ParseJsonToSnapshot(const std::string& jsonText, DinoFullSnapshot& out)
{
    ETUM::json::JsonValue root;
    if (!ETUM::json::Parse(jsonText, root) || !root.isObject()) return false;
    const auto& j = root;

    out = DinoFullSnapshot{}; // reset to defaults before filling in

    out.capturedAtMs = (uint64_t)j.num("capturedAtMs");
    out.captureReason = j.str("captureReason");
    out.steamId = j.str("steamId");
    // characterPtr intentionally NOT parsed back — it was written as an
    // informational hex string for humans reading the file, never meant
    // to be reconstituted into a live pointer from a past session.
    out.key = (int32_t)j.num("key");
    out.id = (int32_t)j.num("id");
    out.mateId = (int32_t)j.num("mateId");
    out.mateName = j.str("mateName");
    out.classPath = j.str("classPath");
    out.howDied = j.str("howDied"); // empty default if absent — older snapshot files predate this field
    ReadIntArr(j.arr("ancestors"), out.ancestors);

    if (const auto* c = j.obj("customizer")) {
        out.customizer.isFemale = c->bl("isFemale");
        out.customizer.skinVariation = (float)c->num("skinVariation");
        out.customizer.patternIndex = (int32_t)c->num("patternIndex");
        out.customizer.themeIndex = (int32_t)c->num("themeIndex");
        out.customizer.maleDisplayColor = ReadColor(c->obj("maleDisplayColor"));
        out.customizer.markingsColor = ReadColor(c->obj("markingsColor"));
        out.customizer.bodyColor = ReadColor(c->obj("bodyColor"));
        out.customizer.flankColor = ReadColor(c->obj("flankColor"));
        out.customizer.underbellyColor = ReadColor(c->obj("underbellyColor"));
        out.customizer.teethColor = ReadColor(c->obj("teethColor"));
        out.customizer.mouthColor = ReadColor(c->obj("mouthColor"));
        out.customizer.clawsColor = ReadColor(c->obj("clawsColor"));
        out.customizer.detail1Color = ReadColor(c->obj("detail1Color"));
        out.customizer.eyesColor = ReadColor(c->obj("eyesColor"));
        out.customizer.skinCode = c->str("skinCode");
    }

    if (const auto* loc = j.obj("location")) {
        out.locX = loc->num("x"); out.locY = loc->num("y"); out.locZ = loc->num("z");
    }
    out.yaw = (float)j.num("yaw");
    out.growth = (float)j.num("growth");
    out.health = (float)j.num("health");
    out.stamina = (float)j.num("stamina");
    out.hunger = (float)j.num("hunger");
    out.thirst = (float)j.num("thirst");
    out.oxygen = (float)j.num("oxygen");
    out.blood = (float)j.num("blood");
    out.lockedDamage = (float)j.num("lockedDamage");
    out.maxStamina = (float)j.num("maxStamina");
    out.maxHunger = (float)j.num("maxHunger");
    out.maxThirst = (float)j.num("maxThirst");
    out.groupId = (int32_t)j.num("groupId");
    out.mouthGore = (float)j.num("mouthGore");
    ReadFloatArr(j.arr("bleedingDamages"), out.bleedingDamages);
    ReadFloatArr(j.arr("bleedingTimers"), out.bleedingTimers);
    out.vomitDuration = (float)j.num("vomitDuration");

    if (const auto* n = j.obj("nutrients")) {
        out.nutrients.carbValue = (float)n->num("carbValue");
        out.nutrients.proteinValue = (float)n->num("proteinValue");
        out.nutrients.lipidValue = (float)n->num("lipidValue");
        out.nutrients.lastNutrientEaten = (uint8_t)n->num("lastNutrientEaten");
        out.nutrients.malnutrition = n->bl("malnutrition");
        out.nutrients.bonesValue = (float)n->num("bonesValue");
        out.nutrients.cannibalValue = (float)n->num("cannibalValue");
        out.nutrients.magyValue = (float)n->num("magyValue");
        out.nutrients.rottenFleshValue = (float)n->num("rottenFleshValue");
        out.nutrients.mushroomsValue = (float)n->num("mushroomsValue");
    }

    out.headFracturedHealth = (float)j.num("headFracturedHealth");
    out.bodyFracturedHealth = (float)j.num("bodyFracturedHealth");
    out.legsFracturedHealth = (float)j.num("legsFracturedHealth");
    out.dietMeter = (float)j.num("dietMeter");
    out.special1 = (float)j.num("special1");
    out.hallucinationMeter = (float)j.num("hallucinationMeter");

    if (const auto* e = j.obj("negativeEffects")) {
        out.negativeEffects.slovenly = e->bl("slovenly");
        out.negativeEffects.fluidDeficient = e->bl("fluidDeficient");
        out.negativeEffects.hasCataracts = e->bl("hasCataracts");
        out.negativeEffects.glassBones = e->bl("glassBones");
        out.negativeEffects.isSickState = e->bl("isSickState");
        out.negativeEffects.isHeadFractured = e->bl("isHeadFractured");
        out.negativeEffects.isBodyFractured = e->bl("isBodyFractured");
        out.negativeEffects.isLegsFractured = e->bl("isLegsFractured");
    }

    if (const auto* m = j.obj("mutations")) {
        out.mutations.slot1 = m->str("slot1"); out.mutations.slot2 = m->str("slot2");
        out.mutations.slot3 = m->str("slot3"); out.mutations.slot4 = m->str("slot4");
        out.mutations.parentSlot1 = m->str("parentSlot1"); out.mutations.parentSlot2 = m->str("parentSlot2");
        out.mutations.parentSlot3 = m->str("parentSlot3"); out.mutations.parentSlot4 = m->str("parentSlot4");
        out.mutations.elderSlot1A = m->str("elderSlot1A"); out.mutations.elderSlot2A = m->str("elderSlot2A");
        out.mutations.elderSlot3A = m->str("elderSlot3A"); out.mutations.elderSlot4A = m->str("elderSlot4A");
        out.mutations.elderSlot1B = m->str("elderSlot1B"); out.mutations.elderSlot2B = m->str("elderSlot2B");
        out.mutations.elderSlot3B = m->str("elderSlot3B"); out.mutations.elderSlot4B = m->str("elderSlot4B");
        out.mutations.photosyntheticTissueStatAdder = (float)m->num("photosyntheticTissueStatAdder");
        out.mutations.photosynthesisStatAdder = (float)m->num("photosynthesisStatAdder");
        out.mutations.nocturnalStatAdder = (float)m->num("nocturnalStatAdder");
        out.mutations.featherweightTimeReducer = (float)m->num("featherweightTimeReducer");
        out.mutations.hydrodynamicSwimSpeedAdder = (float)m->num("hydrodynamicSwimSpeedAdder");
        out.mutations.canPitOrgan = (float)m->num("canPitOrgan");
        out.mutations.waderMultiplier = (float)m->num("waderMultiplier");
        out.mutations.canDeciferHumanWriting = m->bl("canDeciferHumanWriting");
    }

    if (const auto* mr = j.obj("mutationRequirements")) {
        ReadStrArr(mr->arr("unlockRequiredMutations"), out.mutationRequirements.unlockRequiredMutations);
        out.mutationRequirements.fractureMovementTime = (float)mr->num("fractureMovementTime");
    }

    out.mutationProlificReproductionChild = (float)j.num("mutationProlificReproductionChild");

    if (const auto* se = j.obj("skinEffects")) {
        out.skinEffects.wetAmount = (float)se->num("wetAmount");
        out.skinEffects.duckweedAmount = (float)se->num("duckweedAmount");
        out.skinEffects.dryDuckweedAmount = (float)se->num("dryDuckweedAmount");
        out.skinEffects.mudAmount = (float)se->num("mudAmount");
        out.skinEffects.dryMudAmount = (float)se->num("dryMudAmount");
        out.skinEffects.bloodAmount = (float)se->num("bloodAmount");
        out.skinEffects.dryBloodAmount = (float)se->num("dryBloodAmount");
        out.skinEffects.dirtAmount = (float)se->num("dirtAmount");
        out.skinEffects.dustAmount = (float)se->num("dustAmount");
        out.skinEffects.vomitAmount = (float)se->num("vomitAmount");
    }

    out.wetDirection = (float)j.num("wetDirection");
    out.isSheltered = j.bl("isSheltered");
    out.canUseSpawnCode = j.bl("canUseSpawnCode");
    out.spawnCodeTimesUsed = (int32_t)j.num("spawnCodeTimesUsed");
    out.elderReplicationStacksAmount = (int32_t)j.num("elderReplicationStacksAmount");

    if (const auto* p = j.obj("eligiblePrime")) {
        out.eligiblePrime.cond1 = p->bl("cond1"); out.eligiblePrime.cond2 = p->bl("cond2");
        out.eligiblePrime.cond3 = p->bl("cond3"); out.eligiblePrime.cond4 = p->bl("cond4");
        out.eligiblePrime.cond5 = p->bl("cond5"); out.eligiblePrime.cond6 = p->bl("cond6");
        out.eligiblePrime.cond7 = p->bl("cond7"); out.eligiblePrime.cond8 = p->bl("cond8");
        out.eligiblePrime.cond9 = p->bl("cond9"); out.eligiblePrime.cond10 = p->bl("cond10");
        out.eligiblePrime.isEligiblePrime = p->bl("isEligiblePrime");
    }

    // Eggs[0..3] — see DinoFullSnapshot's EggSnapshot comment. Keyed
    // sub-objects ("egg0".."egg3"), matching SerializeToJson's own shape
    // (see that function's comment for why, vs. a JSON array). Missing/
    // malformed entries degrade to all-zero eggs (same graceful-default
    // posture as every other field in this parser).
    if (const auto* eggsObj = j.obj("eggs")) {
        for (int i = 0; i < 4; ++i) {
            if (const auto* eg = eggsObj->obj("egg" + std::to_string(i))) {
                out.eggs[i].exists = eg->bl("exists");
                out.eggs[i].progress = (float)eg->num("progress");
                out.eggs[i].carb = (float)eg->num("carb");
                out.eggs[i].lipid = (float)eg->num("lipid");
                out.eggs[i].protein = (float)eg->num("protein");
            }
        }
    }

    return true;
}

void MaybeCaptureFromHeartbeat(const std::wstring& steamId64, uintptr_t pawnPtr)
{
    // Single choke point for both of this function's
    // call sites (mod_heartbeat.cpp's login and timer/death paths) plus
    // any future one — gating each call site individually would mean a
    // new caller silently bypasses the toggle unless someone remembers to
    // add the check there too.
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::SnapshotCapture)) return;
    if (!pawnPtr) return;

    uint64_t now = WallClockEpochMs();
    bool doCapture = false;
    {
        std::lock_guard<std::mutex> lk(s_captureTrackMtx);
        auto& st = s_captureTrack[steamId64];

        // A pawn
        // change means this is a DIFFERENT dino life than whatever the
        // cannibal-mutation/species caches currently hold for this
        // steamId — those were populated from the PREVIOUS pawn's data
        // and must not be left describing a dino that no longer exists.
        // As specified: a dino WITHOUT the mutation
        // must never be shown as having it, so the stale value is cleared
        // to false/empty immediately here (synchronously, before any
        // capture attempt) rather than left in place until the forced
        // capture below completes — closing the window where a stale
        // "true" could linger and mislead the map's species-mode filter.
        // (0 -> non-zero on this player's very first pawn this session
        // also takes this path — harmless, the cache has nothing to
        // clear yet either way.)
        if (pawnPtr != st.lastPawnPtr) {
            st.lastPawnPtr = pawnPtr;
            {
                std::lock_guard<std::mutex> lk2(s_cannibalMutationMtx);
                s_cannibalMutationCache[steamId64] = false;
            }
            {
                std::lock_guard<std::mutex> lk3(s_speciesMtx);
                s_speciesCache[steamId64].clear();
            }
            {
                // Same reasoning as the species/cannibal clears above: a
                // new pawn means the cached position belongs to the
                // PREVIOUS dino. Better for the map to briefly show
                // nothing than to show a stale dot at a dead dino's last
                // location — which, at a respawn, is exactly where other
                // players might go looking.
                std::lock_guard<std::mutex> lk4(s_positionMtx);
                s_positionCache.erase(steamId64);
            }
            // Bypass the normal throttle entirely — waiting up to a full
            // dinoLiveUpdateIntervalMs to learn the new dino's actual
            // mutation/species would mean the map keeps showing this
            // player as neither cannibal-flagged nor any species (falls
            // out of every species-mode filter) for that whole window,
            // right when they most likely just respawned into view. Also
            // covers entomb, which the project owner notes keeps species/
            // mutations but can shuffle WHICH slot each mutation lands
            // in — this forced re-capture is what re-reads that
            // post-entomb slot layout instead of trusting the pre-entomb
            // cache.
            doCapture = true;
            st.lastLiveUpdateMs = now;
        }
        else if (now - st.lastLiveUpdateMs >= ETUM::companion::g_companionCfg.dinoLiveUpdateIntervalMs) {
            doCapture = true;
            st.lastLiveUpdateMs = now;
        }
    } // release lock before the (comparatively slow) engine call + disk I/O below

    if (doCapture)
        CallAndCaptureNow(steamId64, pawnPtr);
}

bool ForceCaptureNow(const std::wstring& steamId64, uintptr_t pawnPtr)
{
    if (!pawnPtr) return false;
    bool ok = CallAndCaptureNow(steamId64, pawnPtr);
    if (ok) {
        // Keep MaybeCaptureFromHeartbeat's own throttle in sync — without
        // this, the heartbeat's very next regular poll for this same
        // player would immediately re-capture too (now - 0-ish age),
        // doing redundant work right after this forced one.
        std::lock_guard<std::mutex> lk(s_captureTrackMtx);
        s_captureTrack[steamId64].lastLiveUpdateMs = WallClockEpochMs();
    }
    return ok;
}

void ClearCaptureTrack(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lk(s_captureTrackMtx);
    s_captureTrack.erase(steamId64);

    // Same reconnect-hygiene reasoning
    // as s_captureTrack's own erase above — a reconnecting player
    // shouldn't carry a stale cannibal-mutation verdict from whatever
    // dino they were playing last session until their first fresh
    // capture completes.
    std::lock_guard<std::mutex> lk2(s_cannibalMutationMtx);
    s_cannibalMutationCache.erase(steamId64);

    // Same reconnect-hygiene reasoning — a
    // reconnecting player shouldn't carry a stale alive/dead verdict from
    // their previous session/pawn until their first fresh capture lands.
    std::lock_guard<std::mutex> lk5(s_aliveMtx);
    s_aliveCache.erase(steamId64);

    std::lock_guard<std::mutex> lk3(s_speciesMtx);
    s_speciesCache.erase(steamId64);

    std::lock_guard<std::mutex> lk4(s_positionMtx);
    s_positionCache.erase(steamId64);
}

bool HasCannibalMutationCached(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lk(s_cannibalMutationMtx);
    auto it = s_cannibalMutationCache.find(steamId64);
    return it != s_cannibalMutationCache.end() && it->second;
}

bool GetCachedAlive(const std::wstring& steamId64, bool& outAlive)
{
    std::lock_guard<std::mutex> lk(s_aliveMtx);
    auto it = s_aliveCache.find(steamId64);
    if (it == s_aliveCache.end()) return false;
    outAlive = it->second;
    return true;
}

std::wstring GetCachedSpecies(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lk(s_speciesMtx);
    auto it = s_speciesCache.find(steamId64);
    return it != s_speciesCache.end() ? it->second : std::wstring();
}

bool GetCachedWorldPosition(const std::wstring& steamId64, double& outX, double& outY, double& outZ,
                            long long* outAgeMs)
{
    std::lock_guard<std::mutex> lk(s_positionMtx);
    auto it = s_positionCache.find(steamId64);
    if (it == s_positionCache.end() || !it->second.valid) return false;
    outX = it->second.x; outY = it->second.y; outZ = it->second.z;
    if (outAgeMs) *outAgeMs = (long long)GetTickCount64() - it->second.capturedAtMs;
    return true;
}

bool LookupCachedFName(const std::string& name, int32_t& outCompIdx, int32_t& outNumber)
{
    if (name.empty()) return false;
    std::lock_guard<std::mutex> lk(s_fnameCacheMtx);
    auto it = s_fnameCache.find(name);
    if (it == s_fnameCache.end()) return false;
    outCompIdx = it->second.first;
    outNumber  = it->second.second;
    return true;
}

bool GetCachedCustomizerVtable(uintptr_t& outVtable)
{
    std::lock_guard<std::mutex> lk(s_customizerVtableMtx);
    if (!s_customizerVtable) return false;
    outVtable = s_customizerVtable;
    return true;
}

std::vector<std::string> ListCachedFNames()
{
    std::vector<std::string> out;
    {
        std::lock_guard<std::mutex> lk(s_fnameCacheMtx);
        out.reserve(s_fnameCache.size());
        for (const auto& kv : s_fnameCache) out.push_back(kv.first);
    }
    std::sort(out.begin(), out.end());
    return out;
}


// ── Track A: manual ring-buffer capture (FALLBACK) ──

namespace {
    std::mutex                                              s_mtx;
    std::unordered_map<std::wstring, std::deque<DinoSnapshot>> s_history;
}

void Feed(const std::wstring& steamId64, const DinoSnapshot& snap)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    auto& ring = s_history[steamId64];
    ring.push_back(snap);
    while (ring.size() > (size_t)ETUM::companion::g_companionCfg.snapshotRingCapacity)
        ring.pop_front();
}

std::deque<DinoSnapshot> GetHistory(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    auto it = s_history.find(steamId64);
    if (it == s_history.end()) return {};
    return it->second;
}

std::optional<DinoSnapshot> FindNearest(const std::wstring& steamId64, uint64_t targetTimestampMs)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    auto it = s_history.find(steamId64);
    if (it == s_history.end() || it->second.empty()) return std::nullopt;

    const DinoSnapshot* best = &it->second.front();
    for (const auto& snap : it->second) {
        if (snap.timestampMs <= targetTimestampMs)
            best = &snap;
        else
            break;
    }
    return *best;
}

void ClearHistory(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    s_history.erase(steamId64);
}

void RegisterLayouts()
{
    ETUM::layouts::Add("TIPlayerData", "StructSize", &off::StructSize);
    ETUM::layouts::Add("CustomizerDataBase", "Size", &off::cust::Size);
    ETUM::layouts::Add("GetCharacterData", "Character", &fn::GetCharacterData_Character);
    ETUM::layouts::Add("GetCharacterData", "bForceSafe", &fn::GetCharacterData_bForceSafe);
    ETUM::layouts::Add("GetCharacterData", "ReturnValue", &fn::GetCharacterData_ReturnValue);
    ETUM::layouts::Add("PlayerDataToString", "PlayerData", &fn::PlayerDataToString_PlayerData);
    ETUM::layouts::Add("PlayerDataToString", "ReturnValue", &fn::PlayerDataToString_ReturnValue);
    ETUM::layouts::Add("StringToPlayerData", "String", &fn::StringToPlayerData_String);
    ETUM::layouts::Add("StringToPlayerData", "ReturnValue", &fn::StringToPlayerData_ReturnValue);
    ETUM::layouts::Add("TIPlayerData", "Key", &off::Key);
    ETUM::layouts::Add("TIPlayerData", "SteamId", &off::SteamId);
    ETUM::layouts::Add("TIPlayerData", "ID", &off::ID);
    ETUM::layouts::Add("TIPlayerData", "MateId", &off::MateId);
    ETUM::layouts::Add("TIPlayerData", "MateName", &off::MateName);
    ETUM::layouts::Add("TIPlayerData", "Class", &off::Class);
    ETUM::layouts::Add("TIPlayerData", "Ancestors", &off::Ancestors);
    ETUM::layouts::Add("TIPlayerData", "CustomizedData", &off::CustomizedData);
    ETUM::layouts::Add("TIPlayerData", "Location", &off::Location);
    ETUM::layouts::Add("TIPlayerData", "Yaw", &off::Yaw);
    ETUM::layouts::Add("TIPlayerData", "Growth", &off::Growth);
    ETUM::layouts::Add("TIPlayerData", "Health", &off::Health);
    ETUM::layouts::Add("TIPlayerData", "Stamina", &off::Stamina);
    ETUM::layouts::Add("TIPlayerData", "Hunger", &off::Hunger);
    ETUM::layouts::Add("TIPlayerData", "Thirst", &off::Thirst);
    ETUM::layouts::Add("TIPlayerData", "Oxygen", &off::Oxygen);
    ETUM::layouts::Add("TIPlayerData", "Blood", &off::Blood);
    ETUM::layouts::Add("TIPlayerData", "LockedDamage", &off::LockedDamage);
    ETUM::layouts::Add("TIPlayerData", "MaxStamina", &off::MaxStamina);
    ETUM::layouts::Add("TIPlayerData", "MaxHunger", &off::MaxHunger);
    ETUM::layouts::Add("TIPlayerData", "MaxThirst", &off::MaxThirst);
    ETUM::layouts::Add("TIPlayerData", "GroupId", &off::GroupId);
    ETUM::layouts::Add("TIPlayerData", "MouthGore", &off::MouthGore);
    ETUM::layouts::Add("TIPlayerData", "BleedingDamages", &off::BleedingDamages);
    ETUM::layouts::Add("TIPlayerData", "BleedingTimers", &off::BleedingTimers);
    ETUM::layouts::Add("TIPlayerData", "VomitDuration", &off::VomitDuration);
    ETUM::layouts::Add("TIPlayerData", "SavedNutrientsStruct", &off::SavedNutrientsStruct);
    ETUM::layouts::Add("TIPlayerData", "HeadFracturedHealth", &off::HeadFracturedHealth);
    ETUM::layouts::Add("TIPlayerData", "BodyFracturedHealth", &off::BodyFracturedHealth);
    ETUM::layouts::Add("TIPlayerData", "LegsFracturedHealth", &off::LegsFracturedHealth);
    ETUM::layouts::Add("TIPlayerData", "DietMeter", &off::DietMeter);
    ETUM::layouts::Add("TIPlayerData", "Special1", &off::Special1);
    ETUM::layouts::Add("TIPlayerData", "HallucinationMeter", &off::HallucinationMeter);
    ETUM::layouts::Add("TIPlayerData", "NegativeEffects", &off::NegativeEffects);
    ETUM::layouts::Add("TIPlayerData", "Mutations", &off::Mutations);
    ETUM::layouts::Add("TIPlayerData", "MutationRequirements", &off::MutationRequirements);
    ETUM::layouts::Add("TIPlayerData", "MutationProlificReproductionChild", &off::MutationProlificReproductionChild);
    ETUM::layouts::Add("TIPlayerData", "SavedSkinEffects", &off::SavedSkinEffects);
    ETUM::layouts::Add("TIPlayerData", "WetDirection", &off::WetDirection);
    ETUM::layouts::Add("TIPlayerData", "bIsSheltered", &off::bIsSheltered);
    ETUM::layouts::Add("TIPlayerData", "bCanUseSpawnCode", &off::bCanUseSpawnCode);
    ETUM::layouts::Add("TIPlayerData", "SpawnCodeTimesUsed", &off::SpawnCodeTimesUsed);
    ETUM::layouts::Add("TIPlayerData", "ElderReplicationStacksAmount", &off::ElderReplicationStacksAmount);
    ETUM::layouts::Add("TIPlayerData", "EligiblePrimeData", &off::EligiblePrimeData);
    ETUM::layouts::Add("TIPlayerData", "Eggs", &off::Eggs);
    ETUM::layouts::Add("CustomizerDataBase", "bIsFemale", &off::cust::bIsFemale);
    ETUM::layouts::Add("CustomizerDataBase", "SkinVariation", &off::cust::SkinVariation);
    ETUM::layouts::Add("CustomizerDataBase", "PatternIndex", &off::cust::PatternIndex);
    ETUM::layouts::Add("CustomizerDataBase", "ThemeIndex", &off::cust::ThemeIndex);
    ETUM::layouts::Add("CustomizerDataBase", "MaleDisplayColor", &off::cust::MaleDisplayColor);
    ETUM::layouts::Add("CustomizerDataBase", "MarkingsColor", &off::cust::MarkingsColor);
    ETUM::layouts::Add("CustomizerDataBase", "BodyColor", &off::cust::BodyColor);
    ETUM::layouts::Add("CustomizerDataBase", "FlankColor", &off::cust::FlankColor);
    ETUM::layouts::Add("CustomizerDataBase", "UnderbellyColor", &off::cust::UnderbellyColor);
    ETUM::layouts::Add("CustomizerDataBase", "TeethColor", &off::cust::TeethColor);
    ETUM::layouts::Add("CustomizerDataBase", "MouthColor", &off::cust::MouthColor);
    ETUM::layouts::Add("CustomizerDataBase", "ClawsColor", &off::cust::ClawsColor);
    ETUM::layouts::Add("CustomizerDataBase", "Detail1Color", &off::cust::Detail1Color);
    ETUM::layouts::Add("CustomizerDataBase", "EyesColor", &off::cust::EyesColor);
    ETUM::layouts::Add("CustomizerDataBase", "SkinCode", &off::cust::SkinCode);
    ETUM::layouts::Add("NutrientsValues", "CarbValue", &off::nutr::CarbValue);
    ETUM::layouts::Add("NutrientsValues", "ProteinValue", &off::nutr::ProteinValue);
    ETUM::layouts::Add("NutrientsValues", "LipidValue", &off::nutr::LipidValue);
    ETUM::layouts::Add("NutrientsValues", "LastNutrientEaten", &off::nutr::LastNutrientEaten);
    ETUM::layouts::Add("NutrientsValues", "bMalnutrition", &off::nutr::bMalnutrition);
    ETUM::layouts::Add("NutrientsValues", "BonesValue", &off::nutr::BonesValue);
    ETUM::layouts::Add("NutrientsValues", "CannibalValue", &off::nutr::CannibalValue);
    ETUM::layouts::Add("NutrientsValues", "MagyValue", &off::nutr::MagyValue);
    ETUM::layouts::Add("NutrientsValues", "RottenFleshValue", &off::nutr::RottenFleshValue);
    ETUM::layouts::Add("NutrientsValues", "MushroomsValue", &off::nutr::MushroomsValue);
    ETUM::layouts::Add("NegativeEffects", "bSlovenly", &off::neg::bSlovenly);
    ETUM::layouts::Add("NegativeEffects", "bFluidDeficient", &off::neg::bFluidDeficient);
    ETUM::layouts::Add("NegativeEffects", "bHasCataracts", &off::neg::bHasCataracts);
    ETUM::layouts::Add("NegativeEffects", "bGlassBones", &off::neg::bGlassBones);
    ETUM::layouts::Add("NegativeEffects", "bIsSickState", &off::neg::bIsSickState);
    ETUM::layouts::Add("NegativeEffects", "bIsHeadFractured", &off::neg::bIsHeadFractured);
    ETUM::layouts::Add("NegativeEffects", "bIsBodyFractured", &off::neg::bIsBodyFractured);
    ETUM::layouts::Add("NegativeEffects", "bIsLegsFractured", &off::neg::bIsLegsFractured);
    ETUM::layouts::Add("ReplicatedMutationsData", "MutationSlot1", &off::mut::MutationSlot1);
    ETUM::layouts::Add("ReplicatedMutationsData", "MutationSlot2", &off::mut::MutationSlot2);
    ETUM::layouts::Add("ReplicatedMutationsData", "MutationSlot3", &off::mut::MutationSlot3);
    ETUM::layouts::Add("ReplicatedMutationsData", "MutationSlot4", &off::mut::MutationSlot4);
    ETUM::layouts::Add("ReplicatedMutationsData", "ParentMutationSlot1", &off::mut::ParentMutationSlot1);
    ETUM::layouts::Add("ReplicatedMutationsData", "ParentMutationSlot2", &off::mut::ParentMutationSlot2);
    ETUM::layouts::Add("ReplicatedMutationsData", "ParentMutationSlot3", &off::mut::ParentMutationSlot3);
    ETUM::layouts::Add("ReplicatedMutationsData", "ParentMutationSlot4", &off::mut::ParentMutationSlot4);
    ETUM::layouts::Add("ReplicatedMutationsData", "ElderMutationSlot1A", &off::mut::ElderMutationSlot1A);
    ETUM::layouts::Add("ReplicatedMutationsData", "ElderMutationSlot2A", &off::mut::ElderMutationSlot2A);
    ETUM::layouts::Add("ReplicatedMutationsData", "ElderMutationSlot3A", &off::mut::ElderMutationSlot3A);
    ETUM::layouts::Add("ReplicatedMutationsData", "ElderMutationSlot4A", &off::mut::ElderMutationSlot4A);
    ETUM::layouts::Add("ReplicatedMutationsData", "ElderMutationSlot1B", &off::mut::ElderMutationSlot1B);
    ETUM::layouts::Add("ReplicatedMutationsData", "ElderMutationSlot2B", &off::mut::ElderMutationSlot2B);
    ETUM::layouts::Add("ReplicatedMutationsData", "ElderMutationSlot3B", &off::mut::ElderMutationSlot3B);
    ETUM::layouts::Add("ReplicatedMutationsData", "ElderMutationSlot4B", &off::mut::ElderMutationSlot4B);
    ETUM::layouts::Add("ReplicatedMutationsData", "PhotosyntheticTissueStatAdder", &off::mut::PhotosyntheticTissueStatAdder);
    ETUM::layouts::Add("ReplicatedMutationsData", "PhotosynthesisStatAdder", &off::mut::PhotosynthesisStatAdder);
    ETUM::layouts::Add("ReplicatedMutationsData", "NocturnalStatAdder", &off::mut::NocturnalStatAdder);
    ETUM::layouts::Add("ReplicatedMutationsData", "FeatherweightTimeReducer", &off::mut::FeatherweightTimeReducer);
    ETUM::layouts::Add("ReplicatedMutationsData", "HydrodynamicSwimSpeedAdder", &off::mut::HydrodynamicSwimSpeedAdder);
    ETUM::layouts::Add("ReplicatedMutationsData", "CanPitOrgan", &off::mut::CanPitOrgan);
    ETUM::layouts::Add("ReplicatedMutationsData", "WaderMultiplier", &off::mut::WaderMultiplier);
    ETUM::layouts::Add("ReplicatedMutationsData", "bCanDeciferHumanWriting", &off::mut::bCanDeciferHumanWriting);
    ETUM::layouts::Add("MutationsRequirements", "UnlockRequiredMutations", &off::mutreq::UnlockRequiredMutations);
    ETUM::layouts::Add("MutationsRequirements", "FractureMovementTime", &off::mutreq::FractureMovementTime);
    ETUM::layouts::Add("SkinEffects", "WetAmount", &off::skinfx::WetAmount);
    ETUM::layouts::Add("SkinEffects", "DuckweedAmount", &off::skinfx::DuckweedAmount);
    ETUM::layouts::Add("SkinEffects", "DryDuckweedAmount", &off::skinfx::DryDuckweedAmount);
    ETUM::layouts::Add("SkinEffects", "MudAmount", &off::skinfx::MudAmount);
    ETUM::layouts::Add("SkinEffects", "DryMudAmount", &off::skinfx::DryMudAmount);
    ETUM::layouts::Add("SkinEffects", "BloodAmount", &off::skinfx::BloodAmount);
    ETUM::layouts::Add("SkinEffects", "DryBloodAmount", &off::skinfx::DryBloodAmount);
    ETUM::layouts::Add("SkinEffects", "DirtAmount", &off::skinfx::DirtAmount);
    ETUM::layouts::Add("SkinEffects", "DustAmount", &off::skinfx::DustAmount);
    ETUM::layouts::Add("SkinEffects", "VomitAmount", &off::skinfx::VomitAmount);
    ETUM::layouts::Add("TIEgg", "bExists", &off::egg::bExists);
    ETUM::layouts::Add("TIEgg", "Progress", &off::egg::Progress);
    ETUM::layouts::Add("TIEgg", "ProteinContent", &off::egg::ProteinContent);
    ETUM::layouts::Add("TIEgg", "LipidContent", &off::egg::LipidContent);
    ETUM::layouts::Add("TIEgg", "CarbContent", &off::egg::CarbContent);
    ETUM::layouts::Add("TIEgg", "Stride", &off::egg::Stride);
    ETUM::layouts::Add("TIPlayerData", "ReturnBufferSize", &off::ReturnBufferSize);
}

} // namespace ETUM::dino_restore
