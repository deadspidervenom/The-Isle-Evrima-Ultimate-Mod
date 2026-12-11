// ============================================================
// PURPOSE: mod_dino_apply.h implementation. See that file's AI reference
//          notes for the full architecture rationale.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstring>
#include <vector>
#include <random>

#include "mod_dino_apply.h"
#include "mod_memory.h"
#include "mod_offset_scanner.h"
#include "mod_config.h"
#include "mod_layouts.h"
#include "mod_logger.h"
#include "mod_hooks.h"  // g_capturedZoneNameObjectPtr/g_capturedCustomizerVtableRva (RequestRespawn/AddSpawnRequest capture)

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::dino_apply {

using ETUM::dino_restore::DinoFullSnapshot;
namespace off = ETUM::dino_restore::off;

namespace {

// ── TISpawnData field offsets ───────────────────────────────────────────────
// Every value here is transcribed directly from the supplied
// UE4SS_ObjectDump.txt (Function /Script/TheIsle.TIGameModeBase:
// AddSpawnRequest's SpawnData StructProperty, and the standalone
// ScriptStruct /Script/TheIsle.TISpawnData entry) — same sourcing tier as
// mod_dino_restore.h's off:: table. PlayerData's own sub-fields reuse that
// existing off:: table directly (relative to PLAYERDATA_BASE below), not
// duplicated here.
namespace spawn {
    uintptr_t RequestTime             = 0x00; // float — left 0; engine's own queue-time semantics not reverse-engineered, and the one confirmed-working reference call site never sets it either
    uintptr_t Controller               = 0x08; // UObject*
    uintptr_t SteamId                  = 0x10; // FString
    uintptr_t Class                    = 0x20; // FString
    uintptr_t bKeepActualLoc            = 0x30; // bool
    uintptr_t bLoadOnly                 = 0x31; // bool
    uintptr_t bDefaultSpawn             = 0x32; // bool
    uintptr_t SpawnLocation             = 0x38; // FVector (3x double, UE5)
    uintptr_t CustomizerData            = 0x50; // CustomizerDataBase, 200 bytes — SAME layout as off::cust, reused relative to this base
    uintptr_t Nest                      = 0x118; // UObject* — left null, no nest
    uintptr_t EggIndex                  = 0x120; // int32 — left 0
    uintptr_t ZoneName                  = 0x128; // FText, 16 bytes — left zeroed (all-zero bytes = default/empty FText); we have no confirmed-safe FText CONSTRUCTION recipe for the write direction, and an empty zone name is a safe, harmless default
    uintptr_t bUseQuickRespawn          = 0x138; // bool
    uintptr_t bPreserveSpawnLocation    = 0x139; // bool
    uintptr_t bForceWaterConfinement    = 0x13A; // bool
    uintptr_t bBypassServerPersistence  = 0x13B; // bool
    uintptr_t bSpawnGenericCharacter    = 0x13C; // bool
    uintptr_t PlayerData                = 0x140; // FTIPlayerData, 0x300 bytes — confirmed independently 3 ways: (1) this gap, (2) mod_dino_restore.cpp's kReturnStructSize-0x10, (3) TISaveManager:PlayerDataToString's own ReturnValue offset in the dump

    // TISpawnData grew 3 new trailing fields
    // after PlayerData, confirmed via a fresh UE4SS_ObjectDump.txt taken
    // after that update: bPersistenceLoadStarted (bool, 0x440),
    // bPersistenceLoadComplete (bool, 0x441), PersistenceLoadRequestId
    // (int64, 0x448). None of these existed in the pre-update dump this
    // feature was originally built against — this silently shifted
    // AddSpawnRequest's own bAddHud/bLoadSaved params from 0x440/0x441 to
    // 0x450/0x451 without changing anything about PlayerData itself
    // (confirmed unchanged, still exactly 0x300 bytes). The old
    // 0x440/0x441 offsets used for bAddHud/bLoadSaved were landing
    // directly on top of these two new bools instead, while the buffer
    // itself (sized for the OLD, smaller struct) was too small to even
    // hold AddSpawnRequest's real trailing params at their now-correct
    // location — a very strong candidate for the SEH fault chased across
    // this whole feature's build-out. Left zeroed/untouched below
    // (false/false/0) — sane defaults for a request that hasn't started
    // any persistence-load process yet, matching every other "fresh
    // request" field already left at the buffer's own zero-init.
    uintptr_t bPersistenceLoadStarted  = 0x440; // bool — left false
    uintptr_t bPersistenceLoadComplete = 0x441; // bool — left false
    uintptr_t PersistenceLoadRequestId = 0x448; // int64 — left 0

    // Parameter block of TIPlayerController::RequestRespawn (offsets.ini [RequestRespawn]).
    uintptr_t RR_PlayerSteamID = 0x00;
    uintptr_t RR_Class         = 0x10;
    uintptr_t RR_bAddHud       = 0x18;
    uintptr_t RR_bLoadSaved    = 0x19;
    uintptr_t RR_Location      = 0x20;
    uintptr_t RR_bKeepLocation = 0x38;
    uintptr_t RR_CustomizerData = 0x40;
    uintptr_t RR_ZoneName      = 0x108;
    uintptr_t RR_ParamsSize    = 0x118;

    uintptr_t kTISpawnDataSize   = 0x450; // PlayerData(0x140) + FTIPlayerData(0x300) + the 3 new persistence-tracking fields above
    uintptr_t bAddHud         = 0x450; // AddSpawnRequest's own 2nd param, right after SpawnData — shifted from 0x440 by the update above
    uintptr_t bLoadSaved      = 0x451; // AddSpawnRequest's own 3rd param — shifted from 0x441
    uintptr_t kAddSpawnRequestParamsSize = 0x452;

    // TryToRespawn's own params
    uintptr_t respawn_Controller    = 0x00; // UObject*
    uintptr_t respawn_PlayerSteamID = 0x08; // FString
    uintptr_t kTryToRespawnParamsSize  = 0x18; // FString is 0x10, +0x08 controller ptr

    // TICharacterBase::SetHealth's own params
    uintptr_t health_NewHealth = 0x00; // float
    constexpr size_t kSetHealthParamsSize = 0x04;
}

// UE5 FString on-the-wire layout — same 16-byte shape as mod_camerapositionmath.cpp's
// local UE_FString, redefined here per this project's convention of each
// file keeping its own minimal local copy rather than sharing one header.
struct UE_FString { wchar_t* Data; int32_t Num; int32_t Max; };
struct UE_FName   { int32_t Idx; int32_t Number; };

// ── WriteFStringW ────────────────────────────────────────────────────────────
// Heap-allocates (via `new`, DELIBERATELY never freed — see mod_dino_apply.h
// a wide-char copy of `value` including its null terminator, and
// writes an FString header pointing at it at `dest`. Safe to call with an
// empty string (writes a valid, empty FString: Data=nullptr, Num=0, Max=0 —
// matches how a zero-initialized buffer already represents "empty").
void WriteFStringW(uint8_t* dest, const std::wstring& value)
{
    UE_FString* out = reinterpret_cast<UE_FString*>(dest);
    if (value.empty()) {
        out->Data = nullptr;
        out->Num  = 0;
        out->Max  = 0;
        return;
    }
    int32_t count = (int32_t)value.size() + 1; // +1 for null terminator, matches Num's documented meaning
    wchar_t* buf = new wchar_t[count];
    std::memcpy(buf, value.c_str(), (size_t)count * sizeof(wchar_t));
    out->Data = buf;
    out->Num  = count;
    out->Max  = count;
}

void WriteFStringA(uint8_t* dest, const std::string& value)
{
    std::wstring w(value.begin(), value.end()); // ASCII-only fields (SteamId, classPath) — matches mem::readFStringA's own narrowing assumption in reverse
    WriteFStringW(dest, w);
}

// ── WriteFNameField ──────────────────────────────────────────────────────────
// See mod_dino_apply.h. A cache miss leaves the slot as index 0
// ("None") and logs — this is a silent-but-logged partial-restore
// degradation (that ONE mutation slot reverts to unset), never a crash,
// and never a fabricated/guessed index.
void WriteFNameField(uint8_t* dest, const std::string& name, const char* fieldLabelForLog)
{
    UE_FName* out = reinterpret_cast<UE_FName*>(dest);
    out->Idx = 0;
    out->Number = 0;
    if (name.empty()) return; // "None" is a legitimate value for most slots most of the time

    int32_t compIdx = 0, number = 0;
    if (!ETUM::dino_restore::LookupCachedFName(name, compIdx, number)) {
        LOG_WARN("[DinoApply] FName cache miss for \"%s\" (field=%s) — this session has "
            "never seen this name decoded read-side, leaving it \"None\" on the restored "
            "dino rather than guessing an index.", name.c_str(), fieldLabelForLog);
        return;
    }
    out->Idx = compIdx;
    out->Number = number;
}

void WriteLinearColor(uint8_t* dest, const ETUM::dino_restore::LinearColorSnap& c)
{
    std::memcpy(dest + 0x00, &c.r, 4);
    std::memcpy(dest + 0x04, &c.g, 4);
    std::memcpy(dest + 0x08, &c.b, 4);
    std::memcpy(dest + 0x0C, &c.a, 4);
}

// Mirrors mod_dino_restore.cpp's readCustomizer, reversed. `base` is the
// CustomizerDataBase struct's OWN base (off::cust::* offsets are relative
// to it) — called with two different bases by BuildSpawnDataParamsBuffer
// (TISpawnData.CustomizerData and PlayerData.CustomizedData), since the
// storage-module reference confirms both should carry the identical data.
//
// Bytes 0x0-0x7 are NOT padding — FCustomizerDataBase inherits Epic's own
// FTableRowBase (confirmed via Shared-Solution-main's real
// FCustomizerDataBase.hpp), which declares virtual methods, so every
// instance needs a real vtable pointer there. Written from
// ETUM::dino_restore::GetCachedCustomizerVtable (captured from a live
// instance the first time one was read this session) — see that
// function's own comment for the full rationale. Returns false (caller
// must refuse the whole restore, NOT proceed with a null vtable) if
// nothing has been captured yet this session.
bool WriteCustomizer(uint8_t* base, const ETUM::dino_restore::CustomizerSnapshot& c)
{
    uintptr_t vtbl = 0;
    if (!ETUM::dino_restore::GetCachedCustomizerVtable(vtbl)) return false;
    *reinterpret_cast<uintptr_t*>(base + 0x00) = vtbl;

    *reinterpret_cast<bool*>(base + off::cust::bIsFemale) = c.isFemale;
    std::memcpy(base + off::cust::SkinVariation, &c.skinVariation, 4);
    std::memcpy(base + off::cust::PatternIndex, &c.patternIndex, 4);
    std::memcpy(base + off::cust::ThemeIndex, &c.themeIndex, 4);
    WriteLinearColor(base + off::cust::MaleDisplayColor, c.maleDisplayColor);
    WriteLinearColor(base + off::cust::MarkingsColor, c.markingsColor);
    WriteLinearColor(base + off::cust::BodyColor, c.bodyColor);
    WriteLinearColor(base + off::cust::FlankColor, c.flankColor);
    WriteLinearColor(base + off::cust::UnderbellyColor, c.underbellyColor);
    WriteLinearColor(base + off::cust::TeethColor, c.teethColor);
    WriteLinearColor(base + off::cust::MouthColor, c.mouthColor);
    WriteLinearColor(base + off::cust::ClawsColor, c.clawsColor);
    WriteLinearColor(base + off::cust::Detail1Color, c.detail1Color);
    WriteLinearColor(base + off::cust::EyesColor, c.eyesColor);
    WriteFStringA(base + off::cust::SkinCode, c.skinCode);
    return true;
}

void WriteNutrients(uint8_t* base, const ETUM::dino_restore::NutrientsSnapshot& n)
{
    std::memcpy(base + off::nutr::CarbValue, &n.carbValue, 4);
    std::memcpy(base + off::nutr::ProteinValue, &n.proteinValue, 4);
    std::memcpy(base + off::nutr::LipidValue, &n.lipidValue, 4);
    *reinterpret_cast<uint8_t*>(base + off::nutr::LastNutrientEaten) = n.lastNutrientEaten;
    *reinterpret_cast<bool*>(base + off::nutr::bMalnutrition) = n.malnutrition;
    std::memcpy(base + off::nutr::BonesValue, &n.bonesValue, 4);
    std::memcpy(base + off::nutr::CannibalValue, &n.cannibalValue, 4);
    std::memcpy(base + off::nutr::MagyValue, &n.magyValue, 4);
    std::memcpy(base + off::nutr::RottenFleshValue, &n.rottenFleshValue, 4);
    std::memcpy(base + off::nutr::MushroomsValue, &n.mushroomsValue, 4);
}

void WriteNegativeEffects(uint8_t* base, const ETUM::dino_restore::NegativeEffectsSnapshot& e)
{
    *reinterpret_cast<bool*>(base + off::neg::bSlovenly) = e.slovenly;
    *reinterpret_cast<bool*>(base + off::neg::bFluidDeficient) = e.fluidDeficient;
    *reinterpret_cast<bool*>(base + off::neg::bHasCataracts) = e.hasCataracts;
    *reinterpret_cast<bool*>(base + off::neg::bGlassBones) = e.glassBones;
    *reinterpret_cast<bool*>(base + off::neg::bIsSickState) = e.isSickState;
    *reinterpret_cast<bool*>(base + off::neg::bIsHeadFractured) = e.isHeadFractured;
    *reinterpret_cast<bool*>(base + off::neg::bIsBodyFractured) = e.isBodyFractured;
    *reinterpret_cast<bool*>(base + off::neg::bIsLegsFractured) = e.isLegsFractured;
}

void WriteMutations(uint8_t* base, const ETUM::dino_restore::MutationsSnapshot& m)
{
    WriteFNameField(base + off::mut::MutationSlot1, m.slot1, "MutationSlot1");
    WriteFNameField(base + off::mut::MutationSlot2, m.slot2, "MutationSlot2");
    WriteFNameField(base + off::mut::MutationSlot3, m.slot3, "MutationSlot3");
    WriteFNameField(base + off::mut::MutationSlot4, m.slot4, "MutationSlot4");
    WriteFNameField(base + off::mut::ParentMutationSlot1, m.parentSlot1, "ParentMutationSlot1");
    WriteFNameField(base + off::mut::ParentMutationSlot2, m.parentSlot2, "ParentMutationSlot2");
    WriteFNameField(base + off::mut::ParentMutationSlot3, m.parentSlot3, "ParentMutationSlot3");
    WriteFNameField(base + off::mut::ParentMutationSlot4, m.parentSlot4, "ParentMutationSlot4");
    WriteFNameField(base + off::mut::ElderMutationSlot1A, m.elderSlot1A, "ElderMutationSlot1A");
    WriteFNameField(base + off::mut::ElderMutationSlot2A, m.elderSlot2A, "ElderMutationSlot2A");
    WriteFNameField(base + off::mut::ElderMutationSlot3A, m.elderSlot3A, "ElderMutationSlot3A");
    WriteFNameField(base + off::mut::ElderMutationSlot4A, m.elderSlot4A, "ElderMutationSlot4A");
    WriteFNameField(base + off::mut::ElderMutationSlot1B, m.elderSlot1B, "ElderMutationSlot1B");
    WriteFNameField(base + off::mut::ElderMutationSlot2B, m.elderSlot2B, "ElderMutationSlot2B");
    WriteFNameField(base + off::mut::ElderMutationSlot3B, m.elderSlot3B, "ElderMutationSlot3B");
    WriteFNameField(base + off::mut::ElderMutationSlot4B, m.elderSlot4B, "ElderMutationSlot4B");
    std::memcpy(base + off::mut::PhotosyntheticTissueStatAdder, &m.photosyntheticTissueStatAdder, 4);
    std::memcpy(base + off::mut::PhotosynthesisStatAdder, &m.photosynthesisStatAdder, 4);
    std::memcpy(base + off::mut::NocturnalStatAdder, &m.nocturnalStatAdder, 4);
    std::memcpy(base + off::mut::FeatherweightTimeReducer, &m.featherweightTimeReducer, 4);
    std::memcpy(base + off::mut::HydrodynamicSwimSpeedAdder, &m.hydrodynamicSwimSpeedAdder, 4);
    std::memcpy(base + off::mut::CanPitOrgan, &m.canPitOrgan, 4);
    std::memcpy(base + off::mut::WaderMultiplier, &m.waderMultiplier, 4);
    *reinterpret_cast<bool*>(base + off::mut::bCanDeciferHumanWriting) = m.canDeciferHumanWriting;
}

// unlockRequiredMutations is a TArray<FName> — same 16-byte TArray header
// layout as mem::TArrayHeader (Data ptr @0x00, Num @0x08, Max @0x0C), heap
// element buffer allocated here.
void WriteMutationRequirements(uint8_t* base, const ETUM::dino_restore::MutationRequirementsSnapshot& r)
{
    size_t n = r.unlockRequiredMutations.size();
    if (n == 0) {
        std::memset(base + off::mutreq::UnlockRequiredMutations, 0, 16);
    } else {
        UE_FName* elems = new UE_FName[n];
        for (size_t i = 0; i < n; ++i) {
            int32_t compIdx = 0, number = 0;
            if (ETUM::dino_restore::LookupCachedFName(r.unlockRequiredMutations[i], compIdx, number)) {
                elems[i] = { compIdx, number };
            } else {
                elems[i] = { 0, 0 };
                LOG_WARN("[DinoApply] FName cache miss for \"%s\" (field=UnlockRequiredMutations[%zu]) "
                    "— left as \"None\".", r.unlockRequiredMutations[i].c_str(), i);
            }
        }
        uintptr_t dest = reinterpret_cast<uintptr_t>(base + off::mutreq::UnlockRequiredMutations);
        *reinterpret_cast<UE_FName**>(dest) = elems;
        *reinterpret_cast<int32_t*>(dest + 0x08) = (int32_t)n;
        *reinterpret_cast<int32_t*>(dest + 0x0C) = (int32_t)n;
    }
    std::memcpy(base + off::mutreq::FractureMovementTime, &r.fractureMovementTime, 4);
}

void WriteSkinEffects(uint8_t* base, const ETUM::dino_restore::SkinEffectsSnapshot& s)
{
    std::memcpy(base + off::skinfx::WetAmount, &s.wetAmount, 4);
    std::memcpy(base + off::skinfx::DuckweedAmount, &s.duckweedAmount, 4);
    std::memcpy(base + off::skinfx::DryDuckweedAmount, &s.dryDuckweedAmount, 4);
    std::memcpy(base + off::skinfx::MudAmount, &s.mudAmount, 4);
    std::memcpy(base + off::skinfx::DryMudAmount, &s.dryMudAmount, 4);
    std::memcpy(base + off::skinfx::BloodAmount, &s.bloodAmount, 4);
    std::memcpy(base + off::skinfx::DryBloodAmount, &s.dryBloodAmount, 4);
    std::memcpy(base + off::skinfx::DirtAmount, &s.dirtAmount, 4);
    std::memcpy(base + off::skinfx::DustAmount, &s.dustAmount, 4);
    std::memcpy(base + off::skinfx::VomitAmount, &s.vomitAmount, 4);
}

void WriteEligiblePrime(uint8_t* base, const ETUM::dino_restore::EligiblePrimeSnapshot& p)
{
    bool vals[11] = { p.cond1, p.cond2, p.cond3, p.cond4, p.cond5, p.cond6,
                       p.cond7, p.cond8, p.cond9, p.cond10, p.isEligiblePrime };
    for (int i = 0; i < 11; ++i)
        *reinterpret_cast<bool*>(base + (uintptr_t)i) = vals[i];
}

// bleedingDamages / bleedingTimers — TArray<float>, same header shape.
void WriteFloatArray(uint8_t* dest, const std::vector<float>& values)
{
    size_t n = values.size();
    if (n == 0) {
        std::memset(dest, 0, 16);
        return;
    }
    float* elems = new float[n];
    std::memcpy(elems, values.data(), n * sizeof(float));
    uintptr_t d = reinterpret_cast<uintptr_t>(dest);
    *reinterpret_cast<float**>(d) = elems;
    *reinterpret_cast<int32_t*>(d + 0x08) = (int32_t)n;
    *reinterpret_cast<int32_t*>(d + 0x0C) = (int32_t)n;
}

// ancestors — TArray<int32>.
void WriteIntArray(uint8_t* dest, const std::vector<int32_t>& values)
{
    size_t n = values.size();
    if (n == 0) {
        std::memset(dest, 0, 16);
        return;
    }
    int32_t* elems = new int32_t[n];
    std::memcpy(elems, values.data(), n * sizeof(int32_t));
    uintptr_t d = reinterpret_cast<uintptr_t>(dest);
    *reinterpret_cast<int32_t**>(d) = elems;
    *reinterpret_cast<int32_t*>(d + 0x08) = (int32_t)n;
    *reinterpret_cast<int32_t*>(d + 0x0C) = (int32_t)n;
}

// ── BuildPlayerDataBlock ─────────────────────────────────────────────────────
// Mirrors mod_dino_restore.cpp's ParseFullSnapshot, reversed. `base` is
// PlayerData's own base within the outer SpawnData buffer (spawn::PlayerData
// offset from BuildSpawnDataParamsBuffer). Eggs/PersistentInventoryData are
// excluded here too, same as the read side (mod_dino_restore.h's own note).
// Returns false (caller must refuse the whole restore) if WriteCustomizer
// couldn't get a real vtable pointer — see that function's own comment.
//
// SUPERSEDED, kept for reference/fallback only — RestoreDinoFromSnapshot now
// calls BuildPlayerDataViaStringToPlayerData below instead (the "sidestep
// hand-rolled construction" pivot — see that function's own comment and
// mod_dino_restore.h). This hand-rolled path is the one the
// cross-CRT-heap-mismatch theory implicates as the likely SEH-fault cause,
// so it should NOT be reintroduced as the active path without new evidence
// the pivot itself didn't fix things (see handoff doc's "Immediate next
// steps").
bool BuildPlayerDataBlock(uint8_t* base, const DinoFullSnapshot& snap)
{
    std::memcpy(base + off::Key, &snap.key, 4);
    WriteFStringA(base + off::SteamId, snap.steamId);
    std::memcpy(base + off::ID, &snap.id, 4);
    std::memcpy(base + off::MateId, &snap.mateId, 4);
    WriteFStringA(base + off::MateName, snap.mateName);
    WriteFStringA(base + off::Class, snap.classPath);
    WriteIntArray(base + off::Ancestors, snap.ancestors);
    if (!WriteCustomizer(base + off::CustomizedData, snap.customizer)) return false;

    // Location — FVector, double-precision (UE5 fork), matches the read side.
    double locX = snap.locX, locY = snap.locY, locZ = snap.locZ;
    std::memcpy(base + off::Location + 0x00, &locX, 8);
    std::memcpy(base + off::Location + 0x08, &locY, 8);
    std::memcpy(base + off::Location + 0x10, &locZ, 8);

    std::memcpy(base + off::Yaw, &snap.yaw, 4);
    std::memcpy(base + off::Growth, &snap.growth, 4);
    std::memcpy(base + off::Health, &snap.health, 4);
    std::memcpy(base + off::Stamina, &snap.stamina, 4);
    std::memcpy(base + off::Hunger, &snap.hunger, 4);
    std::memcpy(base + off::Thirst, &snap.thirst, 4);
    std::memcpy(base + off::Oxygen, &snap.oxygen, 4);
    std::memcpy(base + off::Blood, &snap.blood, 4);
    std::memcpy(base + off::LockedDamage, &snap.lockedDamage, 4);
    std::memcpy(base + off::MaxStamina, &snap.maxStamina, 4);
    std::memcpy(base + off::MaxHunger, &snap.maxHunger, 4);
    std::memcpy(base + off::MaxThirst, &snap.maxThirst, 4);
    std::memcpy(base + off::GroupId, &snap.groupId, 4);
    std::memcpy(base + off::MouthGore, &snap.mouthGore, 4);
    WriteFloatArray(base + off::BleedingDamages, snap.bleedingDamages);
    WriteFloatArray(base + off::BleedingTimers, snap.bleedingTimers);
    std::memcpy(base + off::VomitDuration, &snap.vomitDuration, 4);

    WriteNutrients(base + off::SavedNutrientsStruct, snap.nutrients);

    std::memcpy(base + off::HeadFracturedHealth, &snap.headFracturedHealth, 4);
    std::memcpy(base + off::BodyFracturedHealth, &snap.bodyFracturedHealth, 4);
    std::memcpy(base + off::LegsFracturedHealth, &snap.legsFracturedHealth, 4);
    std::memcpy(base + off::DietMeter, &snap.dietMeter, 4);
    std::memcpy(base + off::Special1, &snap.special1, 4);
    std::memcpy(base + off::HallucinationMeter, &snap.hallucinationMeter, 4);

    WriteNegativeEffects(base + off::NegativeEffects, snap.negativeEffects);
    WriteMutations(base + off::Mutations, snap.mutations);
    WriteMutationRequirements(base + off::MutationRequirements, snap.mutationRequirements);

    std::memcpy(base + off::MutationProlificReproductionChild, &snap.mutationProlificReproductionChild, 4);
    WriteSkinEffects(base + off::SavedSkinEffects, snap.skinEffects);

    std::memcpy(base + off::WetDirection, &snap.wetDirection, 4);
    *reinterpret_cast<bool*>(base + off::bIsSheltered) = snap.isSheltered;
    *reinterpret_cast<bool*>(base + off::bCanUseSpawnCode) = snap.canUseSpawnCode;
    std::memcpy(base + off::SpawnCodeTimesUsed, &snap.spawnCodeTimesUsed, 4);
    std::memcpy(base + off::ElderReplicationStacksAmount, &snap.elderReplicationStacksAmount, 4);

    WriteEligiblePrime(base + off::EligiblePrimeData, snap.eligiblePrime);
    return true;
}

typedef void(__fastcall* ProcessEventFn)(void*, void*, void*);

// Separated to avoid C2712: __try cannot be used in functions with C++ objects.
__declspec(noinline) bool CallProcessEvent_SEH(ProcessEventFn pe, void* obj, void* func, void* params)
{
    __try {
        pe(obj, func, params);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ── CallRequestRespawn ───────────────────────────────────────────────────────
// Calls ATIPlayerController::
// RequestRespawn(PlayerSteamID, Class, bAddHud, bLoadSaved, Location,
// bKeepLocation, FCustomizerDataBase CustomizerData, ZoneName) -> void via
// ProcessEvent, with `controllerPtr` itself as the object (this is an
// INSTANCE method on the target player's own PlayerController, not a static
// SaveManager function — no CDO lookup needed, unlike everything else this
// project calls into UTISaveManager for).
//
// Evidence trail: a NORMAL player respawn's own console log shows
// "RequestRespawn queued for <steamid>: class=... loadSaved=... keepLocation=
// ... zone=... location=..." immediately followed by "AddSpawnRequest for
// <steamid>: ..." with no other call visible in between — strongly
// suggesting RequestRespawn internally constructs and calls AddSpawnRequest
// itself. Direct testing of TryToRespawn (a DIFFERENT, simpler function on
// GameMode, not PlayerController) showed it only pops the client's
// species-selection UI and does not spawn anything — ruling out the
// "TryToRespawn already does this" half of the original theory, but not the
// underlying idea that SOME front-door function needs to run before
// AddSpawnRequest for a controllable dino to actually result (a direct,
// isolated AddSpawnRequest call soft-locked the test player: old dino
// destroyed, HUD still showed alive, no movement/actions possible).
//
// Params-buffer ABI here is INFERRED, not confirmed — and unlike every
// other new ABI assumption in this investigation (BuildPlayerDataViaString
// ToPlayerData, FetchRealPlayerKey/LoadPlayer — both abandoned or validated
// via a return-value read-back), this function returns void, so there is no
// return value to read back and cross-check the layout against. This is a
// genuinely higher-risk call than anything else in this file. Layout
// follows UE's standard Parms-struct packing (each field at its own natural
// alignment, in declaration order):
//   0x00  PlayerSteamID   FString              (16 bytes, align 8)
//   0x10  Class           TSubclassOf<...>     (8 bytes — ABI-compatible
//                                                with a plain UClass*)
//   0x18  bAddHud         bool                 (1 byte)
//   0x19  bLoadSaved      bool                 (1 byte)
//   0x20  Location        FVector              (24 bytes — 3x double in
//                                                modern UE5 LWC builds;
//                                                padded up from 0x1A to the
//                                                next 8-byte boundary)
//   0x38  bKeepLocation   bool                 (1 byte)
//   0x40  CustomizerData  FCustomizerDataBase   (0xC8 bytes; padded up from
//                                                0x39 to the next 8-byte
//                                                boundary)
//   0x108 ZoneName        FText                (16 bytes)
//   0x118 (total params size)
//
// CustomizerData and ZoneName are left ENTIRELY ZEROED (not hand-built via
// WriteCustomizer, not copied from anywhere) — deliberately, for this first
// isolated test: an all-zero FCustomizerDataBase has a well-formed, empty
// (null Data/0 Num/0 Max) SkinCode FString, avoiding any of the
// aliasing/double-free concerns raised earlier about sharing heap-backed
// FString data between two locations. Location is also (0,0,0) with
// bKeepLocation=false — matching what a NORMAL, confirmed-working default
// spawn's own log shows ("location=X=0.000 Y=0.000 Z=0.000"), i.e.
// deliberately letting the engine pick its own valid, safe spawn point
// rather than risk supplying a location its internal validation doesn't
// expect for this call shape. bLoadSaved=false — this call is testing
// whether a BASIC, engine-constructed dino spawns and is controllable at
// all; restoring this project's own captured snapshot data would happen
// via a SEPARATE, later, post-spawn live-field-write pass, not by asking
// RequestRespawn to load anything itself.
//
// Returns false (outError set) if the UFunction/target class isn't
// resolved, or on an SEH fault calling RequestRespawn itself. A `true`
// return means the call completed without faulting — it does NOT by
// itself confirm a dino actually spawned or that the player can control
// it; that has to be checked in-game.
//
// NOT CURRENTLY CALLED from the active restore flow (see the "RequestRespawn
// call REMOVED" comment in RestoreDinoFromSnapshot below for why) — kept
// defined, working, and confirmed-fixed rather than deleted, since it may be
// useful again if the ZoneName/CustomizerVtable fix applied directly to
// AddSpawnRequest doesn't turn out to be sufficient on its own.
bool CallRequestRespawn(ProcessEventFn pe, uintptr_t controllerPtr, const std::wstring& steamId64,
    const std::string& classPathFull, std::string& outError)
{
    if (!g_scanResults.requestRespawnFuncObj) {
        outError = "RequestRespawn UFunction not resolved this session";
        return false;
    }

    // Extract the short/leaf class name (e.g. "BP_Pteranodon_C" from
    // "/Game/.../BP_Pteranodon.BP_Pteranodon_C") — FindObjectByShortName
    // matches a UObject's own bare FName, not a full path.
    std::string shortName = classPathFull;
    size_t dotPos = shortName.find_last_of('.');
    if (dotPos != std::string::npos) shortName = shortName.substr(dotPos + 1);

    uintptr_t classObj = ETUM::OffsetScanner::FindObjectByShortName(
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)), shortName);
    if (!classObj) {
        outError = "could not resolve UClass for species \"" + shortName + "\" via FindObjectByShortName";
        return false;
    }
    LOG_DIAG("[DinoApply] RequestRespawn: resolved class \"%s\" -> UClass obj=0x%llX",
        shortName.c_str(), (unsigned long long)classObj);

    const size_t kParamsBufSize = (size_t)spawn::RR_ParamsSize;
    std::vector<uint8_t> buf(kParamsBufSize, 0);
    WriteFStringW(buf.data() + spawn::RR_PlayerSteamID, steamId64);
    *reinterpret_cast<uintptr_t*>(buf.data() + spawn::RR_Class) = classObj;
    *reinterpret_cast<bool*>(buf.data() + spawn::RR_bAddHud) = true;
    *reinterpret_cast<bool*>(buf.data() + spawn::RR_bLoadSaved) = false;   // see the function comment — see function comment
    // Location (0x20, FVector) left zeroed — (0,0,0), matching a normal
    // default spawn's own log; bKeepLocation (0x38) left false (already 0).

    // [Real ground truth — not zeroed] CustomizerData's vtable pointer (0x40,
    // first 8 bytes of the 0xC8-byte struct) and ZoneName (0x108, the full
    // 16-byte FText) are now filled from g_capturedCustomizerVtableRva/
    // g_capturedZoneNameObjectPtr (mod_hooks.h) — real pointers observed
    // directly from a genuine, successful RequestRespawn/AddSpawnRequest
    // call. NOTE: the two are reconstructed DIFFERENTLY — vtable is
    // imageBase + a persisted RVA (genuinely image-relative); ZoneName's
    // Object pointer is copied directly as a raw, session-local absolute
    // pointer — it's a per-process heap address, not image-relative, so
    // imageBase math on it would silently reconstruct a bogus pointer (see
    // g_capturedZoneNameObjectPtr's own declaration comment in mod_hooks.h
    // for the real observation that disproved the original RVA assumption).
    // ZoneName's trailing 8 bytes (the reference-controller half of the
    // FText) are written as 0, matching every real observation so far — the
    // static "empty text" singleton these pointers refer to is presumably
    // immortal/unrefcounted. See those globals' own declaration comments
    // for the full rationale (both are suspected null-pointer crash causes
    // in the all-zero version tried previously — a null FText Object
    // pointer, and a null FCustomizerDataBase vtable pointer, both
    // dereferenced during the native thunk's own argument-extraction/
    // copy-construction step, before RequestRespawn's own body ever runs).
    //
    // The REST of CustomizerData (bIsFemale, SkinVariation, all 10 colors,
    // SkinCode) stays zeroed — those are plain POD/FString fields, already
    // established elsewhere in this project (SerializeSnapshotToSaveString's
    // own comments) as safe to leave at zero/empty; only the vtable pointer
    // itself was the suspected hazard.
    //
    // Falls back to leaving EITHER region zeroed independently (with a clear
    // warning) if that field's own capture isn't ready yet — see
    // LoadCapturedSpawnRvas (mod_hooks.cpp, vtable half) and
    // SeedZoneNameObjectPtr (mod_hooks.cpp, ZoneName half, called from
    // mod_main.cpp at startup via Conv_StringToText) for how each half
    // normally gets populated before any hook even needs to fire.
    uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (g_capturedCustomizerVtableValid) {
        uintptr_t customizerVtablePtr = imageBase + g_capturedCustomizerVtableRva;
        std::memcpy(buf.data() + spawn::RR_CustomizerData, &customizerVtablePtr, 8);
    } else {
        LOG_WARN("[DinoApply] CustomizerData vtable not yet captured this session (no disk cache, "
                 "no live spawn observed yet) — leaving buf+0x40 zeroed; this is the pre-fix, "
                 "previously-crashing state for this one field");
    }
    if (g_capturedZoneNameValid) {
        uintptr_t zoneNameObjectPtr = static_cast<uintptr_t>(g_capturedZoneNameObjectPtr);
        std::memcpy(buf.data() + spawn::RR_ZoneName, &zoneNameObjectPtr, 8);
        uint64_t zero = 0;
        std::memcpy(buf.data() + spawn::RR_ZoneName + 8, &zero, 8); // ZoneName's reference-controller half — always null
    } else {
        LOG_WARN("[DinoApply] ZoneName not yet captured this session (Conv_StringToText startup "
                 "seed must have failed — see SeedZoneNameObjectPtr's own warning log) — leaving "
                 "buf+0x108 zeroed; this is the pre-fix, previously-crashing state for this one field");
    }

    LOG_DIAG("[DinoApply] about to call RequestRespawn: controllerPtr=0x%llX steamId=%ls class=\"%s\" "
        "bAddHud=true bLoadSaved=false location=(0,0,0) bKeepLocation=false "
        "customizerVtable=%s (valid=%d) zoneName=%s (valid=%d) — see LoadCapturedSpawnRvas "
        "(vtable, disk+live) / SeedZoneNameObjectPtrFromEngine (zoneName, startup) / "
        "HookedRequestRespawn+HookedAddSpawnRequest (both, live)",
        (unsigned long long)controllerPtr, steamId64.c_str(), shortName.c_str(),
        g_capturedCustomizerVtableValid ? "REAL(captured)" : "zeroed(no capture yet)",
        (int)g_capturedCustomizerVtableValid,
        g_capturedZoneNameValid ? "REAL(captured)" : "zeroed(no capture yet)",
        (int)g_capturedZoneNameValid);

    if (!CallProcessEvent_SEH(pe, reinterpret_cast<void*>(controllerPtr),
            reinterpret_cast<void*>(g_scanResults.requestRespawnFuncObj), buf.data())) {
        outError = "SEH fault calling RequestRespawn";
        return false;
    }

    LOG_DIAG("[DinoApply] RequestRespawn returned OK (no fault) — this does NOT by itself confirm a "
        "dino actually spawned or is controllable; check in-game and the console log for "
        "'RequestRespawn queued'/'AddSpawnRequest' lines firing on their own.");
    return true;
}


// Every observed "Save file is corrupt... NewKey=0.000000" warning has fired
// specifically when this project's own restore path supplies Key=0. Per the
// log evidence, a join/respawn is expected to supply a NEW key, distinct from
// whatever CurrentKey/BackupKey the engine already has on file for that
// player (see e.g. "CurrentKey=19570.000000 BackupKey=4779.000000" — two
// DIFFERENT nonzero values already, so "NewKey" is a third, presumably fresh
// one). There is no known UFunction or field that hands us the exact new key
// the engine would generate itself for a real join. An earlier version here called
// UTISaveManager::LoadPlayer to fetch the player's CURRENT save key and used
// that. Abandoned after direct testing: (1) LoadPlayer itself triggers the
// engine's own save-corruption check as a side effect, so calling it before
// AddSpawnRequest doubled the "Save file is corrupt" log line without fixing
// anything — NewKey still read 0 either way; (2) more fundamentally,
// LoadPlayer's Key is the CURRENT on-file key, not a NEW one, so reusing it
// was never going to be the right value regardless of the ABI question.
// Using a field's returned value "as if" its meaning were confirmed, without
// actually confirming that first, was the real mistake there — not the ABI
// offset.
//
// This generates a plausible random int32 instead: observed real key values
// (4094, 4177, 4779, 12635, 19570) are all positive and in the low
// thousands-to-tens-of-thousands range, so the generated range here matches
// that order of magnitude rather than spanning the full int32 range — no
// evidence this range matters to the engine's own check, but staying inside
// the shape of values actually observed on this build is a cheap, free
// precaution against some unconfirmed range validation. Never returns 0
// (the one value already confirmed to fail). This is a genuine experiment,
// not a confirmed fix — the log's own NewKey= value on the next test run is
// the way to tell whether the generated key was actually used, and whether
// supplying ANY nonzero key changes the crash at all.
int32_t GenerateSpawnKey()
{
    static std::mt19937 rng(static_cast<unsigned int>(GetTickCount64()) ^ 0x9E3779B9u);
    std::uniform_int_distribution<int32_t> dist(1, 999999);
    return dist(rng);
}


// Currently being pursued: sidestep hand-rolled FTIPlayerData construction
// entirely — see mod_dino_restore.h and the handoff doc's
// "Currently being pursued" section for the full cross-CRT-heap rationale.
// Builds `dest`'s 0x300-byte PlayerData block by asking the ENGINE to
// construct it, instead of BuildPlayerDataBlock's hand-rolled per-field
// writes below: serialize `snap` into the engine's own save-string JSON
// schema (dino_restore::SerializeSnapshotToSaveString), call
// UTISaveManager::StringToPlayerData via ProcessEvent on the same CDO
// GetCharacterData/PlayerDataToString already use, then memcpy the
// returned 0x300-byte FTIPlayerData straight into `dest`.
//
// Params-buffer ABI here (FString param at offset 0x00, return value
// starting at offset 0x10) is not a new guess — it's the same layout
// mod_dino_restore.cpp's CallAndCaptureNow already confirmed working for
// the sibling PlayerDataToString call (see its [SaveStringInvestigation]
// block: FString return value read from buf+0x300 when the FTIPlayerData
// PARAM occupied buf+0x00..0x2FF; here the FString is the 16-byte PARAM
// at buf+0x00, so the FTIPlayerData RETURN value lands at buf+0x10 —
// same "return value starts right after the params" convention
// GetCharacterData(characterPtr@0x00, bForceSafe@0x08, return@0x10) also
// follows).
//
// Same deliberate-leak posture as BuildPlayerDataBlock/WriteFStringW
// elsewhere in this file — the save-string
// FString's own heap-backed char data, and every heap-backed field inside
// the returned FTIPlayerData, are never freed. Unlike BuildPlayerDataBlock,
// there's no per-field control over any of this anymore — it's opaque,
// engine-owned memory now, which is the entire point of this pivot (real
// allocator, real vtables, zero hand-rolled construction for the largest,
// most complex part of the buffer).
//
// Returns false (outError set) if saveManagerCDO/stringToPlayerDataFuncObj
// weren't resolved this session, or on an SEH fault calling
// StringToPlayerData itself. Does NOT independently validate the returned
// struct's contents — a silently-garbage-but-non-crashing engine-side JSON
// parse would not be caught here.
bool BuildPlayerDataViaStringToPlayerData(ProcessEventFn pe, uint8_t* dest,
    const DinoFullSnapshot& snap, std::string& outError)
{
    if (!g_scanResults.saveManagerCDO || !g_scanResults.stringToPlayerDataFuncObj) {
        outError = "StringToPlayerData UFunction and/or SaveManager CDO not resolved this session";
        return false;
    }

    std::string saveString = ETUM::dino_restore::SerializeSnapshotToSaveString(snap);

    // [0x00..0x0F] FString param (Data ptr/Num/Max — 16 bytes, matches
    // UE_FString's own layout), [0x10..0x30F] return value (FTIPlayerData,
    // 0x300 bytes) — see the params-buffer ABI note above.
    const size_t kParamsBufSize = (size_t)(ETUM::dino_restore::fn::StringToPlayerData_ReturnValue + ETUM::dino_restore::off::StructSize);
    std::vector<uint8_t> buf(kParamsBufSize, 0);
    // Heap-allocated wide copy of the save string, deliberately leaked —
    // matches WriteFStringW's own convention; needs to outlive the
    // ProcessEvent call and we have no more certainty this processes
    // synchronously than any other call in this file.
    WriteFStringW(buf.data() + ETUM::dino_restore::fn::StringToPlayerData_String, std::wstring(saveString.begin(), saveString.end()));

    if (!CallProcessEvent_SEH(pe, reinterpret_cast<void*>(g_scanResults.saveManagerCDO),
            reinterpret_cast<void*>(g_scanResults.stringToPlayerDataFuncObj), buf.data())) {
        outError = "SEH fault calling StringToPlayerData";
        return false;
    }

    // Copies the return value's raw bytes (scalars + pointers into the
    // engine's own heap-backed sub-allocations) out of `buf` before it goes
    // out of scope — `buf` itself only owns the outer 0x310-byte region;
    // whatever the copied pointers point to lives elsewhere and is
    // unaffected by `buf`'s destruction. Same principle as
    // CallAndCaptureNow's own resultBase read, just via memcpy instead of
    // per-field parsing since we want the engine's exact bytes verbatim.
    std::memcpy(dest, buf.data() + ETUM::dino_restore::fn::StringToPlayerData_ReturnValue, (size_t)ETUM::dino_restore::off::StructSize);
    return true;
}

// [Dino Storage] Kill the current live pawn ONLY — SetHealth(0) +
// DestroyCorpse, no TryToRespawn, no AddSpawnRequest. Extracted from
// RestoreDinoFromSnapshot's own "Step 1" below so both a full restore
// (kill-then-respawn-as-something-else) and a plain "store and despawn,
// spawn nothing new" action (the project's own Dino Storage spec) share one
// implementation rather than two copies of the same three ProcessEvent
// calls. Deliberately does NOT call TryToRespawn even though that's the
// game's own normal post-death flow — see RestoreDinoFromSnapshot's own
// "Step 2: TryToRespawn — REMOVED" comment for why: real in-game testing
// during this project's AddSpawnRequest investigation showed TryToRespawn
// isn't needed and previously caused its own problems. Not re-adding it
// here just because this is a different caller — same investigation, same
// conclusion applies.
bool KillCurrentPawn(ProcessEventFn pe, ULONGLONG t0, uintptr_t characterPtr, std::string& outError)
{
    if (!mem::safeReadBytes(characterPtr, 0x10)) {
        outError = "characterPtr does not look like a live object";
        return false;
    }
    if (!g_scanResults.setHealthCharFuncObj || !g_scanResults.destroyCorpseFuncObj) {
        outError = "SetHealth(char)/DestroyCorpse UFunction not resolved this session — cannot safely kill the current pawn";
        return false;
    }

    uint8_t healthParams[spawn::kSetHealthParamsSize] = {};
    float zero = 0.0f;
    std::memcpy(healthParams + spawn::health_NewHealth, &zero, 4);
    LOG_DIAG("[DinoApply][Timing] t+%llums about to call SetHealth(0) on characterPtr=0x%llX "
        "[Field] params+0x%zX (NewHealth) = 0.0",
        (unsigned long long)(GetTickCount64() - t0), (unsigned long long)characterPtr,
        (size_t)spawn::health_NewHealth);
    if (!CallProcessEvent_SEH(pe, reinterpret_cast<void*>(characterPtr),
            reinterpret_cast<void*>(g_scanResults.setHealthCharFuncObj), healthParams)) {
        outError = "SEH fault calling SetHealth(0) on current pawn";
        return false;
    }
    LOG_DIAG("[DinoApply][Timing] t+%llums SetHealth(0) returned OK",
        (unsigned long long)(GetTickCount64() - t0));

    uint8_t destroyParams[4] = {}; // DestroyCorpse takes no params; a small zeroed buffer is passed rather than nullptr, matching this project's convention elsewhere
    LOG_DIAG("[DinoApply][Timing] t+%llums about to call DestroyCorpse on characterPtr=0x%llX",
        (unsigned long long)(GetTickCount64() - t0), (unsigned long long)characterPtr);
    if (!CallProcessEvent_SEH(pe, reinterpret_cast<void*>(characterPtr),
            reinterpret_cast<void*>(g_scanResults.destroyCorpseFuncObj), destroyParams)) {
        outError = "SEH fault calling DestroyCorpse on current pawn";
        return false;
    }
    LOG_DIAG("[DinoApply][Timing] t+%llums DestroyCorpse returned OK",
        (unsigned long long)(GetTickCount64() - t0));
    return true;
}

// [Dino Storage] Pops the client's normal post-death species-selection UI —
// confirmed by direct testing (see the "kSkipTryToRespawn_DIAGNOSTIC"
// comment on RestoreDinoFromSnapshot's own Step 2, a few hundred lines up)
// to do EXACTLY that and nothing else; it does NOT itself spawn anything.
// That earlier investigation removed this call from RestoreDinoFromSnapshot
// specifically because popping this UI immediately before an explicit
// AddSpawnRequest call raced with it — TWO different paths into the same
// spawn system firing back to back. That specific conflict does NOT apply
// here: KillCurrentDinoForStorage never calls AddSpawnRequest at all, so
// there's nothing for this to race against — it's the only respawn-related
// call in that whole action, exactly the intended, safe use of TryToRespawn
// this codebase was always looking for and finally has one for.
bool TriggerRespawnScreen(ProcessEventFn pe, ULONGLONG t0, uintptr_t controllerPtr,
    const std::wstring& steamId64, std::string& outError)
{
    if (!g_scanResults.tryToRespawnFuncObj || !g_scanResults.gameModeInstance) {
        outError = "TryToRespawn UFunction or GameMode instance not resolved this session";
        return false;
    }
    void* gameMode = reinterpret_cast<void*>(g_scanResults.gameModeInstance);

    std::vector<uint8_t> params(spawn::kTryToRespawnParamsSize, 0);
    *reinterpret_cast<uintptr_t*>(params.data() + spawn::respawn_Controller) = controllerPtr;
    WriteFStringW(params.data() + spawn::respawn_PlayerSteamID, steamId64);
    LOG_DIAG("[DinoApply][Timing] t+%llums about to call TryToRespawn (Dino Storage — pop the respawn "
        "screen, no follow-up AddSpawnRequest) [Field] params+0x%zX (Controller) = 0x%llX "
        "[Field] params+0x%zX (PlayerSteamID) = %ls",
        (unsigned long long)(GetTickCount64() - t0), (size_t)spawn::respawn_Controller,
        (unsigned long long)controllerPtr, (size_t)spawn::respawn_PlayerSteamID, steamId64.c_str());
    if (!CallProcessEvent_SEH(pe, gameMode, reinterpret_cast<void*>(g_scanResults.tryToRespawnFuncObj), params.data())) {
        outError = "SEH fault calling TryToRespawn";
        return false;
    }
    LOG_DIAG("[DinoApply][Timing] t+%llums TryToRespawn returned OK",
        (unsigned long long)(GetTickCount64() - t0));
    // params (and its FString's heap-backed Data) intentionally allowed to
    // leak — same reasoning as everywhere else in this file: tiny
    // buffer, low-frequency player-initiated action, not a per-tick hot path.
    return true;
}

} // anonymous namespace

bool RestoreDinoFromSnapshot(const std::wstring& steamId64, uintptr_t controllerPtr,
    uintptr_t currentCharacterPtr, const DinoFullSnapshot& snap, std::string& outError)
{
    outError.clear();

    if (!controllerPtr) { outError = "no live controller for this player"; return false; }
    if (!ETUM::g_cfg.offsets.rva_ProcessEvent) { outError = "ProcessEvent RVA not configured"; return false; }
    if (!g_scanResults.gameModeInstance) { outError = "live GameMode instance not resolved this session"; return false; }
    if (!g_scanResults.tryToRespawnFuncObj) { outError = "TryToRespawn UFunction not resolved this session"; return false; }
    if (!g_scanResults.addSpawnRequestFuncObj) { outError = "AddSpawnRequest UFunction not resolved this session"; return false; }
    if (!g_scanResults.saveManagerCDO || !g_scanResults.stringToPlayerDataFuncObj) {
        outError = "StringToPlayerData UFunction and/or SaveManager CDO not resolved this session "
                   "— required for the PlayerData block (see BuildPlayerDataViaStringToPlayerData)";
        return false;
    }
    if (snap.classPath.empty()) { outError = "snapshot has an empty classPath — refusing rather than risk AddSpawnRequest crashing on an invalid species class"; return false; }
    // No separate GetCachedCustomizerVtable precondition here anymore — SpawnData.CustomizerData is
    // now copied out of the engine-built PlayerData.CustomizedData (see the memcpy after
    // BuildPlayerDataViaStringToPlayerData below) instead of hand-built via WriteCustomizer, so there's
    // no cached-vtable dependency left on this active path. BuildPlayerDataBlock (the superseded
    // fallback path) still has its own internal WriteCustomizer vtable check if it's ever reactivated.
    // SetHealth/DestroyCorpse are only needed if there's a live pawn to kill first —
    // checked below, conditionally, not here.

    uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto pe = reinterpret_cast<ProcessEventFn>(imageBase + ETUM::g_cfg.offsets.rva_ProcessEvent);
    void* gameMode = reinterpret_cast<void*>(g_scanResults.gameModeInstance);

    // [Crash diagnostics, timing] t0 anchors every "[Timing]" log line below to
    // elapsed milliseconds since this restore call started, so a person reading
    // the log can see the actual real-world gap between steps — in particular
    // the TryToRespawn -> AddSpawnRequest gap, since one live theory is that
    // this restore is racing TryToRespawn's own (unknown-duration, ProcessEvent
    // does not tell us when its internal work actually finishes) async setup
    // work, either by following it too fast or too slow. GetTickCount64, not
    // wall-clock, matching this project's own established convention for
    // internal timing (see mod_dino_restore.cpp's own note on when it
    // deliberately deviates from that convention, for capturedAtMs).
    ULONGLONG t0 = GetTickCount64();
    LOG_DIAG("[DinoApply][Timing] RestoreDinoFromSnapshot ENTER t+0ms steamId=%ls "
        "controllerPtr=0x%llX currentCharacterPtr=0x%llX class=\"%s\" key=%d id=%d "
        "(key/id — see the Key/JoinData note further down for why these are worth watching)",
        steamId64.c_str(), (unsigned long long)controllerPtr,
        (unsigned long long)currentCharacterPtr, snap.classPath.c_str(), snap.key, snap.id);

    // ── Step 1: kill the current live pawn, if any ──────────────────────────
    if (currentCharacterPtr) {
        if (!KillCurrentPawn(pe, t0, currentCharacterPtr, outError)) {
            return false;
        }
    } else {
        LOG_DIAG("[DinoApply][Timing] t+%llums no currentCharacterPtr — skipping kill-old-pawn step",
            (unsigned long long)(GetTickCount64() - t0));
    }

    // ── RequestRespawn call REMOVED from the active restore flow ─────────────
    // RequestRespawn
    // itself now works (confirmed via the ZoneName/CustomizerVtable capture
    // fix — see CallRequestRespawn's own comment) — it successfully spawns
    // the correct species with no crash and no soft-lock. But this project's
    // own explicit AddSpawnRequest call, immediately after, still SEH-faulted
    // every time regardless, since it never had the same ZoneName fix applied
    // to ITS OWN buffer. By the same reasoning, AddSpawnRequest's
    // buffer has the exact same 16-byte ZoneName field, left zeroed this
    // entire investigation — same hazard, never fixed, never actually
    // tested with real data. Applying that fix directly (see spawn::ZoneName's
    // write below) is simpler than continuing to layer RequestRespawn into
    // this flow: this admin-restore feature only ever runs against a player
    // who already has (or very recently had) a live dino, meaning some real
    // RequestRespawn call — an ordinary login or natural respawn, not
    // necessarily one this project triggers itself — has almost certainly
    // already fired this session, keeping g_capturedZoneNameObjectPtr/
    // g_capturedCustomizerVtableRva fresh via the always-active
    // HookedRequestRespawn/HookedAddSpawnRequest hooks (installed unconditionally in mod_main.cpp,
    // independent of whether this restore path calls RequestRespawn at all).
    // Also sidesteps an unresolved question this project never had to
    // answer: whether RequestRespawn's own spawn and a subsequent,
    // independent AddSpawnRequest call would properly replace one another or
    // leave the player in some conflicting two-pawn state — moot now that
    // only one spawn call happens per restore.
    //
    // Edge case, accepted as acceptable degradation rather than solved: if
    // the server has just restarted and truly zero players have spawned yet
    // this session, the capture is empty and AddSpawnRequest falls back to
    // the old zeroed ZoneName (untested-but-previously-assumed-safe) with a
    // clear warning log — not a hard failure, but also not the fix. An admin
    // restoring a dino before any player has spawned at all this session is
    // expected to be rare in practice.


    // ── Step 2: TryToRespawn — REMOVED from the active call sequence. ────────
    // [AddSpawnRequest SEH investigation] Direct in-game testing (not
    // inference from a reference doc, not a guess) showed TryToRespawn's
    // real effect: it pops the CLIENT-SIDE species-selection UI for that
    // player immediately — even while their death screen is still showing.
    // It does NOT spawn anything itself. This project's own earlier call to
    // it here was based on Grok's analysis of what it inferred a reference
    // mod's call order to be ("StorageModule order... TryToRespawn,
    // AddSpawnRequest") — never independently confirmed, and now directly
    // contradicted by real evidence. Worse than merely useless for an
    // admin-triggered restore with no player interaction: popping this UI
    // may leave the player's controller in an inconsistent "awaiting a
    // manual respawn selection" state at the exact moment this project's
    // own explicit AddSpawnRequest call (a completely different,
    // programmatic path into the same underlying spawn system) also fires
    // — a plausible source of the corruption/crash all by itself, not just
    // an unrelated confound. Testing AddSpawnRequest on its own now, with
    // this step removed entirely, to see if that's the case.
    constexpr bool kSkipTryToRespawn_DIAGNOSTIC = true;
    if (!kSkipTryToRespawn_DIAGNOSTIC) {
        std::vector<uint8_t> params(spawn::kTryToRespawnParamsSize, 0);
        *reinterpret_cast<uintptr_t*>(params.data() + spawn::respawn_Controller) = controllerPtr;
        WriteFStringW(params.data() + spawn::respawn_PlayerSteamID, steamId64);
        LOG_DIAG("[DinoApply][Timing] t+%llums about to call TryToRespawn "
            "[Field] params+0x%zX (Controller) = 0x%llX [Field] params+0x%zX (PlayerSteamID) = %ls",
            (unsigned long long)(GetTickCount64() - t0), (size_t)spawn::respawn_Controller,
            (unsigned long long)controllerPtr, (size_t)spawn::respawn_PlayerSteamID, steamId64.c_str());
        ULONGLONG tRespawnStart = GetTickCount64();
        if (!CallProcessEvent_SEH(pe, gameMode,
                reinterpret_cast<void*>(g_scanResults.tryToRespawnFuncObj), params.data())) {
            outError = "SEH fault calling TryToRespawn";
            return false;
        }
        LOG_DIAG("[DinoApply][Timing] t+%llums TryToRespawn returned OK "
            "(call itself took %llums; this is ProcessEvent's own synchronous return — it tells us "
            "nothing about whether TryToRespawn's effects, if any are deferred/async on the engine "
            "side, have actually finished by this point)",
            (unsigned long long)(GetTickCount64() - t0),
            (unsigned long long)(GetTickCount64() - tRespawnStart));
        // params (and its FString's heap-backed Data) intentionally allowed
        // to leak here too — TryToRespawn's params buffer size is tiny and
        // this is a low-frequency admin path, and we have no
        // more certainty that TryToRespawn processes synchronously than we
        // do about AddSpawnRequest.
    } else {
        LOG_DIAG("[DinoApply][Timing] t+%llums SKIPPING TryToRespawn (kSkipTryToRespawn_DIAGNOSTIC=true "
            "— confirmed via direct testing to pop the client's species-selection UI, not spawn anything; "
            "see this block's own comment)",
            (unsigned long long)(GetTickCount64() - t0));
    }

    // ── Step 3: AddSpawnRequest — heap-allocated, deliberately leaked outer ──
    // buffer.
    LOG_DIAG("[DinoApply][Timing] t+%llums beginning AddSpawnRequest buffer construction",
        (unsigned long long)(GetTickCount64() - t0));
    uint8_t* buf = new uint8_t[spawn::kAddSpawnRequestParamsSize]();

    *reinterpret_cast<uintptr_t*>(buf + spawn::Controller) = controllerPtr;
    LOG_DIAG("[DinoApply][Field] buf+0x%zX (Controller) = 0x%llX", (size_t)spawn::Controller, (unsigned long long)controllerPtr);
    WriteFStringW(buf + spawn::SteamId, steamId64);
    LOG_DIAG("[DinoApply][Field] buf+0x%zX (SteamId) = %ls", (size_t)spawn::SteamId, steamId64.c_str());
    { std::wstring classW(snap.classPath.begin(), snap.classPath.end()); WriteFStringW(buf + spawn::Class, classW); }
    LOG_DIAG("[DinoApply][Field] buf+0x%zX (Class) = \"%s\"", (size_t)spawn::Class, snap.classPath.c_str());
    *reinterpret_cast<bool*>(buf + spawn::bKeepActualLoc) = false;      // reverted — use the snapshot's own location, not wherever the player currently is (see mod_dino_apply.h's PersistenceLoad note for what actually turned out to be wrong instead)
    *reinterpret_cast<bool*>(buf + spawn::bLoadOnly) = false;           // confirmed "don't change" in the reference call site
    *reinterpret_cast<bool*>(buf + spawn::bDefaultSpawn) = false;       // confirmed "don't change" in the reference call site
    LOG_DIAG("[DinoApply][Field] buf+0x%zX (bKeepActualLoc) = false, buf+0x%zX (bLoadOnly) = false, "
        "buf+0x%zX (bDefaultSpawn) = false",
        (size_t)spawn::bKeepActualLoc, (size_t)spawn::bLoadOnly, (size_t)spawn::bDefaultSpawn);
    {
        double lx = snap.locX, ly = snap.locY, lz = snap.locZ;
        std::memcpy(buf + spawn::SpawnLocation + 0x00, &lx, 8);
        std::memcpy(buf + spawn::SpawnLocation + 0x08, &ly, 8);
        std::memcpy(buf + spawn::SpawnLocation + 0x10, &lz, 8);
        LOG_DIAG("[DinoApply][Field] buf+0x%zX (SpawnLocation) = (%.1f, %.1f, %.1f)",
            (size_t)spawn::SpawnLocation, lx, ly, lz);
    }
    // SpawnData.CustomizerData is filled in AFTER BuildPlayerDataViaStringToPlayerData below, by
    // copying it out of the engine-built PlayerData.CustomizedData instead of hand-building it here —
    // see that memcpy's own comment for why. Left zeroed for now (buf is already zero-initialized).
    // Nest, EggIndex left zeroed (no nest, default zone) — see spawn:: comments.

    // [AddSpawnRequest SEH investigation — applying the RequestRespawn fix here too]
    // ZoneName is the SAME 16-byte FText hazard already confirmed (not just theorized) for
    // RequestRespawn: an all-zero FText has a null Object pointer, and something dereferences it
    // during the native thunk's own argument-extraction/copy-construction step, before the target
    // function's body ever runs — see g_capturedZoneNameObjectPtr's own comment (mod_hooks.h) for
    // the full evidence trail (a real dump showed [8-byte real pointer][8-byte null], not all
    // zeros). Correction: that pointer is a per-process HEAP address, not an
    // image-relative one — it must be used as a raw absolute pointer captured THIS session, never
    // reconstructed via imageBase + RVA (doing so previously produced a garbage pointer whenever
    // the underflowed/stale RVA got used, which is its own SEH-fault source — see
    // g_capturedZoneNameObjectPtr's declaration comment for the real observed values that proved
    // this). Update: no longer solely dependent on a live spawn — mod_main.cpp seeds
    // this at startup via a real call to UKismetTextLibrary::Conv_StringToText (see
    // SeedZoneNameObjectPtr, mod_hooks.cpp), so g_capturedZoneNameValid should normally already be
    // true before any player even logs in. A live HookedRequestRespawn/HookedAddSpawnRequest
    // observation can still refresh it later (harmless either way — both sources produce the same
    // real, valid kind of pointer). Falls back to zero (the untested-but-previously-assumed-safe
    // default) with a clear log if the startup seed itself failed AND no live spawn has happened yet.
    bool haveZoneNameCapture = g_capturedZoneNameValid;
    if (haveZoneNameCapture) {
        uintptr_t zoneNameObjectPtr = static_cast<uintptr_t>(g_capturedZoneNameObjectPtr);
        std::memcpy(buf + spawn::ZoneName, &zoneNameObjectPtr, 8);
        uint64_t zero = 0;
        std::memcpy(buf + spawn::ZoneName + 8, &zero, 8); // reference-controller half — always null
    }
    LOG_DIAG("[DinoApply][Field] buf+0x%zX (ZoneName) = %s (captured=%d — see "
        "g_capturedZoneNameObjectPtr; seeded at startup via Conv_StringToText, or via a live "
        "RequestRespawn/AddSpawnRequest call observed this session)",
        (size_t)spawn::ZoneName, haveZoneNameCapture ? "REAL(captured)" : "zeroed(no capture yet)",
        (int)haveZoneNameCapture);

    *reinterpret_cast<bool*>(buf + spawn::bUseQuickRespawn) = false;         // confirmed "don't change" in the reference call site
    *reinterpret_cast<bool*>(buf + spawn::bPreserveSpawnLocation) = false;   // reverted, tied to bKeepActualLoc above
    *reinterpret_cast<bool*>(buf + spawn::bForceWaterConfinement) = false;
    *reinterpret_cast<bool*>(buf + spawn::bBypassServerPersistence) = false; // let the engine persist this dino normally going forward — it's meant to become the player's real active dino, not a throwaway
    *reinterpret_cast<bool*>(buf + spawn::bSpawnGenericCharacter) = false;   // a full player-owned character, not a generic/AI one
    LOG_DIAG("[DinoApply][Field] buf+0x%zX (bUseQuickRespawn)=false, buf+0x%zX (bPreserveSpawnLocation)=false, "
        "buf+0x%zX (bForceWaterConfinement)=false, buf+0x%zX (bBypassServerPersistence)=false, "
        "buf+0x%zX (bSpawnGenericCharacter)=false "
        "buf+0x%zX (Nest)=zeroed(null) buf+0x%zX (EggIndex)=zeroed(0)",
        (size_t)spawn::bUseQuickRespawn, (size_t)spawn::bPreserveSpawnLocation,
        (size_t)spawn::bForceWaterConfinement, (size_t)spawn::bBypassServerPersistence,
        (size_t)spawn::bSpawnGenericCharacter, (size_t)spawn::Nest, (size_t)spawn::EggIndex);

    // [AddSpawnRequest SEH investigation, Key/SaveKeys lead] Override the snapshot's own
    // (always-observed-0, always-rejected) Key with a freshly generated random one before
    // serializing — see GenerateSpawnKey's own comment for the full evidence trail and why
    // a random value is the current approach rather than trying to fetch/compute the exact
    // real one. Unconditional, not a fallback path — there is no known "real" value to fall
    // back TO here (unlike the LoadPlayer attempt this replaced), so this always applies.
    ETUM::dino_restore::DinoFullSnapshot snapWithTestKey = snap;
    snapWithTestKey.key = GenerateSpawnKey();
    LOG_DIAG("[DinoApply] Overriding snapshot key=%d with randomly generated test key=%d for this "
        "restore attempt (see GenerateSpawnKey's own comment — this is a genuine experiment, not a "
        "confirmed fix; check this same value against the next 'NewKey=' in the game's own console "
        "log to confirm it was actually used)",
        snap.key, snapWithTestKey.key);

    LOG_DIAG("[DinoApply][Timing] t+%llums about to call BuildPlayerDataViaStringToPlayerData "
        "(builds buf+0x%zX, the PlayerData block, via StringToPlayerData)",
        (unsigned long long)(GetTickCount64() - t0), (size_t)spawn::PlayerData);
    ULONGLONG tPlayerDataStart = GetTickCount64();
    if (!BuildPlayerDataViaStringToPlayerData(pe, buf + spawn::PlayerData, snapWithTestKey, outError)) {
        // outError already set by BuildPlayerDataViaStringToPlayerData.
        LOG_WARN("[DinoApply][Timing] t+%llums BuildPlayerDataViaStringToPlayerData FAILED after %llums: %s",
            (unsigned long long)(GetTickCount64() - t0),
            (unsigned long long)(GetTickCount64() - tPlayerDataStart), outError.c_str());
        return false;
    }
    LOG_DIAG("[DinoApply][Timing] t+%llums BuildPlayerDataViaStringToPlayerData returned OK (took %llums)",
        (unsigned long long)(GetTickCount64() - t0), (unsigned long long)(GetTickCount64() - tPlayerDataStart));

    // SpawnData.CustomizerData = PlayerData.CustomizedData, copied verbatim from the struct
    // StringToPlayerData just engine-built above, rather than hand-built via WriteCustomizer with a
    // separately-cached (and potentially stale/version-mismatched) vtable pointer. Confirmed reference
    // pattern (StorageModule): `SpawnData.CustomizerData() = PlayerData.CustomizedData();` — same field,
    // same struct (FCustomizerDataBase), just at two different byte offsets (spawn::CustomizerData vs.
    // off::CustomizedData, both 0x50 relative to their own struct's base). 0xC8 (200 bytes) is
    // FCustomizerDataBase's real confirmed total size (Shared-Solution-main's FCustomizerDataBase.hpp:
    // `BIND_STRUCT(0xC8 - sizeof(FTableRowBase))`, with a static_assert confirming 0xC8 total) — not a
    // guess. This also means WriteCustomizer/GetCachedCustomizerVtable are no longer used anywhere on
    // this active path (see the removed precondition guard above); BuildPlayerDataBlock, the superseded
    // fallback, is the only remaining caller.
    std::memcpy(buf + spawn::CustomizerData, buf + spawn::PlayerData + ETUM::dino_restore::off::CustomizedData, (size_t)ETUM::dino_restore::off::cust::Size);
    LOG_DIAG("[DinoApply][Field] buf+0x%zX (CustomizerData) = memcpy'd the whole customizer struct from "
        "buf+0x%zX (PlayerData.CustomizedData) — NOTE: both regions now alias the same "
        "heap-allocated SkinCode FString char data (pointer copied, not deep-copied); see the "
        "'aliased FString / double-free' concern raised alongside the Species_Swap/DinoStorage "
        "cookbook findings if this remains the leading suspect",
        (size_t)spawn::CustomizerData, (size_t)(spawn::PlayerData + ETUM::dino_restore::off::CustomizedData));

    // [Defensive, AddSpawnRequest SEH investigation, RVA-based] The memcpy above SHOULD already carry
    // a real vtable pointer (FCustomizerDataBase's first 8 bytes) from StringToPlayerData's own
    // genuine, engine-constructed PlayerData.CustomizedData — unlike the all-zero CustomizerData this
    // project used to send RequestRespawn (now confirmed, not just theorized, to be a null-pointer
    // crash hazard; see g_capturedCustomizerVtableRva's own comment in mod_hooks.h). Checked here
    // rather than assumed: if the copied vtable slot is unexpectedly zero for any reason, overwrite it
    // with the same captured, real vtable pointer (reconstructed as imageBase + the stored RVA) used
    // for the RequestRespawn fix — a vtable pointer is a per-TYPE constant (same for every
    // FCustomizerDataBase instance until the game is recompiled), so reusing a value captured from a
    // DIFFERENT FCustomizerDataBase instance is expected to be valid here too, not just coincidentally
    // similar.
    {
        uint64_t vtbl = 0;
        std::memcpy(&vtbl, buf + spawn::CustomizerData, 8);
        if (vtbl == 0 && g_capturedCustomizerVtableValid) {
            uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            uintptr_t customizerVtablePtr = imageBase + g_capturedCustomizerVtableRva;
            std::memcpy(buf + spawn::CustomizerData, &customizerVtablePtr, 8);
            LOG_DIAG("[DinoApply][Field] buf+0x%zX (CustomizerData) vtable slot was unexpectedly zero "
                "after the memcpy above — overwritten with the captured real vtable pointer as a "
                "defensive fallback", (size_t)spawn::CustomizerData);
        } else {
            LOG_DIAG("[DinoApply][Field] buf+0x%zX (CustomizerData) vtable slot = 0x%llX (%s)",
                (size_t)spawn::CustomizerData, (unsigned long long)vtbl,
                vtbl != 0 ? "non-zero, as expected from the memcpy" : "zero, and no capture available to fix it");
        }
    }

    // [Crash diagnostics, ABI validation] Confirms StringToPlayerData's return actually landed where
    // we assume (buf+spawn::PlayerData+0x10 relative to the params buffer — see
    // BuildPlayerDataViaStringToPlayerData's own comment for the full ABI reasoning) rather than, say,
    // a hidden-first-pointer indirect return leaving this region as the zero-initialized bytes `buf`
    // started as. If Class/Growth/Health below don't match what was serialized into the save-string,
    // the return-value offset assumption is wrong and needs revisiting — not a proof either way that
    // AddSpawnRequest's own crash is or isn't related, but it rules the ABI assumption in or out.
    // Key is included here too: confirms whether StringToPlayerData actually preserved the randomly
    // generated test key (snapWithTestKey.key) through the save-string round-trip, same as it's
    // already confirmed to do for class/growth/health.
    {
        float gotGrowth = 0, gotHealth = 0;
        int32_t gotKey = 0;
        std::memcpy(&gotGrowth, buf + spawn::PlayerData + ETUM::dino_restore::off::Growth, 4);
        std::memcpy(&gotHealth, buf + spawn::PlayerData + ETUM::dino_restore::off::Health, 4);
        std::memcpy(&gotKey, buf + spawn::PlayerData + ETUM::dino_restore::off::Key, 4);
        std::string gotClass = ETUM::mem::readFStringA(reinterpret_cast<uintptr_t>(buf + spawn::PlayerData + ETUM::dino_restore::off::Class));
        LOG_DIAG("[DinoApply] StringToPlayerData return validation: expected class=\"%s\" growth=%.3f "
            "health=%.1f key=%d(random test key) -- "
            "got class=\"%s\" growth=%.3f health=%.1f key=%d (mismatch on class/growth/health means the "
            "return-value offset assumption in BuildPlayerDataViaStringToPlayerData is wrong; a key "
            "mismatch specifically here — expected the test key, got something else, most likely 0 — "
            "would mean StringToPlayerData itself doesn't preserve Key through its own JSON parse, which "
            "would rule out this whole approach regardless of what AddSpawnRequest does with it)",
            snap.classPath.c_str(), snap.growth, snap.health, snapWithTestKey.key,
            gotClass.c_str(), gotGrowth, gotHealth, gotKey);
    }

    // Explicit even though the buffer is
    // already zero-initialized — see spawn::bPersistenceLoadStarted's
    // comment for why these 3 fields exist at all and why false/false/0
    // is the right value for a fresh request.
    *reinterpret_cast<bool*>(buf + spawn::bPersistenceLoadStarted) = false;
    *reinterpret_cast<bool*>(buf + spawn::bPersistenceLoadComplete) = false;
    { int64_t zero = 0; std::memcpy(buf + spawn::PersistenceLoadRequestId, &zero, 8); }

    *reinterpret_cast<bool*>(buf + spawn::bAddHud) = true;     // give the player their HUD back
    *reinterpret_cast<bool*>(buf + spawn::bLoadSaved) = true;  // APPLY the PlayerData we just built — confirmed via the reference mod's own call site (PlayerData is set on SpawnData either way; bLoadSaved=true there too)
    LOG_DIAG("[DinoApply][Field] buf+0x%zX (bPersistenceLoadStarted)=false, buf+0x%zX (bPersistenceLoadComplete)=false, "
        "buf+0x%zX (PersistenceLoadRequestId)=0, buf+0x%zX (bAddHud)=true, buf+0x%zX (bLoadSaved)=true",
        (size_t)spawn::bPersistenceLoadStarted, (size_t)spawn::bPersistenceLoadComplete,
        (size_t)spawn::PersistenceLoadRequestId, (size_t)spawn::bAddHud, (size_t)spawn::bLoadSaved);

    // AddSpawnRequest SEH investigation, "double AddSpawnRequest" theory —
    // RESULT Direct in-game testing settled this: TryToRespawn pops the
    // client's species-selection UI, it does not spawn anything itself. So
    // the "TryToRespawn internally handles spawning" half of this theory is
    // false — but the "double/conflicting spawn request" half is now MORE
    // plausible, not less: TryToRespawn's UI-popup side effect may leave
    // the controller in an inconsistent "awaiting manual selection" state
    // at the exact moment this project's own AddSpawnRequest call also
    // fires. Step 2 above now skips TryToRespawn entirely
    // (kSkipTryToRespawn_DIAGNOSTIC=true) specifically so this call can be
    // tested in isolation, without that confound. Re-enabled here
    // (kSkipExplicitAddSpawnRequest_DIAGNOSTIC=false) for that reason — see
    // step 2's own comment for the fuller writeup.
    constexpr bool kSkipExplicitAddSpawnRequest_DIAGNOSTIC = false;

    // [Crash diagnostics] AddSpawnRequest has SEH-faulted at least once in
    // testing with root cause not yet confirmed (see mod_dino_apply.h —
    // this note will be superseded once a repro pins it down). Logging the
    // exact field values going into this specific call, right before it,
    // so the NEXT fault has concrete data to diagnose against instead of
    // just "it faulted".
    LOG_DIAG("[DinoApply] About to call AddSpawnRequest: steamId=%ls class=\"%s\" "
        "growth=%.3f health=%.1f key=%d(random test key, NOT snapshot's original captured key=%d) "
        "loc=(%.1f,%.1f,%.1f) controllerPtr=0x%llX gameModeInstance=0x%llX",
        steamId64.c_str(), snap.classPath.c_str(), snap.growth, snap.health,
        snapWithTestKey.key, snap.key,
        snap.locX, snap.locY, snap.locZ, (unsigned long long)controllerPtr,
        (unsigned long long)g_scanResults.gameModeInstance);
    LOG_DIAG("[DinoApply][Timing] t+%llums about to call AddSpawnRequest (TryToRespawn is currently "
        "SKIPPED per kSkipTryToRespawn_DIAGNOSTIC — this call is now being tested in isolation, with no "
        "prior TryToRespawn-triggered UI-popup side effect to potentially conflict with)",
        (unsigned long long)(GetTickCount64() - t0));

    if (kSkipExplicitAddSpawnRequest_DIAGNOSTIC) {
        LOG_DIAG("[DinoApply][Timing] t+%llums SKIPPING this project's own explicit AddSpawnRequest "
            "call (kSkipExplicitAddSpawnRequest_DIAGNOSTIC=true — see the toggle's own comment for the "
            "'double AddSpawnRequest race' theory this is testing). buf was fully constructed as normal "
            "but is now discarded/leaked unused. Watch the console log for whether TryToRespawn's own "
            "internal processing (if any) produces 'RequestRespawn queued'/'AddSpawnRequest' lines on "
            "its own, and whether a dino actually spawns in-game.",
            (unsigned long long)(GetTickCount64() - t0));
        outError = "DIAGNOSTIC: explicit AddSpawnRequest call skipped intentionally — see "
                   "kSkipExplicitAddSpawnRequest_DIAGNOSTIC. Check in-game and the console log to see "
                   "whether TryToRespawn alone produced a spawn.";
        return false;
    }

    ULONGLONG tAddSpawnStart = GetTickCount64();
    if (!CallProcessEvent_SEH(pe, gameMode,
            reinterpret_cast<void*>(g_scanResults.addSpawnRequestFuncObj), buf)) {
        outError = "SEH fault calling AddSpawnRequest";
        LOG_WARN("[DinoApply][Timing] t+%llums AddSpawnRequest SEH-FAULTED after %llums inside the call",
            (unsigned long long)(GetTickCount64() - t0),
            (unsigned long long)(GetTickCount64() - tAddSpawnStart));
        return false;
    }
    LOG_DIAG("[DinoApply][Timing] t+%llums AddSpawnRequest returned OK (call itself took %llums)",
        (unsigned long long)(GetTickCount64() - t0), (unsigned long long)(GetTickCount64() - tAddSpawnStart));

    LOG_DIAG("[DinoApply] AddSpawnRequest issued for %ls (species=%s growth=%.3f) — "
        "request queued, not yet confirmed live in-game (see mod_dino_apply.h).",
        steamId64.c_str(), snap.classPath.c_str(), snap.growth);

    return true;
}

// [Dino Storage] "Store" action's kill step — SetHealth(0) + DestroyCorpse
// on the player's current live pawn, THEN TryToRespawn to bring up the
// normal post-death species-selection screen (see TriggerRespawnScreen's
// own comment for why this is safe here specifically, unlike
// RestoreDinoFromSnapshot's own deliberately-skipped TryToRespawn call —
// no AddSpawnRequest follows this, so there's nothing for it to race
// against). Without this last step, the project's own real-world testing
// found the player just disappears with no UI at all — a soft lock, not a
// normal death — since nothing ever told the client a respawn choice was
// available. Callers are responsible for the folder-bookkeeping half
// (MarkCurrentDinoStored, mod_dino_folders.h) — this function ONLY touches
// live engine state, matching this file's own established split between
// live-apply and bookkeeping concerns (see this file's header comment).
bool KillCurrentDinoForStorage(uintptr_t controllerPtr, uintptr_t characterPtr,
    const std::wstring& steamId64, std::string& outError)
{
    outError.clear();
    if (!characterPtr) { outError = "no live pawn to kill"; return false; }
    if (!controllerPtr) { outError = "no live controller to hand back to the respawn screen"; return false; }
    if (!ETUM::g_cfg.offsets.rva_ProcessEvent) { outError = "ProcessEvent RVA not configured"; return false; }

    uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto pe = reinterpret_cast<ProcessEventFn>(imageBase + ETUM::g_cfg.offsets.rva_ProcessEvent);
    ULONGLONG t0 = GetTickCount64();
    LOG_DIAG("[DinoApply][Timing] KillCurrentDinoForStorage ENTER t+0ms controllerPtr=0x%llX characterPtr=0x%llX",
        (unsigned long long)controllerPtr, (unsigned long long)characterPtr);

    if (!KillCurrentPawn(pe, t0, characterPtr, outError)) return false;

    // Best-effort, NOT escalated to a hard failure — the kill itself
    // already succeeded (the dino IS dead and already safely stored on
    // disk by the time this runs), so returning false here would make the
    // caller think the WHOLE store action failed when the real risk is
    // just "the player may need to reconnect to see the respawn screen."
    // outError is still set on failure so the caller can log a clear
    // warning — not silently swallowed, just not fatal.
    std::string respawnScreenErr;
    if (!TriggerRespawnScreen(pe, t0, controllerPtr, steamId64, respawnScreenErr)) {
        outError = "kill succeeded, but TriggerRespawnScreen failed: " + respawnScreenErr;
        LOG_WARN("[DinoApply] KillCurrentDinoForStorage: %s", outError.c_str());
    }

    return true;
}

void RegisterLayouts()
{
    ETUM::layouts::Add("RequestRespawn", "PlayerSteamID", &spawn::RR_PlayerSteamID);
    ETUM::layouts::Add("RequestRespawn", "Class", &spawn::RR_Class);
    ETUM::layouts::Add("RequestRespawn", "bAddHud", &spawn::RR_bAddHud);
    ETUM::layouts::Add("RequestRespawn", "bLoadSaved", &spawn::RR_bLoadSaved);
    ETUM::layouts::Add("RequestRespawn", "Location", &spawn::RR_Location);
    ETUM::layouts::Add("RequestRespawn", "bKeepLocation", &spawn::RR_bKeepLocation);
    ETUM::layouts::Add("RequestRespawn", "CustomizerData", &spawn::RR_CustomizerData);
    ETUM::layouts::Add("RequestRespawn", "ZoneName", &spawn::RR_ZoneName);
    ETUM::layouts::Add("RequestRespawn", "ParamsSize", &spawn::RR_ParamsSize);
    ETUM::layouts::Add("TISpawnData", "RequestTime", &spawn::RequestTime);
    ETUM::layouts::Add("TISpawnData", "Controller", &spawn::Controller);
    ETUM::layouts::Add("TISpawnData", "SteamId", &spawn::SteamId);
    ETUM::layouts::Add("TISpawnData", "Class", &spawn::Class);
    ETUM::layouts::Add("TISpawnData", "bKeepActualLoc", &spawn::bKeepActualLoc);
    ETUM::layouts::Add("TISpawnData", "bLoadOnly", &spawn::bLoadOnly);
    ETUM::layouts::Add("TISpawnData", "bDefaultSpawn", &spawn::bDefaultSpawn);
    ETUM::layouts::Add("TISpawnData", "SpawnLocation", &spawn::SpawnLocation);
    ETUM::layouts::Add("TISpawnData", "CustomizerData", &spawn::CustomizerData);
    ETUM::layouts::Add("TISpawnData", "Nest", &spawn::Nest);
    ETUM::layouts::Add("TISpawnData", "EggIndex", &spawn::EggIndex);
    ETUM::layouts::Add("TISpawnData", "ZoneName", &spawn::ZoneName);
    ETUM::layouts::Add("TISpawnData", "bUseQuickRespawn", &spawn::bUseQuickRespawn);
    ETUM::layouts::Add("TISpawnData", "bPreserveSpawnLocation", &spawn::bPreserveSpawnLocation);
    ETUM::layouts::Add("TISpawnData", "bForceWaterConfinement", &spawn::bForceWaterConfinement);
    ETUM::layouts::Add("TISpawnData", "bBypassServerPersistence", &spawn::bBypassServerPersistence);
    ETUM::layouts::Add("TISpawnData", "bSpawnGenericCharacter", &spawn::bSpawnGenericCharacter);
    ETUM::layouts::Add("TISpawnData", "PlayerData", &spawn::PlayerData);
    ETUM::layouts::Add("TISpawnData", "bPersistenceLoadStarted", &spawn::bPersistenceLoadStarted);
    ETUM::layouts::Add("TISpawnData", "bPersistenceLoadComplete", &spawn::bPersistenceLoadComplete);
    ETUM::layouts::Add("TISpawnData", "PersistenceLoadRequestId", &spawn::PersistenceLoadRequestId);
    ETUM::layouts::Add("TISpawnData", "Size", &spawn::kTISpawnDataSize);
    ETUM::layouts::Add("AddSpawnRequest", "bAddHud", &spawn::bAddHud);
    ETUM::layouts::Add("AddSpawnRequest", "bLoadSaved", &spawn::bLoadSaved);
    ETUM::layouts::Add("AddSpawnRequest", "ParamsSize", &spawn::kAddSpawnRequestParamsSize);
    ETUM::layouts::Add("TryToRespawn", "Controller", &spawn::respawn_Controller);
    ETUM::layouts::Add("TryToRespawn", "PlayerSteamID", &spawn::respawn_PlayerSteamID);
    ETUM::layouts::Add("TryToRespawn", "ParamsSize", &spawn::kTryToRespawnParamsSize);
    ETUM::layouts::Add("SetHealth", "NewHealth", &spawn::health_NewHealth);
}

} // namespace ETUM::dino_apply
