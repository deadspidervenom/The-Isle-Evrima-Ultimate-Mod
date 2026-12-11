// ============================================================
// PURPOSE: Runtime native-body address discovery for ALL hooked UFunctions.
//          Replaces the old ProcessEvent-vtable discovery — confirmed dead
//          on this engine fork.
//
// Reference notes:
//   GUObjectArray at imageBase+0xA696330 (FUObjectArray struct):
//           ObjObjects.Objects (FUObjectItem**) at +0x10
//           ObjObjects.NumElements (int32) at +0x24
//           FUObjectItem size = 0x18: Object(+0x00), Flags(+0x08), Cluster(+0x0C), Serial(+0x10)
//           NumObjectsPerChunk = 65536
//   UFunction fields:
//           FunctionFlags (uint32) at +0xB0
//           Func (void*) at +0xD8  ← THE NATIVE BODY ADDRESS — what we hook
//           NamePrivate.ComparisonIndex (uint32) at +0x18
//           FUNC_Native = 0x400, FUNC_BlueprintEvent = 0x08000000, FUNC_Net = 0x00400000
//   FName::AppendString (or ToString) at imageBase+0x137FE00
//           Sig: void __fastcall(const FName* this, FString* out)
//           FString layout: wchar_t* Data, int32 Num, int32 Max
//           FName layout:   int32 ComparisonIndex, int32 Number
//   EVERY hook target (SetAdminCred, UpdateChat, GetChatMessage,
//           ServerUpdateCamera) needs its own native body address resolved
//           here — there is no shared dispatch point. The single GUObjectArray
//           walk below resolves all four in one pass for efficiency.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <thread>
#include <chrono>
#include <string>

#include "mod_offset_scanner.h"
#include "mod_memory.h"
#include "mod_logger.h"
#include "mod_build_id.h"
#include "mod_offset_scanner.h"
#include "mod_memory.h"
#include "mod_logger.h"
#include "mod_build_id.h"
#include "mod_config.h"     // add this

namespace ETUM {

    extern InjConfig g_cfg;    // add this — defined in mod_main.cpp

ScanResults g_scanResults;

// ── Layout constants (build 0.21.1425, UE5.6) ─────────────────────────────────


static constexpr int32_t   OBJS_PER_CHUNK        = 65536;
// Fallback only. The real entry size is measured at run time (ObjectItemStride):
// this build's entries are 0x20 bytes, not 0x18.
static constexpr int32_t   FUOBJITEM_SIZE        = 0x18;

// GUObjectArray offsets (FUObjectArray → FChunkedFixedUObjectArray ObjObjects):
static constexpr uint32_t OFF_OBJS_PTR           = 0x10;   // FUObjectItem** Objects
static constexpr uint32_t OFF_OBJS_NUM           = 0x24;   // int32 NumElements

// UObject offsets:
static constexpr uint32_t OFF_OBJ_CLASS          = 0x10;   // UClass* ClassPrivate
static constexpr uint32_t OFF_OBJ_FNAME_IDX      = 0x18;   // int32 ComparisonIndex (FName.ComparisonIndex)
// Standard base-UObject layout — immediately follows
// NamePrivate (ComparisonIndex@0x18 + Number@0x1C = 8 bytes). Not
// independently re-confirmed against this project's own dump the way
// OFF_OBJ_CLASS/OFF_OBJ_FNAME_IDX were (see FNameMatchesASCIIOnClass's
// header comment) — standard Epic layout, different confidence tier.
static constexpr uint32_t OFF_OBJ_OUTER          = 0x20;   // UObject* OuterPrivate

// UFunction offsets (extends UObject):
static constexpr uint32_t OFF_FUNC_FLAGS         = 0xB0;   // uint32 FunctionFlags
static constexpr uint32_t OFF_FUNC_NATIVE        = 0xD8;   // void* Func (native body) — HOOK TARGET

static constexpr uint32_t FUNC_NATIVE            = 0x000400u;
static constexpr uint32_t FUNC_BP_EVENT          = 0x08000000u;
static constexpr uint32_t FUNC_NET               = 0x00400000u;
static constexpr uint32_t FUNC_NET_SERVER        = 0x00200000u;
static constexpr uint32_t FUNC_NET_CLIENT        = 0x00100000u;

// Mask for quick UFunction candidate check (any of these bits → could be UFunction):
static constexpr uint32_t FUNC_CANDIDATE_MASK   =
    FUNC_NATIVE | FUNC_BP_EVENT | FUNC_NET | FUNC_NET_SERVER | FUNC_NET_CLIENT | 0x80000000u;

// ── FName string helper ────────────────────────────────────────────────────────

struct UE_FName   { int32_t Idx; int32_t Number; };
struct UE_FString { wchar_t* Data; int32_t Num; int32_t Max; };

// Function pointer for FName::AppendString (or equivalent ToString variant).
// Sig: void __fastcall(const UE_FName* this, UE_FString* out)
// Memory from this call is leaked — only called during one-time init scan.
typedef void(__fastcall* FNameToStr_t)(const UE_FName*, UE_FString*);

static FNameToStr_t s_fnameToStr = nullptr;

// Call FName::AppendString and compare against target narrow ASCII name.
// Returns true on match. Leaks the tiny FString.Data allocation (init-time only).
static bool FNameMatchesASCII(uint32_t compIdx, const char* target)
{
    if (!s_fnameToStr || !target) return false;

    UE_FName   name = { (int32_t)compIdx, 0 };
    UE_FString str  = {};

    __try {
        s_fnameToStr(&name, &str);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (!str.Data || str.Num <= 1) return false;  // Num includes null terminator

    // Compare wchar_t data against narrow ASCII target (names are ASCII identifiers)
    size_t tlen = strlen(target);
    if ((size_t)(str.Num - 1) != tlen) return false;

    for (size_t i = 0; i < tlen; ++i)
        if ((char)str.Data[i] != target[i]) return false;

    return true;
    // str.Data leaked (tiny allocation, one-time init scan)
}

// Same comparison as FNameMatchesASCII, but only against the first
// strlen(prefix) characters — used to exclude a class's CDO (always named
// "Default__<ClassName>") when looking for a LIVE instance instead.
static bool FNameStartsWithASCII(uint32_t compIdx, const char* prefix)
{
    if (!s_fnameToStr || !prefix) return false;

    UE_FName   name = { (int32_t)compIdx, 0 };
    UE_FString str  = {};

    __try {
        s_fnameToStr(&name, &str);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (!str.Data || str.Num <= 1) return false;

    size_t plen = strlen(prefix);
    if ((size_t)(str.Num - 1) < plen) return false;

    for (size_t i = 0; i < plen; ++i)
        if ((char)str.Data[i] != prefix[i]) return false;

    return true;
}

// Owner-class-qualified FName match. Reads objAddr's
// UObject::OuterPrivate (standard base-UObject layout: immediately follows
// NamePrivate — OFF_OBJ_OUTER=0x20, following the same
// ClassPrivate@0x10/NamePrivate@0x18 sequence already confirmed elsewhere
// in this file) and checks THAT object's own FName against ownerClassName,
// in addition to objAddr's own FName against target. Needed only for names
// that collide across multiple owning classes (currently just SetHealth —
// see ScanResults::fnameIdx_SetHealthChar).
// Confidence note: OFF_OBJ_OUTER is standard Epic UObject layout, not
// independently re-confirmed against THIS project's own dump the way
// OFF_OBJ_CLASS/OFF_OBJ_FNAME_IDX were — high confidence (this layout is
// essentially never customized by a licensee) but a different sourcing
// tier, flagged per this project's own convention.
static bool FNameMatchesASCIIOnClass(uintptr_t objAddr, uint32_t nameIdx,
                            const char* target, const char* ownerClassName)
{
    if (!FNameMatchesASCII(nameIdx, target)) return false;

    uintptr_t outer = 0;
    if (!mem::safeRead(objAddr + OFF_OBJ_OUTER, outer) || !outer) return false;

    uint32_t outerNameIdx = 0;
    if (!mem::safeRead(outer + OFF_OBJ_FNAME_IDX, outerNameIdx) || !outerNameIdx) return false;

    return FNameMatchesASCII(outerNameIdx, ownerClassName);
}

// ── PE Timestamp ──────────────────────────────────────────────────────────────

uint32_t OffsetScanner::ReadPETimestamp(uintptr_t imageBase)
{
    if (!imageBase) return 0;
    if (IsBadReadPtr(reinterpret_cast<const void*>(imageBase), 0x40)) return 0;

    // DOS header
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(imageBase);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;

    uintptr_t ntAddr = imageBase + static_cast<uint32_t>(dos->e_lfanew);
    if (IsBadReadPtr(reinterpret_cast<const void*>(ntAddr), sizeof(IMAGE_NT_HEADERS64)))
        return 0;

    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(ntAddr);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

    return nt->FileHeader.TimeDateStamp;
}

// ── GUObjectArray iteration ────────────────────────────────────────────────────

// Scan context passed to the visitor lambda
struct ScanCtx {
    uintptr_t imageBase;
    ScanResults* results;
    int found; // count of successfully identified native body addresses
};

static void ObjectVisitor(uintptr_t objAddr, void* ctx)
{
    auto* sc = static_cast<ScanCtx*>(ctx);

    // Read FName.ComparisonIndex at +0x18 — cheap, valid on EVERY UObject
    // (functions and classes alike), unlike the FunctionFlags read below
    // which only means something on a UFunction.
    uint32_t nameIdxEarly = 0;
    if (!mem::safeRead(objAddr + OFF_OBJ_FNAME_IDX, nameIdxEarly) || !nameIdxEarly) return;
    if (!s_fnameToStr) return;

    // BP_AdminPawn_C is a UClass, not a UFunction — it will not
    // pass the FunctionFlags candidate filter below (that offset means
    // something different on a UClass and will read garbage), so this
    // check must happen BEFORE the FUNC_CANDIDATE_MASK filter, against
    // every object's own FName unconditionally.
    if (!sc->results->fnameIdx_AdminPawnClass &&
        FNameMatchesASCII(nameIdxEarly, "BP_AdminPawn_C"))
    {
        sc->results->fnameIdx_AdminPawnClass = nameIdxEarly;
        sc->results->adminPawnClassObj       = objAddr;
        LOG_DIAG("Found BP_AdminPawn_C class object — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdxEarly, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        // Do not return — a class object failing every remaining
        // FNameMatchesASCII check below is harmless; fall through so the
        // shared candidate-filter logic doesn't need duplicating.
    }

    // Default__TISaveManager is a
    // regular UObject instance (the CDO), not a UFunction — same reasoning
    // as BP_AdminPawn_C above, must be checked before the FUNC_CANDIDATE_MASK
    // filter.
    if (!sc->results->fnameIdx_SaveManagerCDO &&
        FNameMatchesASCII(nameIdxEarly, "Default__TISaveManager"))
    {
        sc->results->fnameIdx_SaveManagerCDO = nameIdxEarly;
        sc->results->saveManagerCDO          = objAddr;
        LOG_DIAG("Found Default__TISaveManager CDO — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdxEarly, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        // Fall through, same reasoning as the BP_AdminPawn_C block above.
    }

    // [Admin free-cam crash] The NATIVE TIDinosaurBase/TICharacterBase
    // UClass objects — see ScanResults::dinosaurBaseClassObj for why these
    // replace the BP_AdminPawn_C deny-list as the actual gate on
    // dino-offset reads. Same "UClass is a UObject named after its class,
    // must be matched before the FUNC_CANDIDATE_MASK filter" pattern as
    // BP_AdminPawn_C above. Both are needed: TIDinosaurBase is what
    // ClassifyPawn matches against, and the pair TIDinosaurBase ->
    // TICharacterBase is the known-good edge CalibrateSuperStructOffset
    // solves for.
    if (!sc->results->fnameIdx_DinosaurBaseClass &&
        FNameMatchesASCII(nameIdxEarly, "TIDinosaurBase"))
    {
        sc->results->fnameIdx_DinosaurBaseClass = nameIdxEarly;
        sc->results->dinosaurBaseClassObj       = objAddr;
        LOG_DIAG("Found TIDinosaurBase class object — FName idx=%u obj=0x%llX",
                  nameIdxEarly, (unsigned long long)objAddr);
        ++sc->found;
    }

    if (!sc->results->fnameIdx_CharacterBaseClass &&
        FNameMatchesASCII(nameIdxEarly, "TICharacterBase"))
    {
        sc->results->fnameIdx_CharacterBaseClass = nameIdxEarly;
        sc->results->characterBaseClassObj       = objAddr;
        LOG_DIAG("Found TICharacterBase class object — FName idx=%u obj=0x%llX",
                  nameIdxEarly, (unsigned long long)objAddr);
        ++sc->found;
    }

    // [Map zones] Native TIEdibleSpawner class — see its ScanResults field.
    if (!sc->results->fnameIdx_EdibleSpawnerClass &&
        FNameMatchesASCII(nameIdxEarly, "TIEdibleSpawner"))
    {
        sc->results->fnameIdx_EdibleSpawnerClass = nameIdxEarly;
        sc->results->edibleSpawnerClassObj       = objAddr;
        LOG_DIAG("Found TIEdibleSpawner class object — FName idx=%u obj=0x%llX",
                  nameIdxEarly, (unsigned long long)objAddr);
        ++sc->found;
    }

    // BP_SurvivalGameMode_C — the class object itself
    // (a UClass is a UObject named after the class it describes, same
    // pattern as BP_AdminPawn_C above). Must be found before the live
    // INSTANCE match below can compare against it.
    if (!sc->results->fnameIdx_SurvivalGameModeClass &&
        FNameMatchesASCII(nameIdxEarly, "BP_SurvivalGameMode_C"))
    {
        sc->results->fnameIdx_SurvivalGameModeClass = nameIdxEarly;
        sc->results->survivalGameModeClassObj       = objAddr;
        LOG_DIAG("Found BP_SurvivalGameMode_C class object — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdxEarly, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
    }

    // Live BP_SurvivalGameMode_C INSTANCE (not its CDO) —
    // see ScanResults::gameModeInstance for the full rationale. Relies on
    // survivalGameModeClassObj already being resolved, which is safe in a
    // single forward pass: a UClass object is always allocated before any
    // instance of it can exist, so it will always be visited first walking
    // GUObjectArray in allocation order.
    if (!sc->results->gameModeInstance && sc->results->survivalGameModeClassObj)
    {
        uintptr_t classPrivate = 0;
        if (mem::safeRead(objAddr + OFF_OBJ_CLASS, classPrivate) &&
            classPrivate == sc->results->survivalGameModeClassObj &&
            !FNameStartsWithASCII(nameIdxEarly, "Default__"))
        {
            sc->results->gameModeInstance = objAddr;
            LOG_DIAG("Found live BP_SurvivalGameMode_C instance — obj=0x%llX (RVA=0x%llX)",
                      (unsigned long long)objAddr,
                      (unsigned long long)(objAddr - sc->imageBase));
            ++sc->found;
        }
    }

    // Read FunctionFlags at +0xB0 — quick candidate filter
    uint32_t funcFlags = 0;
    if (!mem::safeRead(objAddr + OFF_FUNC_FLAGS, funcFlags)) return;
    if (!(funcFlags & FUNC_CANDIDATE_MASK)) return;

    // Unchanged from before this edit — every reference below still uses
    // the local name `nameIdx`.
    uint32_t nameIdx = nameIdxEarly;

    // ── Match each target by FName string, capturing its NATIVE BODY ADDRESS ──
    // Every target below needs its own independent MinHook install — there is
    // no shared ProcessEvent-style dispatch point on this engine fork. We
    // therefore read UFunction+0xD8 (the native body pointer) for every match,
    // not just SetAdminCred.

    if (!sc->results->fnameIdx_SetAdminCred && FNameMatchesASCII(nameIdx, "SetAdminCred"))
    {
        uintptr_t nativeBody = 0;
        mem::safeRead(objAddr + OFF_FUNC_NATIVE, nativeBody);
        sc->results->fnameIdx_SetAdminCred = nameIdx;
        sc->results->setAdminCredBody      = nativeBody;
        // [Logging rework] Technical resolution detail — DIAG, not BASIC.
        LOG_DIAG("Found SetAdminCred UFunction — FName idx=%u body=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)nativeBody,
                  (unsigned long long)(nativeBody ? nativeBody - sc->imageBase : 0));
        if (nativeBody) ++sc->found;
        return;
    }

    if (!sc->results->fnameIdx_UpdateChat && FNameMatchesASCII(nameIdx, "UpdateChat"))
    {
        uintptr_t nativeBody = 0;
        mem::safeRead(objAddr + OFF_FUNC_NATIVE, nativeBody);
        sc->results->fnameIdx_UpdateChat = nameIdx;
        sc->results->updateChatBody      = nativeBody;
        LOG_DIAG("Found UpdateChat UFunction — FName idx=%u body=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)nativeBody,
                  (unsigned long long)(nativeBody ? nativeBody - sc->imageBase : 0));
        if (nativeBody) ++sc->found;
        return;
    }
    if (!sc->results->fnameIdx_GetChatMsg && FNameMatchesASCII(nameIdx, "GetChatMessage"))
    {
        uintptr_t nativeBody = 0;
        mem::safeRead(objAddr + OFF_FUNC_NATIVE, nativeBody);
        sc->results->fnameIdx_GetChatMsg = nameIdx;
        sc->results->getChatMessageBody  = nativeBody;
        LOG_DIAG("Found GetChatMessage UFunction — FName idx=%u body=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)nativeBody,
                  (unsigned long long)(nativeBody ? nativeBody - sc->imageBase : 0));
        if (nativeBody) ++sc->found;
        return;
    }

    // TISaveManager:GetCharacterData.
    // Matched by FName alone, same convention as every other target above.
    // getCharacterDataBody (the native body / Func pointer) is kept purely
    // for diagnostics now — this function is CALLED via ProcessEvent, not
    // hooked, so getCharacterDataFuncObj (the UFunction object itself) is
    // the one that actually matters going forward.
    if (!sc->results->fnameIdx_GetCharacterData && FNameMatchesASCII(nameIdx, "GetCharacterData"))
    {
        uintptr_t nativeBody = 0;
        mem::safeRead(objAddr + OFF_FUNC_NATIVE, nativeBody);
        sc->results->fnameIdx_GetCharacterData = nameIdx;
        sc->results->getCharacterDataBody      = nativeBody;
        sc->results->getCharacterDataFuncObj   = objAddr;
        LOG_DIAG("Found GetCharacterData UFunction — FName idx=%u obj=0x%llX body=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr, (unsigned long long)nativeBody,
                  (unsigned long long)(nativeBody ? nativeBody - sc->imageBase : 0));
        if (objAddr) ++sc->found;
        return;
    }
    // [Save-string investigation] Both plain ProcessEvent-callable
    // UFunctions, same pattern as GetCharacterData above — see
    // ScanResults::fnameIdx_StringToPlayerData for the rationale.
    if (!sc->results->fnameIdx_StringToPlayerData && FNameMatchesASCII(nameIdx, "StringToPlayerData"))
    {
        sc->results->fnameIdx_StringToPlayerData = nameIdx;
        sc->results->stringToPlayerDataFuncObj   = objAddr;
        LOG_DIAG("Found StringToPlayerData UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        return;
    }
    if (!sc->results->fnameIdx_PlayerDataToString && FNameMatchesASCII(nameIdx, "PlayerDataToString"))
    {
        sc->results->fnameIdx_PlayerDataToString = nameIdx;
        sc->results->playerDataToStringFuncObj   = objAddr;
        LOG_DIAG("Found PlayerDataToString UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        return;
    }
    // [AddSpawnRequest SEH investigation, Key/SaveKeys lead] Same CDO,
    // same ProcessEvent-callable pattern as StringToPlayerData/
    // PlayerDataToString above — see ScanResults::fnameIdx_LoadPlayer.
    if (!sc->results->fnameIdx_LoadPlayer && FNameMatchesASCII(nameIdx, "LoadPlayer"))
    {
        sc->results->fnameIdx_LoadPlayer = nameIdx;
        sc->results->loadPlayerFuncObj   = objAddr;
        LOG_DIAG("Found LoadPlayer UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        return;
    }
    // Same scan technique as
    // TryToRespawn/AddSpawnRequest below — see ScanResults::fnameIdx_RequestRespawn.
    if (!sc->results->fnameIdx_RequestRespawn && FNameMatchesASCII(nameIdx, "RequestRespawn"))
    {
        sc->results->fnameIdx_RequestRespawn = nameIdx;
        sc->results->requestRespawnFuncObj   = objAddr;
        // FText ground-truth capture: also grab the native body
        // (UFunction+0xD8) at this same match — see ScanResults::requestRespawnBody's
        // own comment. Read unconditionally alongside the ProcessEvent-callable
        // object address; either or both may end up used depending on which
        // approach (calling vs. observing) is active.
        uintptr_t nativeBody = 0;
        mem::safeRead(objAddr + OFF_FUNC_NATIVE, nativeBody);
        sc->results->requestRespawnBody = nativeBody;
        LOG_DIAG("Found RequestRespawn UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX) "
                  "nativeBody=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase),
                  (unsigned long long)nativeBody,
                  (unsigned long long)(nativeBody ? nativeBody - sc->imageBase : 0));
        ++sc->found;
        return;
    }
    // K2_OnLogout — best-effort/exploratory secondary disconnect
    // signal. Matches the FIRST UFunction named "K2_OnLogout" encountered in
    // GUObjectArray, which in practice will be whichever game-mode class's
    // override is loaded (ATIGameModeBase's, if it overrides it, or the
    // engine base AGameModeBase's declaration otherwise). Not finding it is
    // expected/acceptable — see ScanResults::k2OnLogoutBody comment.
    if (!sc->results->fnameIdx_K2OnLogout && FNameMatchesASCII(nameIdx, "K2_OnLogout"))
    {
        uintptr_t nativeBody = 0;
        mem::safeRead(objAddr + OFF_FUNC_NATIVE, nativeBody);
        sc->results->fnameIdx_K2OnLogout = nameIdx;
        sc->results->k2OnLogoutBody      = nativeBody;
        LOG_DIAG("Found K2_OnLogout UFunction — FName idx=%u body=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)nativeBody,
                  (unsigned long long)(nativeBody ? nativeBody - sc->imageBase : 0));
        if (nativeBody) ++sc->found;
        return;
    }

    // ServerUpdateCamera / GetPlayerViewPoint / GetCameraRotation / GetCameraLocation
    // — REMOVED (dead camera code). ETUM camera orientation is read directly
    // from AController::ControlRotation (mod_heartbeat.cpp); no camera-manager
    // UFunction is hooked or called any more.

    // Conv_TextToString — we CALL this one ourselves via the real
    // ProcessEvent (see mod_chat_hook.cpp), so we store the UFunction OBJECT
    // address (objAddr) here, not its native body pointer. A hit is still
    // counted in sc->found for the resolution-count log, but callers check
    // convTextToStringFuncObj directly.
    if (!sc->results->fnameIdx_ConvTextToString && FNameMatchesASCII(nameIdx, "Conv_TextToString"))
    {
        sc->results->fnameIdx_ConvTextToString = nameIdx;
        sc->results->convTextToStringFuncObj   = objAddr;
        LOG_DIAG("Found Conv_TextToString UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        return;
    }

    // Conv_StringToText — same
    // resolution convention as Conv_TextToString above (UFunction OBJECT
    // address, called ourselves via ProcessEvent, not hooked).
    if (!sc->results->fnameIdx_ConvStringToText && FNameMatchesASCII(nameIdx, "Conv_StringToText"))
    {
        sc->results->fnameIdx_ConvStringToText = nameIdx;
        sc->results->convStringToTextFuncObj   = objAddr;
        LOG_DIAG("Found Conv_StringToText UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        return;
    }

    // TIPlayerController::ClientShowNotification —
    // same resolution convention as Conv_StringToText above (UFunction
    // OBJECT address, called ourselves via ProcessEvent, not hooked). See
    // mod_offset_scanner.h's own field comment for why the context object
    // at the call site has to be the specific player's PlayerController,
    // unlike Conv_StringToText/Conv_TextToString.
    if (!sc->results->fnameIdx_ClientShowNotification && FNameMatchesASCII(nameIdx, "ClientShowNotification"))
    {
        sc->results->fnameIdx_ClientShowNotification = nameIdx;
        sc->results->clientShowNotificationFuncObj   = objAddr;
        LOG_DIAG("Found ClientShowNotification UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        return;
    }

    // TIGameModeBase::TryToRespawn / AddSpawnRequest — both
    // CALLED via ProcessEvent (same convention as GetCharacterData /
    // Conv_TextToString above), so we store the UFunction OBJECT address,
    // not a native body pointer. Both names are unique in the dump.
    if (!sc->results->fnameIdx_TryToRespawn && FNameMatchesASCII(nameIdx, "TryToRespawn"))
    {
        sc->results->fnameIdx_TryToRespawn = nameIdx;
        sc->results->tryToRespawnFuncObj   = objAddr;
        LOG_DIAG("Found TryToRespawn UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        return;
    }
    if (!sc->results->fnameIdx_AddSpawnRequest && FNameMatchesASCII(nameIdx, "AddSpawnRequest"))
    {
        sc->results->fnameIdx_AddSpawnRequest = nameIdx;
        sc->results->addSpawnRequestFuncObj   = objAddr;
        // [ZoneName/CustomizerVtable capture, request #1] Also grab the
        // native body here — see ScanResults::addSpawnRequestBody's own
        // comment. Read unconditionally alongside the ProcessEvent-callable
        // object address, same as RequestRespawn's own scan block above.
        uintptr_t nativeBody = 0;
        mem::safeRead(objAddr + OFF_FUNC_NATIVE, nativeBody);
        sc->results->addSpawnRequestBody = nativeBody;
        LOG_DIAG("Found AddSpawnRequest UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX) "
                  "nativeBody=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase),
                  (unsigned long long)nativeBody,
                  (unsigned long long)(nativeBody ? nativeBody - sc->imageBase : 0));
        ++sc->found;
        return;
    }
    // TICharacterBase::SetHealth — collides by name with
    // TIGameModeBase::SetHealth (a different admin-broadcast RPC, wrong
    // signature). Owner-class-qualified: only accepted when this
    // UFunction's Outer is TICharacterBase. See ScanResults::
    // fnameIdx_SetHealthChar and FNameMatchesASCIIOnClass's header comment.
    if (!sc->results->fnameIdx_SetHealthChar &&
        FNameMatchesASCIIOnClass(objAddr, nameIdx, "SetHealth", "TICharacterBase"))
    {
        sc->results->fnameIdx_SetHealthChar = nameIdx;
        sc->results->setHealthCharFuncObj   = objAddr;
        LOG_DIAG("Found TICharacterBase::SetHealth UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        return;
    }
    // Owner-qualified: the colliding name belongs to the ENGINE
    // (UGameplayStatics::ApplyDamage), so it is present on every build.
    if (!sc->results->fnameIdx_ApplyDamage &&
        FNameMatchesASCIIOnClass(objAddr, nameIdx, "ApplyDamage", "TICharacterBase"))
    {
        sc->results->fnameIdx_ApplyDamage = nameIdx;
        uintptr_t nativeBody = 0;
        mem::safeRead(objAddr + OFF_FUNC_NATIVE, nativeBody);
        sc->results->applyDamageBody = nativeBody;
        LOG_DIAG("Found TICharacterBase::ApplyDamage UFunction — FName idx=%u nativeBody=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)nativeBody,
                  (unsigned long long)(nativeBody ? nativeBody - sc->imageBase : 0));
        ++sc->found;
        return;
    }
    if (!sc->results->fnameIdx_DestroyCorpse && FNameMatchesASCII(nameIdx, "DestroyCorpse"))
    {
        sc->results->fnameIdx_DestroyCorpse = nameIdx;
        sc->results->destroyCorpseFuncObj   = objAddr;
        LOG_DIAG("Found DestroyCorpse UFunction — FName idx=%u obj=0x%llX (RVA=0x%llX)",
                  nameIdx, (unsigned long long)objAddr,
                  (unsigned long long)(objAddr - sc->imageBase));
        ++sc->found;
        return;
    }
}

// ── GUObjectArray iterator ────────────────────────────────────────────────────

// ── Entry size of GUObjectArray ───────────────────────────────────────────────
// Each slot of the array holds one FUObjectItem, and the size of that struct is
// not fixed: this build's entries are 0x20 bytes. Walking with the wrong size lands
// on the wrong bytes, and a wrong size of 0x18 against a real 0x20 reads valid
// objects for only one slot in four, so most classes and functions are simply
// never seen.
//
// The size is measured instead of assumed. Every UObject stores its own slot number
// (InternalIndex, 4 bytes at +0x0C), so the right size is the one for which reading
// slot i gives an object whose InternalIndex is i. Several sizes are tried against
// the first slots of the first chunk, and the one that matches the most wins.
int32_t OffsetScanner::ObjectItemStride(uintptr_t imageBase)
{
    static int32_t s_stride = 0;
    if (s_stride) return s_stride;

    uintptr_t guObjArr = imageBase + g_cfg.offsets.rva_GObjects;

    uintptr_t chunksTablePtr = 0, chunk0 = 0;
    int32_t   numElems = 0;
    if (!mem::safeRead(guObjArr + OFF_OBJS_PTR, chunksTablePtr) || !chunksTablePtr ||
        !mem::safeRead(guObjArr + OFF_OBJS_NUM, numElems) || numElems <= 0 ||
        !mem::safeRead(chunksTablePtr, chunk0) || !chunk0)
    {
        return FUOBJITEM_SIZE;
    }

    static const int32_t kCandidates[] = { 0x18, 0x20, 0x28, 0x30, 0x10, 0x38, 0x40 };
    const int32_t sampleCount = numElems < 4096 ? numElems : 4096;

    int32_t bestStride = 0;
    int     bestHits   = 0;
    for (int32_t cand : kCandidates)
    {
        int hits = 0;
        for (int32_t i = 1; i < sampleCount; ++i)
        {
            uintptr_t objPtr = 0;
            if (!mem::safeRead(chunk0 + (uintptr_t)i * (uintptr_t)cand, objPtr) || !objPtr) continue;
            int32_t internalIndex = -1;
            if (!mem::safeRead(objPtr + 0x0C, internalIndex)) continue;
            if (internalIndex == i) ++hits;
        }
        if (hits > bestHits) { bestHits = hits; bestStride = cand; }
    }

    // A real array matches on nearly every filled slot. A handful of hits would
    // be coincidence, so refuse to trust it.
    if (bestHits < 64)
    {
        LOG_WARN("GUObjectArray entry size could not be measured (best guess 0x%X matched %d of %d "
                 "sampled slots). Using 0x%X; the object scan may miss most objects.",
                 (unsigned)bestStride, bestHits, sampleCount, (unsigned)FUOBJITEM_SIZE);
        return FUOBJITEM_SIZE;
    }

    s_stride = bestStride;
    LOG_DIAG("GUObjectArray entry size is 0x%X (%d of %d sampled slots matched their own index).",
             (unsigned)bestStride, bestHits, sampleCount);
    return s_stride;
}

int OffsetScanner::IterateObjects(uintptr_t imageBase,
                                  void (*visitor)(uintptr_t, void*),
                                  void* ctx)
{
    uintptr_t guObjArr = imageBase + g_cfg.offsets.rva_GObjects;

    // FChunkedFixedUObjectArray.Objects (FUObjectItem**) at guObjArr + 0x10
    uintptr_t chunksTablePtr = 0;
    if (!mem::safeRead(guObjArr + OFF_OBJS_PTR, chunksTablePtr) || !chunksTablePtr)
    {
        LOG_WARN("IterateObjects: GUObjectArray.ObjObjects.Objects is null");
        return 0;
    }

    int32_t numElems = 0;
    if (!mem::safeRead(guObjArr + OFF_OBJS_NUM, numElems) || numElems <= 0)
    {
        LOG_WARN("IterateObjects: NumElements=%d (invalid)", numElems);
        return 0;
    }

    LOG_DIAG("IterateObjects: scanning %d objects from 0x%llX",
             numElems, (unsigned long long)guObjArr);

    const int32_t itemStride = ObjectItemStride(imageBase);

    int visited = 0;
    for (int32_t i = 0; i < numElems; ++i)
    {
        int32_t chunkIdx  = i / OBJS_PER_CHUNK;
        int32_t inChunk   = i % OBJS_PER_CHUNK;

        uintptr_t chunkPtr = 0;
        if (!mem::safeRead(chunksTablePtr + chunkIdx * sizeof(uintptr_t), chunkPtr) || !chunkPtr)
            continue;

        uintptr_t itemAddr = chunkPtr + (uintptr_t)inChunk * (uintptr_t)itemStride;
        uintptr_t objPtr   = 0;
        if (!mem::safeRead(itemAddr, objPtr) || !objPtr) continue;

        visitor(objPtr, ctx);
        ++visited;
    }

    return visited;
}

// ── SuperStruct offset calibration ───────────────────────────────────────────
// [Admin free-cam crash] ClassifyPawn needs exactly one piece of UClass
// layout: where UStruct::SuperStruct sits. Rather than hardcode it (it has
// moved between UE5 point releases, and this project has already been bitten
// before by offsets drifting under it), derive it from a fact we
// already know to be true: TIDinosaurBase's SuperStruct IS TICharacterBase.
// Scan the plausible range for the slot holding that exact pointer.
//
// A stray pointer field elsewhere in UClass could in principle also happen to
// equal characterBaseClassObj, so a candidate is only accepted if walking the
// chain from it also TERMINATES — a real SuperStruct chain reaches a null
// (Object's own SuperStruct) within a handful of steps, whereas a coincidental
// match will almost always wander into non-pointer data and fail the read or
// run past the step limit.
static void CalibrateSuperStructOffset(ScanResults& results)
{
    results.structSuperStructOffset = 0;

    if (!results.dinosaurBaseClassObj || !results.characterBaseClassObj) {
        // WARN, not DIAG. When this fails, the class-based admin-free-cam
        // guard is inactive for the whole session and callers fall back to
        // the BP_AdminPawn_C deny-list — which is the arrangement that
        // crashed the server in the first place. That must not be a line
        // an operator only sees if they happen to be running at debug
        // level 2.
        LOG_WARN("CalibrateSuperStructOffset: skipped — TIDinosaurBase=0x%llX "
                 "TICharacterBase=0x%llX (need both). ClassifyPawn will report "
                 "Unknown for every pawn this session.",
                 (unsigned long long)results.dinosaurBaseClassObj,
                 (unsigned long long)results.characterBaseClassObj);
        return;
    }

    // UObject is 0x28 and UField adds Next, so SuperStruct cannot precede
    // 0x30 on any UE5 layout; 0x80 is generous headroom above every variant
    // seen in practice.
    constexpr uint32_t kMinOff = 0x30, kMaxOff = 0x80;
    constexpr int kMaxChainDepth = 24;

    for (uint32_t off = kMinOff; off <= kMaxOff; off += 8)
    {
        uintptr_t super = 0;
        if (!mem::safeRead(results.dinosaurBaseClassObj + off, super)) continue;
        if (super != results.characterBaseClassObj) continue;

        // Candidate found — verify the chain terminates rather than
        // wandering.
        uintptr_t cur = results.characterBaseClassObj;
        bool terminated = false;
        for (int depth = 0; depth < kMaxChainDepth; ++depth)
        {
            uintptr_t next = 0;
            if (!mem::safeRead(cur + off, next)) break;
            if (!next) { terminated = true; break; }
            if (next == cur) break; // self-referential — not a real chain
            cur = next;
        }

        if (!terminated) {
            LOG_DIAG("CalibrateSuperStructOffset: offset 0x%X matched TIDinosaurBase->"
                     "TICharacterBase but its chain did not terminate — treating as a "
                     "coincidental match and continuing.", off);
            continue;
        }

        results.structSuperStructOffset = off;
        LOG_DIAG("CalibrateSuperStructOffset: UStruct::SuperStruct resolved to 0x%X "
                  "(TIDinosaurBase 0x%llX -> TICharacterBase 0x%llX, chain terminates) — "
                  "admin free-cam / non-dinosaur pawns will now be excluded by class, "
                  "not by name.",
                  off,
                  (unsigned long long)results.dinosaurBaseClassObj,
                  (unsigned long long)results.characterBaseClassObj);
        return;
    }

    LOG_WARN("CalibrateSuperStructOffset: no SuperStruct offset in [0x%X,0x%X] maps "
             "TIDinosaurBase to TICharacterBase — ClassifyPawn will report Unknown "
             "and callers fall back to the (less reliable) BP_AdminPawn_C check. "
             "This is worth investigating: it usually means UClass layout moved.",
             kMinOff, kMaxOff);
}

bool OffsetScanner::IsInstanceOf(uintptr_t obj, uintptr_t wantedClass)
{
    if (!obj || !wantedClass) return false;
    const ScanResults& r = g_scanResults;
    if (!r.structSuperStructOffset) return false;

    uintptr_t cls = 0;
    if (!mem::safeRead(obj + g_cfg.offsets.obj_ClassPrivate, cls) || !cls) return false;

    constexpr int kMaxChainDepth = 24;
    for (int depth = 0; depth < kMaxChainDepth && cls; ++depth)
    {
        if (cls == wantedClass) return true;
        uintptr_t super = 0;
        if (!mem::safeRead(cls + r.structSuperStructOffset, super)) return false;
        if (super == cls) return false;
        cls = super;
    }
    return false;
}

OffsetScanner::PawnKind OffsetScanner::ClassifyPawn(uintptr_t pawn)
{
    if (!pawn) return PawnKind::NotDinosaur;

    const ScanResults& r = g_scanResults;
    if (!r.dinosaurBaseClassObj || !r.structSuperStructOffset)
        return PawnKind::Unknown;

    uintptr_t cls = 0;
    if (!mem::safeRead(pawn + g_cfg.offsets.obj_ClassPrivate, cls) || !cls)
        return PawnKind::Unknown;

    // Blueprint species classes sit a couple of links below TIDinosaurBase,
    // so this genuinely needs to walk rather than compare once. Depth-capped
    // so a corrupt/garbage chain can't spin.
    constexpr int kMaxChainDepth = 24;
    for (int depth = 0; depth < kMaxChainDepth && cls; ++depth)
    {
        if (cls == r.dinosaurBaseClassObj) return PawnKind::Dinosaur;
        uintptr_t super = 0;
        if (!mem::safeRead(cls + r.structSuperStructOffset, super))
            return PawnKind::Unknown; // couldn't finish the walk — don't guess
        if (super == cls) return PawnKind::Unknown;
        cls = super;
    }

    // Walked a complete, readable chain to its root without finding
    // TIDinosaurBase — this is a definite "no", not an inconclusive one.
    return PawnKind::NotDinosaur;
}

// ── Native body discovery scan ───────────────────────────────────────────────

// ── Scan diagnostics ──────────────────────────────────────────────────────────
// Some targets that a UE4SS dump shows are present are not found by the scan
// above. This pass is here to show why. It walks the object array again and logs,
// at DIAG level only:
//   - the array's own bookkeeping, to check the layout this file assumes,
//   - how many slots are filled in each 8192-slot block,
//   - every object whose name merely CONTAINS one of the names below (ignoring
//     case), with its exact name, class, outer and function fields.
// A name that is missing here has no visible object. A name that shows up with a
// different exact spelling is a matching problem instead. The names that resolve
// fine are listed too, so their lines can be compared with the missing ones.

// Plain char buffers only: this function uses __try, which cannot be combined
// with objects that need unwinding (such as std::string) in the same function.
static bool FNameToAscii(uint32_t compIdx, int32_t number, char* out, size_t outSize)
{
    if (!out || outSize < 2) return false;
    out[0] = '\0';
    if (!s_fnameToStr) return false;

    UE_FName   name = { (int32_t)compIdx, number };
    UE_FString str  = {};

    __try {
        s_fnameToStr(&name, &str);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (!str.Data || str.Num <= 1 || str.Num > 512) return false;

    size_t n = 0;
    for (int32_t i = 0; i < str.Num - 1 && n + 1 < outSize; ++i)
    {
        wchar_t c = str.Data[i];
        out[n++] = (c >= 32 && c < 127) ? (char)c : '?';
    }
    out[n] = '\0';
    return n > 0;
}

static void LowerInPlace(char* s)
{
    for (; *s; ++s)
        if (*s >= 'A' && *s <= 'Z') *s = (char)(*s - 'A' + 'a');
}

// Reads an object's name into out (empty string when it cannot be read).
static void ObjectNameAscii(uintptr_t objAddr, char* out, size_t outSize)
{
    out[0] = '\0';
    uint32_t idx = 0;
    int32_t  num = 0;
    if (!objAddr) return;
    if (!mem::safeRead(objAddr + OFF_OBJ_FNAME_IDX, idx) || !idx) return;
    mem::safeRead(objAddr + OFF_OBJ_FNAME_IDX + 4, num);
    FNameToAscii(idx, num, out, outSize);
}

static void ScanDiagnostics(uintptr_t imageBase, int visited)
{
    static const char* const kNames[] = {
        // Not resolved in the runs seen so far.
        "SetAdminCred", "UpdateChat", "GetChatMessage", "GetCharacterData",
        "Conv_StringToText", "TryToRespawn", "SetHealth", "ApplyDamage",
        "TICharacterBase", "TIDinosaurBase", "Default__TISaveManager",
        "LoadPlayer", "BP_SurvivalGameMode_C",
        // Resolved: listed for comparison.
        "RequestRespawn", "ClientShowNotification", "DestroyCorpse",
        "TIEdibleSpawner",
    };
    static constexpr int kNameCount = (int)(sizeof(kNames) / sizeof(kNames[0]));
    static constexpr int kMaxLinesPerName = 4;

    uintptr_t guObjArr = imageBase + g_cfg.offsets.rva_GObjects;

    uintptr_t chunksTablePtr = 0;
    int32_t numElems = 0, maxElems = 0, maxChunks = 0, numChunks = 0;
    if (!mem::safeRead(guObjArr + OFF_OBJS_PTR, chunksTablePtr) || !chunksTablePtr) return;
    if (!mem::safeRead(guObjArr + OFF_OBJS_NUM, numElems) || numElems <= 0) return;
    mem::safeRead(guObjArr + 0x20, maxElems);
    mem::safeRead(guObjArr + 0x28, maxChunks);
    mem::safeRead(guObjArr + 0x2C, numChunks);

    const int32_t itemStride = OffsetScanner::ObjectItemStride(imageBase);

    LOG_DIAG("[ScanDiag] Object array: NumElements=%d MaxElements=%d NumChunks=%d MaxChunks=%d "
             "visited=%d (non-null slots) chunkTable=0x%llX item=0x%X chunk=%d",
             numElems, maxElems, numChunks, maxChunks, visited,
             (unsigned long long)chunksTablePtr, (unsigned)itemStride, (int)OBJS_PER_CHUNK);

    int hits[kNameCount] = {};
    char lowered[kNameCount][64] = {};
    for (int n = 0; n < kNameCount; ++n)
    {
        strncpy_s(lowered[n], kNames[n], _TRUNCATE);
        LowerInPlace(lowered[n]);
    }

    static constexpr int kBlock = 8192;
    int blockFilled = 0;
    int blockStart  = 0;

    for (int32_t i = 0; i < numElems; ++i)
    {
        // Per-block fill count: shows any stretch of the array that reads as empty.
        if (i > 0 && (i % kBlock) == 0)
        {
            LOG_DIAG("[ScanDiag] slots %d-%d: %d filled", blockStart, i - 1, blockFilled);
            blockFilled = 0;
            blockStart  = i;
        }

        int32_t   chunkIdx = i / OBJS_PER_CHUNK;
        int32_t   inChunk  = i % OBJS_PER_CHUNK;
        uintptr_t chunkPtr = 0;
        if (!mem::safeRead(chunksTablePtr + chunkIdx * sizeof(uintptr_t), chunkPtr) || !chunkPtr)
            continue;
        uintptr_t objPtr = 0;
        if (!mem::safeRead(chunkPtr + (uintptr_t)inChunk * (uintptr_t)itemStride, objPtr) || !objPtr)
            continue;
        ++blockFilled;

        char name[160];
        ObjectNameAscii(objPtr, name, sizeof(name));
        if (!name[0]) continue;

        char lowerName[160];
        strncpy_s(lowerName, name, _TRUNCATE);
        LowerInPlace(lowerName);

        for (int n = 0; n < kNameCount; ++n)
        {
            if (hits[n] >= kMaxLinesPerName) continue;
            if (!strstr(lowerName, lowered[n])) continue;
            ++hits[n];

            uintptr_t classPtr = 0, outerPtr = 0, nativeBody = 0;
            uint32_t  flags = 0;
            int32_t   internalIndex = -1;
            mem::safeRead(objPtr + OFF_OBJ_CLASS, classPtr);
            mem::safeRead(objPtr + OFF_OBJ_OUTER, outerPtr);
            mem::safeRead(objPtr + OFF_FUNC_FLAGS, flags);
            mem::safeRead(objPtr + OFF_FUNC_NATIVE, nativeBody);
            mem::safeRead(objPtr + 0x0C, internalIndex);

            char className[96], outerName[96];
            ObjectNameAscii(classPtr, className, sizeof(className));
            ObjectNameAscii(outerPtr, outerName, sizeof(outerName));

            uint32_t idx = 0;
            int32_t  num = 0;
            mem::safeRead(objPtr + OFF_OBJ_FNAME_IDX, idx);
            mem::safeRead(objPtr + OFF_OBJ_FNAME_IDX + 4, num);

            LOG_DIAG("[ScanDiag] '%s' ~ slot=%d internalIndex=%d obj=0x%llX name='%s' "
                     "exact=%d idx=%u num=%d class='%s' outer='%s' flags=0x%X body=0x%llX",
                     kNames[n], (int)i, internalIndex, (unsigned long long)objPtr, name,
                     (int)(_stricmp(name, kNames[n]) == 0), idx, num,
                     className, outerName, flags, (unsigned long long)nativeBody);
        }
    }
    LOG_DIAG("[ScanDiag] slots %d-%d: %d filled", blockStart, (int)numElems - 1, blockFilled);

    for (int n = 0; n < kNameCount; ++n)
    {
        if (hits[n] == 0)
            LOG_DIAG("[ScanDiag] '%s': no object in the array has a similar name", kNames[n]);
    }
}

int OffsetScanner::FindNativeBodies(uintptr_t imageBase, ScanResults& results)
{
    // Initialise FName::AppendString pointer
    s_fnameToStr = reinterpret_cast<FNameToStr_t>(imageBase + g_cfg.offsets.rva_FNameToString);

    // The offset health report prints this and uses it to work out RVAs.
    results.imageBase = imageBase;

    ScanCtx ctx{ imageBase, &results, 0 };
    int visited = IterateObjects(imageBase, ObjectVisitor, &ctx);

    if (g_cfg.debugLevel >= 2)
        ScanDiagnostics(imageBase, visited);

    CalibrateSuperStructOffset(results);

    results.valid = (results.setAdminCredBody != 0);

    // [Logging rework] Internal resolution-count detail — DIAG, not BASIC.
    LOG_DIAG("FindNativeBodies: scanned %d objects, resolved %d targets "
        "(SetAdminCred=0x%llX UpdateChat=0x%llX GetChatMessage=0x%llX "
        "K2_OnLogout=0x%llX Conv_TextToString=0x%llX Conv_StringToText=0x%llX "
        "BP_AdminPawn_C=0x%llX GetCharacterData=0x%llX SaveManagerCDO=0x%llX)",
        visited, ctx.found,
        (unsigned long long)results.setAdminCredBody,
        (unsigned long long)results.updateChatBody,
        (unsigned long long)results.getChatMessageBody,
        (unsigned long long)results.k2OnLogoutBody,
        (unsigned long long)results.convTextToStringFuncObj,
        (unsigned long long)results.convStringToTextFuncObj,
        (unsigned long long)results.adminPawnClassObj,
        (unsigned long long)results.getCharacterDataFuncObj,
        (unsigned long long)results.saveManagerCDO);

    if (!results.getCharacterDataFuncObj || !results.saveManagerCDO)
        LOG_WARN("FindNativeBodies: GetCharacterData UFunction object and/or "
                 "the TISaveManager CDO not found — dino snapshot "
                 "capture (Track B) will not fire this session; Track A "
                 "fallback (mod_dino_restore.cpp) is unaffected.");

    if (!results.setAdminCredBody)
        LOG_ERR("FindNativeBodies: SetAdminCred native body NOT found — primary hook cannot install");
    if (!results.updateChatBody)
        LOG_WARN("FindNativeBodies: UpdateChat native body not found");
    if (!results.getChatMessageBody)
        LOG_WARN("FindNativeBodies: GetChatMessage native body not found");
    if (!results.k2OnLogoutBody)
        LOG_DIAG("FindNativeBodies: K2_OnLogout native body not found (optional, exploratory "
                 "secondary disconnect signal — log watcher remains the primary path)");
    if (!results.applyDamageBody)
        LOG_WARN("FindNativeBodies: TICharacterBase::ApplyDamage native body not found — kill "
                 "attribution falls back entirely to the server-log kill records. This is the "
                 "OWNER-QUALIFIED match, so a miss means that class's function specifically "
                 "wasn't found, not that the engine's same-named one was rejected.");
    if (!results.convTextToStringFuncObj)
        LOG_WARN("FindNativeBodies: Conv_TextToString not found — [Bug 4] chat messages will be "
                 "logged with sender/mode metadata only, no message text (see mod_chat_hook.cpp)");
    if (!results.convStringToTextFuncObj)
        LOG_WARN("FindNativeBodies: Conv_StringToText not found — ZoneName's startup seed "
                 "(SeedZoneNameObjectPtr, mod_hooks.cpp) will not run this session; falls back to "
                 "needing a live RequestRespawn/AddSpawnRequest observed first, same as before this "
                 "feature existed — not a hard failure, but admin restore before any player has "
                 "spawned yet will not have real ZoneName data");
    if (!results.adminPawnClassObj)
        LOG_DIAG("FindNativeBodies: BP_AdminPawn_C class object not found (optional) — "
                 "[Bug 9] admin free-cam pawns will be treated as normal dinosaur pawns "
                 "in the position poll until a game update/rescan resolves this");
    if (!results.tryToRespawnFuncObj || !results.addSpawnRequestFuncObj ||
        !results.setHealthCharFuncObj || !results.destroyCorpseFuncObj || !results.gameModeInstance)
        LOG_WARN("FindNativeBodies: admin restore prerequisites incomplete "
                 "(TryToRespawn=%d AddSpawnRequest=%d SetHealth(char)=%d DestroyCorpse=%d "
                 "gameModeInstance=%d) — restore-apply will be unavailable until a rescan "
                 "resolves the missing piece(s)",
                 (int)(results.tryToRespawnFuncObj != 0), (int)(results.addSpawnRequestFuncObj != 0),
                 (int)(results.setHealthCharFuncObj != 0), (int)(results.destroyCorpseFuncObj != 0),
                 (int)(results.gameModeInstance != 0));

    return ctx.found;
}

// FNameEquals stub (unused externally)
bool OffsetScanner::FNameEquals(uintptr_t imageBase, uint32_t compIdx, const char* target)
{
    (void)imageBase;
    return FNameMatchesASCII(compIdx, target);
}

// ── ResolveFNameToStringA_SEH (helper) ────────────────────────────────────────
// Separated to avoid C2712: __try cannot be used in functions with C++ objects.
// Returns true if successful, false on exception.
__declspec(noinline) static bool ResolveFNameToStringA_SEH(UE_FName* name, UE_FString* str)
{
    __try {
        s_fnameToStr(name, str);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ── ResolveFNameToStringA ────────────────────────────────────────────────────
// Public resolver — see header for the "safe only after FindNativeBodies()"
// caveat. `number` is the FName's instance number (the "_N" suffix UE
// appends for duplicate base names); 0 is the overwhelmingly common case
// and the only one any current caller needs (mutation slot FNames are
// always base names, never "_1"/"_2" duplicates).
std::string OffsetScanner::ResolveFNameToStringA(uint32_t compIdx, int32_t number)
{
    if (!s_fnameToStr || !compIdx) return {};

    UE_FName   name = { (int32_t)compIdx, number };
    UE_FString str  = {};

    if (!ResolveFNameToStringA_SEH(&name, &str)) return {};

    if (!str.Data || str.Num <= 1) return {}; // Num includes null terminator; <=1 means empty/"None"

    std::string out;
    out.reserve((size_t)(str.Num - 1));
    for (int32_t i = 0; i < str.Num - 1; ++i)
        out.push_back((char)(str.Data[i] & 0x7F));
    // str.Data leaked (tiny allocation) — same accepted tradeoff as
    // FNameMatchesASCII above; this is not a hot path (once per dino
    // snapshot, not per-tick).
    return out;
}

// ── FindObjectByShortName ────────────────────────────────────────────────────
// See this function's own
// declaration comment in mod_offset_scanner.h for the full rationale.
namespace {
    struct ShortNameCtx { const char* target; uintptr_t found; };

    void ShortNameVisitor(uintptr_t objAddr, void* ctxRaw)
    {
        auto* ctx = static_cast<ShortNameCtx*>(ctxRaw);
        if (ctx->found) return; // already found — IterateObjects has no early-exit, so just no-op the rest

        uint32_t nameIdx = 0;
        if (!mem::safeRead(objAddr + OFF_OBJ_FNAME_IDX, nameIdx) || !nameIdx) return;

        if (FNameMatchesASCII(nameIdx, ctx->target))
            ctx->found = objAddr;
    }
}

uintptr_t OffsetScanner::FindObjectByShortName(uintptr_t imageBase, const std::string& shortName)
{
    if (!s_fnameToStr || shortName.empty()) return 0;

    ShortNameCtx ctx{ shortName.c_str(), 0 };
    int visited = IterateObjects(imageBase, ShortNameVisitor, &ctx);
    LOG_DIAG("FindObjectByShortName(\"%s\"): scanned %d objects, %s",
        shortName.c_str(), visited, ctx.found ? "found" : "NOT found");
    return ctx.found;
}

} // namespace ETUM
