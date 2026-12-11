#pragma once
// ============================================================
// PURPOSE: PE timestamp verification and runtime address discovery.
//          Finds the NATIVE BODY ADDRESS of every hooked UFunction by walking
//          GUObjectArray and matching FName strings. The discovered native
//          body address (UFunction+0xD8) is what gets handed to MinHook —
//          there is no shared dispatch point on this engine fork.
//
// Notes:
//   CONFIRMED: ProcessEvent
//   hooking at RVA 0x15B2690 NEVER fires on this engine fork. The only
//   confirmed-working hook strategy is a direct MinHook inline hook on
//   each individual UFunction's native C++ body (UFunction+0xD8).
//   This means EVERY hooked function — SetAdminCred, UpdateChat,
//   GetChatMessage — needs its OWN native body hook, found
//   independently via this scanner, not a shared ProcessEvent-style
//   dispatch table. ServerUpdateCamera/camera-manager UFunctions are
//   NOT hooked or called any more — ETUM camera orientation comes
//   from AController::ControlRotation instead (see mod_heartbeat.cpp).
//   GObjects at RVA 0xA696330 → FUObjectArray for UFunction scanning.
//   This walk is purely a DISCOVERY step run once at startup to find
//   each target's native body address; it is not involved at runtime.
//   FName ComparisonIndex at UFunction+0x18 (first int32 of FName).
//   UFunction native body at UFunction+0xD8 (void* Func) — THIS is the
//   address that gets passed to MH_CreateHook for each target.
//   FunctionFlags at UFunction+0xB0 (FUNC_Native = 0x400).
//   If a native body address is ever 0 (function is Blueprint-only with
//   no native implementation, or FName not found), that hook target is
//   skipped — log a LOG_WARN and continue without it rather than fail
//   the whole startup sequence.
//   If offsets shift post-patch, re-derive via a fresh UE4SS object dump
//   (the automatic update in mod_offset_updater.h does this from a
//   UE4SS log and dump).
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

namespace ETUM {

// Results populated by OffsetScanner::FindNativeBodies().
// Every *Body field is a NATIVE BODY ADDRESS (UFunction+0xD8 contents) —
// i.e. the actual address to pass to MH_CreateHook, not a FName index.
// The *NameIdx fields are kept alongside purely for diagnostic logging
// (so we can confirm via FNameMatchesASCII which UFunction we matched).
struct ScanResults {
    uint32_t  peTimestamp            = 0;
    uintptr_t imageBase              = 0;

    // SetAdminCred — PRIMARY hook. Confirmed firing via native body hook.
    uint32_t  fnameIdx_SetAdminCred  = 0;
    uintptr_t setAdminCredBody       = 0;

    // Chat hooks — EACH gets its own independent native body hook (per the
    // confirmed finding that no shared ProcessEvent-style dispatch works here).
    uint32_t  fnameIdx_UpdateChat    = 0;
    uintptr_t updateChatBody         = 0;

    uint32_t  fnameIdx_GetChatMsg    = 0;
    uintptr_t getChatMessageBody     = 0;

    // ServerUpdateCamera / GetPlayerViewPoint / GetCameraRotation / GetCameraLocation
    // — REMOVED. The ETUM position poll (mod_heartbeat.cpp) derives listener
    // orientation from AController::ControlRotation and a fixed "boom" offset
    // config value, not from APlayerCameraManager/CamCache. None of those
    // UFunctions are hooked or called any more
    // for the current (simplified) camera model.

    // K2_OnLogout — secondary/exploratory disconnect signal. Per the
    // project reference doc's own history ( "Disconnect: No Reliable Hook
    // Exists",'s "untested, high-priority" flag on
    // ATISpectatorManager::EventOnPlayerLoggedOut), this has NOT been
    // confirmed to fire on this build. Treated as best-effort only — the log
    // watcher (mod_logwatcher.cpp) remains the primary, confirmed-working
    // disconnect signal. A body address of 0 here is not a failure.
    uint32_t  fnameIdx_K2OnLogout    = 0;
    uintptr_t k2OnLogoutBody         = 0;

    // Conv_TextToString (UKismetTextLibrary) — NOT a native-body hook
    // target. We call this one ourselves (via the real, unhooked
    // ProcessEvent) to safely decode FText chat message content, rather
    // than intercepting it. Consequently this stores the UFUNCTION OBJECT
    // address itself (what ProcessEvent's second argument expects), not the
    // native body pointer at +0xD8 the other targets above store. See
    // mod_chat_hook.cpp's ReadFTextAsString().
    uint32_t  fnameIdx_ConvTextToString   = 0;
    uintptr_t convTextToStringFuncObj     = 0;

    // Conv_StringToText (UKismetTextLibrary)
    // — the REVERSE of Conv_TextToString above, and same calling convention: NOT a
    // native-body hook target, we call it ourselves via the real, unhooked
    // ProcessEvent to get a genuine, engine-constructed FText back from an empty
    // FString. See mod_hooks.cpp's SeedZoneNameObjectPtr and mod_main.cpp's call
    // site for the full rationale — this exists so ZoneName's captured pointer no
    // longer depends on waiting for a live player respawn before it's usable.
    uint32_t  fnameIdx_ConvStringToText   = 0;
    uintptr_t convStringToTextFuncObj     = 0;

    // TIPlayerController::ClientShowNotification(const
    // FText&) — a Client, Reliable RPC. NOT a native-body hook target: we
    // CALL this ourselves via the real ProcessEvent, same convention as
    // Conv_StringToText/Conv_TextToString above, except the context object
    // here MUST be the target player's own live PlayerController (an RPC
    // needs the specific connection it belongs to — unlike Conv_StringToText,
    // an arbitrary unrelated UObject will NOT work here). See
    // mod_notifications.h's SendNotificationToPlayer for the call site.
    uint32_t  fnameIdx_ClientShowNotification = 0;
    uintptr_t clientShowNotificationFuncObj   = 0;

    // BP_AdminPawn_C class object — NOT a UFunction. Resolved by
    // matching a UObject whose own FName is "BP_AdminPawn_C" (a UClass is
    // itself a UObject with a name equal to the class name it describes).
    // Stored so the heartbeat position poll can do a cheap pointer compare
    // (possessed pawn's ClassPrivate == this) to branch pawn-type handling
    // without re-deriving/matching by name on every 50ms tick. A miss here
    // (0) is not fatal — the poll simply treats every pawn as a normal
    // dinosaur pawn, which is the pre-Bug-9 behavior.
    uint32_t  fnameIdx_AdminPawnClass     = 0;
    uintptr_t adminPawnClassObj           = 0;

    // [Admin free-cam crash] The BP_AdminPawn_C match above is a DENY-list
    // of exactly one blueprint class, and it is not reliable enough to
    // gate memory reads on:
    //   - BP_AdminPawn_C is a BlueprintGeneratedClass living on the HEAP
    //     (0x0000022594685170 in the reference dump), not in the image. It
    //     only exists in GUObjectArray once that blueprint has been
    //     loaded, so a startup scan on a fresh server can legitimately
    //     miss it — at which point adminPawnClassObj stays 0 and every
    //     admin free-cam pawn is treated as a dinosaur.
    //   - It enumerates one thing that ISN'T a dino rather than
    //     establishing what IS one, so any other pawn type (spectator,
    //     future additions) falls through the same hole.
    //
    // These two are the positive replacement: the NATIVE
    // TIDinosaurBase/TICharacterBase UClass objects. Both always exist
    // from process start (native /Script/ classes are registered before
    // any blueprint loads), so there is no "not loaded yet" window.
    // ClassifyPawn walks a pawn's ClassPrivate->SuperStruct chain and
    // looks for dinosaurBaseClassObj, which makes the check an ALLOW-list:
    // anything whose ancestry doesn't reach TIDinosaurBase is excluded by
    // default, without needing to be enumerated first.
    //
    // Confirmed disjoint in the reference dump, which is why reading dino
    // offsets off an admin pawn is reading unrelated memory rather than
    // merely reading the wrong field:
    //   BP_AdminPawn_C -> TIAdminPawn -> SpectatorPawn -> DefaultPawn -> Pawn
    //   TIDinosaurBase -> TICharacterBase -> Character -> Pawn
    uint32_t  fnameIdx_DinosaurBaseClass  = 0;
    uintptr_t dinosaurBaseClassObj        = 0;
    uint32_t  fnameIdx_CharacterBaseClass = 0;
    uintptr_t characterBaseClassObj       = 0;

    // UStruct::SuperStruct's byte offset, DERIVED at runtime rather than
    // hardcoded — see CalibrateSuperStructOffset. This project already
    // treats engine struct layout as something to source from a dump per
    // build (offsets.ini) rather than assume, and this one field is the
    // only piece of UClass layout ClassifyPawn needs, so deriving it from
    // two class pointers we already hold is cheaper and more durable than
    // adding another entry to offsets.ini for it. 0 = calibration failed;
    // ClassifyPawn reports Unknown and callers fall back.
    uint32_t  structSuperStructOffset     = 0;

    // [Map zones] The native TIEdibleSpawner UClass. Every migration,
    // patrol, nesting and sanctuary zone in the level is an instance of a
    // blueprint deriving from it (BP_EdiblePlantsSpawnable_C on Gateway),
    // so this is the single anchor the zone scan needs. Native, so present
    // from process start — unlike the blueprint class, which only exists
    // once loaded and would reintroduce the same "missing at scan time"
    // hole that made BP_AdminPawn_C unreliable.
    uint32_t  fnameIdx_EdibleSpawnerClass = 0;
    uintptr_t edibleSpawnerClassObj       = 0;

    // Hooking GetCharacterData's
    // native body never fires: the engine's own internal save-cycle code
    // calls the real C++ implementation directly, bypassing the reflected
    // UFunction dispatch our hook intercepts (confirmed by live testing —
    // zero fires over 10+ minutes, including on disconnect). Pivoted to
    // CALLING it ourselves via ProcessEvent instead, same technique as
    // mod_camerapositionmath.cpp's UCurveFloat::GetFloatValue. That needs
    // the UFunction OBJECT address (not just its native body) plus a live
    // object to invoke it ON:
    uint32_t  fnameIdx_GetCharacterData   = 0;
    uintptr_t getCharacterDataBody        = 0;   // kept for diagnostics only — no longer hooked
    uintptr_t getCharacterDataFuncObj     = 0;   // the UFunction* itself — ProcessEvent's 2nd arg

    // TISaveManager has exactly ONE live instance in the entire game per
    // the project's full UE4SS_ObjectDump.txt: Default__TISaveManager (its
    // Class Default Object). Every TISaveManager function takes its data
    // via explicit params (GameMode/Character/SteamId/etc.) rather than
    // member state, and no other class holds a property referencing it —
    // consistent with it being a stateless utility class safely callable
    // via its always-alive CDO. Found the same way as BP_AdminPawn_C
    // above: FName match against "Default__TISaveManager", the standard
    // UE naming convention for a class's CDO.
    uint32_t  fnameIdx_SaveManagerCDO     = 0;
    uintptr_t saveManagerCDO              = 0;   // ProcessEvent's 1st arg

    // [Save-string investigation] Both live on TISaveManager, same CDO as
    // GetCharacterData above (saveManagerCDO). Confirmed unique in the
    // dump both pre- and post- the 2026-08-10 game update. Not yet used
    // for anything beyond a one-time diagnostic capture (see
    // mod_dino_restore.cpp's CallAndCaptureNow) — the goal is to observe
    // a REAL save-string example from PlayerDataToString, since the
    // engine's own round-trip through these two functions sidesteps this
    // project's own hand-rolled FString/FName/TArray construction (and
    // the cross-CRT-heap risk that construction carries — see
    // mod_dino_apply.cpp's WriteFStringW comment) entirely for whichever
    // side of the restore path ends up using them.
    uint32_t  fnameIdx_StringToPlayerData = 0;
    uintptr_t stringToPlayerDataFuncObj   = 0;   // ProcessEvent's 2nd arg
    uint32_t  fnameIdx_PlayerDataToString = 0;
    uintptr_t playerDataToStringFuncObj   = 0;   // ProcessEvent's 2nd arg

    // [AddSpawnRequest SEH investigation, Key/SaveKeys lead] UTISaveManager::
    // LoadPlayer(ATIGameModeBase* GameMode, const FString& SteamId, bool
    // bForceLoadBackup) -> FTIPlayerData. Same CDO as everything else on
    // this class (saveManagerCDO). The goal: fetch the player's REAL,
    // currently-valid FTIPlayerData::Key (see mod_dino_apply.cpp's
    // FetchRealPlayerKey and the handoff doc's "SaveKeys"/"FTIKeys"
    // section) directly from the save system, rather than relying on this
    // project's own captured snapshot's Key field — confirmed via the
    // project owner's own log evidence to always read 0, and TISaveManager.h's
    // SavePlayer(..., int32 Key, ...) signature confirms Key is a
    // caller-SUPPLIED value at save time, not something meaningfully
    // populated on a live, in-memory pawn.
    uint32_t  fnameIdx_LoadPlayer         = 0;
    uintptr_t loadPlayerFuncObj           = 0;   // ProcessEvent's 2nd arg

    // ATIPlayerController::
    // RequestRespawn(PlayerSteamID, Class, bAddHud, bLoadSaved, Location,
    // bKeepLocation, FCustomizerDataBase CustomizerData, ZoneName) -> void.
    // Confirmed real signature (person's own uploaded TIPlayerController.h)
    // — see mod_dino_apply.cpp's CallRequestRespawn for the full writeup
    // and the (unconfirmed, no return value to validate against) params
    // layout this project infers for it. NOT on the same CDO as the
    // SaveManager functions above — RequestRespawn is an instance method on
    // ATIPlayerController, so ProcessEvent's 1st arg is the TARGET PLAYER'S
    // OWN controllerPtr (already available to RestoreDinoFromSnapshot),
    // not a CDO/GameMode instance. Only the UFunction object itself needs
    // resolving here.
    uint32_t  fnameIdx_RequestRespawn     = 0;
    uintptr_t requestRespawnFuncObj       = 0;   // ProcessEvent's 2nd arg

    // Admin Restore, RequestRespawn investigation: FText ground-truth
    // capture. Native body address (UFunction+0xD8) for RequestRespawn, resolved
    // at the SAME scan point as fnameIdx_RequestRespawn/requestRespawnFuncObj
    // above — mirrors setAdminCredBody/updateChatBody/getChatMessageBody's own
    // pattern exactly (see mod_hooks.h: ProcessEvent HOOKING never fires
    // on this engine fork; a native-body MinHook is this project's only
    // confirmed-working way to observe a UFunction's REAL parameters). Used by
    // HookedRequestRespawn (mod_hooks.cpp) — a diagnostic-only hook that logs
    // FFrame->Locals' raw bytes from a genuine, successful player-driven
    // RequestRespawn call, then passes through to the original unmodified.
    // Goal: capture a real, valid FText byte pattern for ZoneName (this
    // project's own zeroed-FText guess is suspected wrong — TSharedRef-based,
    // not FString-shaped — see CallRequestRespawn's own comment) and
    // cross-check every other assumed offset in the same params layout.
    uintptr_t requestRespawnBody          = 0;

    // TIGameModeBase::TryToRespawn / AddSpawnRequest — real
    // reflected UFunctions (confirmed via UE4SS_ObjectDump.txt, both carry
    // a native body pointer), called via ProcessEvent same as
    // GetCharacterData above. Both names are unique in the dump — plain
    // FNameMatchesASCII is safe, no owner-class qualification needed.
    uint32_t  fnameIdx_TryToRespawn       = 0;
    uintptr_t tryToRespawnFuncObj         = 0;   // ProcessEvent's 2nd arg
    uint32_t  fnameIdx_AddSpawnRequest    = 0;
    uintptr_t addSpawnRequestFuncObj      = 0;   // ProcessEvent's 2nd arg

    // Admin Restore, ZoneName/CustomizerVtable capture, request #1 — no
    // player death/respawn should be required Native body address
    // (UFunction+0xD8) for AddSpawnRequest, resolved at the SAME scan point
    // as fnameIdx_AddSpawnRequest/addSpawnRequestFuncObj above. AddSpawnRequest
    // fires on EVERY spawn — a player's very first login included, not just
    // deaths/respawns like RequestRespawn alone required — so hooking its
    // native body directly removes the "someone has to die first this
    // session" dependency the RequestRespawn-only capture had. See
    // mod_hooks.cpp's HookedAddSpawnRequest for the capture logic; writes
    // into the SAME g_capturedZoneNameObjectPtr/g_capturedCustomizerVtableRva
    // globals RequestRespawn's own hook already populates (same kind of
    // data, same struct types, just observed from a second, more-frequent
    // source).
    uintptr_t addSpawnRequestBody         = 0;

    // TICharacterBase::SetHealth(float NewHealth) — NOT
    // unique by name: TIGameModeBase ALSO declares a SetHealth (the
    // admin-broadcast RPC taking AdminController/TargetSteamID/TargetName/
    // Percent — a completely different signature/purpose). Plain
    // FNameMatchesASCII would nondeterministically grab whichever one
    // GUObjectArray happens to iterate first. Resolved via the
    // owner-class-qualified matcher instead (see FNameMatchesASCIIOnClass
    // in mod_offset_scanner.cpp) — only accepted when the UFunction's
    // Outer resolves to "TICharacterBase".
    uint32_t  fnameIdx_SetHealthChar      = 0;
    uintptr_t setHealthCharFuncObj        = 0;   // ProcessEvent's 2nd arg

    // TICharacterBase::DestroyCorpse() — unique by name.
    uint32_t  fnameIdx_DestroyCorpse      = 0;
    uintptr_t destroyCorpseFuncObj        = 0;   // ProcessEvent's 2nd arg

    // ATICharacterBase::ApplyDamage — attacker-side combat
    // damage. NOT unique by name: Unreal's own UGameplayStatics::ApplyDamage
    // shares it, so this MUST use the owner-class-qualified matcher.
    // Hooking the wrong one installs cleanly, fires on unrelated damage,
    // and decodes garbage.
    uint32_t  fnameIdx_ApplyDamage        = 0;
    uintptr_t applyDamageBody             = 0;

    // Live TIGameModeBase instance (BP_SurvivalGameMode_C),
    // NOT its CDO — TryToRespawn/AddSpawnRequest/SetHealth all need the
    // real per-world instance (AllPlayerControllers, Spawns queue, etc. are
    // live per-world state; the CDO has none of that populated). Resolved
    // in two steps: (1) find the BP_SurvivalGameMode_C class object itself
    // by FName, same technique as BP_AdminPawn_C above; (2) find a live
    // object whose ClassPrivate equals that class object AND whose own
    // FName does NOT start with "Default__" (the CDO). First non-CDO match
    // wins — a dedicated server has exactly one live GameMode instance.
    uint32_t  fnameIdx_SurvivalGameModeClass = 0;
    uintptr_t survivalGameModeClassObj       = 0;
    uintptr_t gameModeInstance               = 0; // ProcessEvent's 1st arg for all 3 functions above

    bool      valid                  = false;  // true once SetAdminCred body is resolved
};

class OffsetScanner {
public:
    // Read PE TimeDateStamp from the game module header. Returns 0 on failure.
    static uint32_t ReadPETimestamp(uintptr_t imageBase);

    // Scan GUObjectArray for UFunction objects matching every hook target's
    // FName, and resolve EACH target's native body address (UFunction+0xD8).
    // Must be called AFTER WaitForServerReady() has confirmed LoadMap completed
    // (GUObjectArray must be fully populated).
    // Populates every *Body / *NameIdx field in results.
    // Returns the number of native body addresses successfully resolved (0-4).
    static int FindNativeBodies(uintptr_t imageBase, ScanResults& results);

    // [Admin free-cam crash] What kind of pawn a controller is currently
    // possessing. Deliberately tri-state rather than a bool: "we could not
    // determine this" is a genuinely different answer from "no", and the
    // two want different handling. A bool would have to collapse Unknown
    // into one of the other two, and collapsing it into Dinosaur is
    // exactly the failure this exists to prevent.
    //
    // Callers must treat anything other than Dinosaur as "do not read
    // dinosaur/character offsets off this pointer" — see ScanResults::
    // dinosaurBaseClassObj for why an admin pawn is ~4KB smaller than the
    // offsets those reads use, making them out-of-bounds reads into
    // whatever heap happens to follow the object.
    enum class PawnKind { Unknown, Dinosaur, NotDinosaur };

    // Walks pawn->ClassPrivate->SuperStruct... looking for TIDinosaurBase.
    // Cheap (a handful of pointer reads, no allocation, no name
    // resolution) — safe to call on every heartbeat tick. Returns Unknown
    // if the class objects or the SuperStruct offset were never resolved
    // this session, or if the chain doesn't terminate sanely.
    static PawnKind ClassifyPawn(uintptr_t pawn);

    /// Generalisation of ClassifyPawn: walks obj->ClassPrivate->SuperStruct
    /// looking for `wantedClass`. Returns false when the chain can't be
    /// read or the SuperStruct offset was never calibrated, so callers
    /// treat "unknown" as "no" rather than guessing.
    static bool IsInstanceOf(uintptr_t obj, uintptr_t wantedClass);

    // Public FName resolver — reuses the same FName::AppendString function
    // pointer FindNativeBodies() sets up internally (via
    // g_cfg.offsets.rva_FNameToString), so this is only safe to call AFTER
    // FindNativeBodies() has run at least once (startup order already
    // guarantees this — see mod_main.cpp). Used by mod_dino_restore.cpp to
    // decode the 16 FName-typed mutation slot fields plus any other
    // FName-typed field a future feature needs. Returns empty string on any
    // failure (null pointer, bad index, engine call exception) — callers
    // should treat an empty result as "not set / empty FName (index 0,
    // 'None')", which is itself a valid, common value for an unused
    // mutation slot, not necessarily an error.
    static std::string ResolveFNameToStringA(uint32_t compIdx, int32_t number = 0);

    // Public class-by-name
    // resolver — the reverse direction of ResolveFNameToStringA. Finds a
    // live UObject (a UClass instance — Blueprint-generated classes are
    // UObjects themselves, named after the class they describe) whose own
    // FName exactly matches shortName, using the SAME technique already
    // proven for the fixed BP_AdminPawn_C/BP_SurvivalGameMode_C lookups in
    // FindNativeBodies (matching a UObject's bare FName) — just generalized
    // to an arbitrary, RUNTIME-supplied target instead of a small fixed set
    // resolved once at startup. Needed because RequestRespawn's
    // TSubclassOf<ATICharacterBase> Class parameter (and AddSpawnRequest's
    // own SpawnData.Class, if ever changed to need a real UClass* too)
    // needs an actual UClass* — this project's own snapshot only carries
    // the species class as a full path STRING (e.g.
    // "/Game/.../BP_Pteranodon.BP_Pteranodon_C"); callers should pass just
    // the short/leaf segment ("BP_Pteranodon_C").
    //
    // Only safe to call AFTER FindNativeBodies() has run at least once
    // (same precondition as ResolveFNameToStringA). Returns 0 if not found
    // or on any failure. Scans the ENTIRE GUObjectArray every call (no
    // early exit, no caching) — acceptable for an admin-triggered,
    // low-frequency path ( elsewhere in this project), not
    // something to call per-tick.
    //
    // Returns the FIRST match. Blueprint-generated class names are
    // expected to be unique within a loaded game, but this is NOT
    // independently verified beyond the existing BP_AdminPawn_C/
    // BP_SurvivalGameMode_C precedent working correctly — if two different
    // objects ever share the same bare FName, this would silently return
    // whichever one GUObjectArray happens to iterate first. No known
    // collision has been observed for species class names specifically.
    static uintptr_t FindObjectByShortName(uintptr_t imageBase, const std::string& shortName);

    // Iterate GUObjectArray chunks. Calls visitor(objAddr, ctx) for each valid
    // entry. Returns the number of valid objects visited.
    //
    // Public because zone discovery (mod_map_zones.cpp) needs the same walk
    // this class already performs for its own startup scan. Kept as one
    // implementation rather than copied: the chunked-array layout, the null
    // checks and the FUObjectItem stride are all things that would have to
    // be re-derived, and re-derived wrongly, in a second copy.
    //
    // Callers should expect this to be EXPENSIVE — roughly 140,000 objects
    // on a loaded Gateway server — and cache what they find rather than
    // walking per request.
    static int IterateObjects(uintptr_t imageBase,
                              void (*visitor)(uintptr_t objAddr, void* ctx),
                              void* ctx);

    // Size in bytes of one entry (FUObjectItem) in GUObjectArray, worked out from
    // the running game rather than assumed. Every code path that walks the array
    // by hand must use this, because a wrong size makes the walk land on the wrong
    // bytes and silently skip most objects. Falls back to 0x18 (and logs a warning)
    // if it cannot be determined; a fallback is not cached, so a later call retries.
    static int32_t ObjectItemStride(uintptr_t imageBase);

private:
    // FNamePool-based name comparison: returns true if the FName at compIdx
    // has the given narrow ASCII name. Reads directly from FNamePool memory
    // via FName::AppendString. This is a lightweight alternative to manually
    // walking FNamePool chunks.
    static bool FNameEquals(uintptr_t imageBase, uint32_t compIdx,
                            const char* target);

};

// Global populated by OffsetScanner::FindNativeBodies() during modMain startup.
extern ScanResults g_scanResults;

} // namespace ETUM
