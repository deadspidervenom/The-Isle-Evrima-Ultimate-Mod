#pragma once
// ============================================================
// PURPOSE: Admin dino restore — LIVE APPLY half. mod_dino_restore.cpp/
//          mod_dino_folders.h own capture and on-disk bookkeeping; this
//          file is the piece that actually makes a stored/dead snapshot
//          reappear in-game, via TIGameModeBase::AddSpawnRequest.
//          Deliberately a separate file/namespace, same rationale as the
//          restore/folders split: capture, bookkeeping, and live-apply
//          are three different concerns with three different risk
//          profiles (the live-apply piece is the only one that writes
//          into engine-owned memory and calls into live game code).
//
// Notes:
//   ARCHITECTURE: kill the player's current live dino (if any) via
//   TICharacterBase::SetHealth(0) + DestroyCorpse, call
//   TIGameModeBase::TryToRespawn(Controller, SteamId), then call
//   TIGameModeBase::AddSpawnRequest(SpawnData, true, true) with
//   SpawnData.PlayerData populated from the target snapshot.
//   Confirmed against a real, separate C++ (UE4SS SDK) reference
//   mod that uses this exact sequence in production — NOT the
//   Lua-based transform-in-place approach documented in
//   / EVRIMA_DinoStorage_
//   whose stated avoidance of respawn-API paths
//   is specific to a Lua-marshaling crash (FCustomizerDataBase
//   by-value across the Lua<->native boundary) that does not
//   apply here — this project calls ProcessEvent directly from
//   native C++, never through Lua.
//   ALL FOUR PREREQUISITES are real reflected UFunctions/a live
//   instance, resolved by mod_offset_scanner.cpp from a fresh
//   UE4SS_ObjectDump.txt (see ScanResults::tryToRespawnFuncObj /
//   addSpawnRequestFuncObj / setHealthCharFuncObj /
//   destroyCorpseFuncObj / gameModeInstance). Every field offset
//   used to build the AddSpawnRequest params buffer below (the
//   TISpawnData layout) is likewise transcribed directly from
//   that same dump — see spawndata:: namespace in the .cpp.
//   MEMORY LIFETIME: TIGameModeBase::Spawns (a
//   TArray<FTISpawnData> property, same ScriptStruct pointer as
//   AddSpawnRequest's SpawnData param in the dump) strongly
//   suggests AddSpawnRequest QUEUES the request for a later tick
//   rather than processing it synchronously — RequestTime is a
//   field on the struct itself, consistent with a deferred-queue
//   design. This means every heap-backed field inside our params
//   buffer (the outer buffer itself, plus every FString's backing
//   character data) must outlive the ProcessEvent call, not just
//   survive until it returns. Consequently NONE of it is ever
//   freed — same accepted tradeoff already documented in
//   mod_dino_restore.h for the read side, extended
//   deliberately (not accidentally) to the write side. This is a
//   low-frequency, admin-triggered path, not a hot loop — the
//   leak is bytes-per-restore, not bytes-per-tick.
//   FNAME FIELDS (16 mutation slots inside PlayerData): writing an
//   FName requires its (ComparisonIndex, Number) pair, which this
//   project has no fresh FNamePool-interning capability to
//   produce from scratch. Solved via mod_dino_restore.cpp's
//   s_fnameCache / LookupCachedFName — every FName this session
//   has successfully DECODED read-side (i.e. every mutation name
//   that has appeared on any real player's dino this session) is
//   cached, so a restore of a snapshot captured this session will
//   always hit. A cache miss (name never seen this session) is
//   logged and that slot is left "None" rather than guessed —
//   see BuildPlayerDataBlock's own comment.
//   NOT YET WIRED: this file only exposes RestoreDinoFromSnapshot.
//   The admin-facing trigger (companion server command), the
//   "player must be at species-select, not mid-life" precondition
//   check, and the ListDeadDinos/ListStoredDinos -> pick-a-
//   snapshot flow are separate, not part of this file.
// ============================================================

#include <cstdint>
#include <string>

#include "mod_dino_restore.h"

namespace ETUM::dino_apply {

// Restores `snap` onto the player identified by controllerPtr/steamId64.
// If currentCharacterPtr is nonzero, that pawn is killed (SetHealth(0) +
// DestroyCorpse) first — pass 0 if the player has no live pawn right now
// (already at species-select/dead).
//
// Returns true if every step (kill if applicable, TryToRespawn,
// AddSpawnRequest) was issued without an SEH fault. This is NOT
// confirmation the dino actually appears correctly in-game — AddSpawnRequest
// very likely processes on a LATER tick, so success here means
// "the request was safely queued," not "the restore is visibly complete."
// Callers wanting stronger confirmation should poll the player's pawn a
// few ticks later and compare against snap (not implemented here).
//
// outError is set to a short human-readable reason on failure (missing
// prerequisite offset, SEH fault, etc.) — surface it to the admin as-is,
// it is not meant for players.
bool RestoreDinoFromSnapshot(const std::wstring& steamId64, uintptr_t controllerPtr,
    uintptr_t currentCharacterPtr, const dino_restore::DinoFullSnapshot& snap,
    std::string& outError);

// [Dino Storage] Kills the player's CURRENT live pawn (SetHealth(0) +
// DestroyCorpse) and then pops the normal post-death species-selection
// screen (TryToRespawn) — NO AddSpawnRequest, no new dino spawns. This is
// the live-apply half of the "Store" action (the project's own spec: "kill
// and despawn, with no save made" — the "no save" part is why this takes
// no snapshot at all; the caller is expected to have already
// captured/written whatever data it wants via MarkCurrentDinoStored,
// mod_dino_folders.h, BEFORE calling this, same order ADMIN_RESTORE_DINO
// already uses for MarkCurrentDinoDead relative to RestoreDinoFromSnapshot's
// own kill step).
//
// UPDATE: now also calls TryToRespawn after the kill — an earlier version
// didn't, and real testing found the player just disappears with no UI at
// all (a soft lock) without it. Safe here specifically (unlike
// RestoreDinoFromSnapshot's own deliberately-skipped TryToRespawn call)
// because nothing calls AddSpawnRequest afterward for this action, so
// there's no race between the two spawn-system entry points — see
// TriggerRespawnScreen's own comment in the .cpp for the full history.
//
// Returns false only if the KILL itself failed (characterPtr missing, or
// an SEH fault in either SetHealth/DestroyCorpse) — a TryToRespawn failure
// afterward is reported via outError but does NOT make this return false,
// since the dino is already safely dead and stored by that point; the only
// risk is the player needing to reconnect to see the respawn screen, not
// losing the stored dino.
bool KillCurrentDinoForStorage(uintptr_t controllerPtr, uintptr_t characterPtr,
    const std::wstring& steamId64, std::string& outError);

// Registers the TISpawnData / AddSpawnRequest / TryToRespawn / SetHealth layout values
// with the layout loader (mod_layouts.h) so offsets.ini can override them.
void RegisterLayouts();

} // namespace ETUM::dino_apply
