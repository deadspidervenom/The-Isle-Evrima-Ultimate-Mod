#pragma once
// ============================================================
// PURPOSE: Server-defined replacements for any of the ten prime conditions.
//
// An admin can assign a task to each prime condition slot (1 to 10) in
// custom_prime.ini, for example when the game removes a condition (patrol
// zones) or when the server just prefers another one. A slot set to "none"
// keeps the game's own condition.
//
// Every task is earned PER LIFE. Progress starts when a dinosaur is first
// seen and is stored under that dinosaur's character ID, so it survives a
// server restart but not a death. Once complete it stays complete for that
// dinosaur. Each snapshot capture sets or clears the slot's byte in the
// dinosaur's EligiblePrimeElderData to match, and the usual prime-condition
// notifications announce the change.
//
// "Custom Zones" is the one task with admin-made content: zones are drawn and
// edited in the companion app's map, stored in data\misc\custom_zones.json,
// and sent to every player's app so they know where to go.
// ============================================================
#include <string>
#include <cstdint>

namespace ETUM::dino_restore { struct DinoFullSnapshot; }

namespace ETUM::custom_prime {

// Reads custom_prime.ini and custom_zones.json. Missing files leave it idle.
void Load(const std::wstring& iniPath);

// True when the feature is on and at least one slot has a task.
bool Active();

// True when the feature is on and this slot (0 to 9, so condition N is N-1)
// has a task assigned.
bool SlotActive(int slot);

// Call once per captured snapshot. Does nothing when inactive.
void Evaluate(const std::wstring& steamId64, uintptr_t pawn,
              const ETUM::dino_restore::DinoFullSnapshot& snap);

// Keeps the game's own condition logic from flipping a replaced condition.
// Called from the fast heartbeat poll for each player's dinosaur. For every slot
// that has a custom task, the byte is forced to match whether the custom task is
// complete, so a game-set true is turned back to false within a poll. It also
// clears the eligible-prime flag while any replaced condition is incomplete,
// since the game may have raised it from its own flags in the gap. Cheap: it
// only reads until it finds something to fix.
void Guard(const std::wstring& steamId64, uintptr_t pawn);

// Points were added to a player's balance. Counts toward "earn points this
// life". Negative amounts (spending) are ignored.
void OnPointsEarned(const std::wstring& steamId64, int64_t delta);

// A player killed another player. Counts toward "defeat players this life",
// once per different victim.
void OnPlayerKill(const std::wstring& killerSteamId64, const std::wstring& victimSteamId64);

// A player loaded a dino from Dino Storage. The next dinosaur that player
// spawns is treated as a stored dino for "play a stored dino" tasks.
void NoteStorageLoad(const std::wstring& steamId64);

// The "customPrime" object for GET_SESSION_INFO, as JSON text. Always valid
// JSON; {"enabled":false} when inactive. Players get the zones only when a
// slot uses custom_zones; admins always get them, so they can edit.
std::string BuildInfoJson(const std::wstring& steamId64, bool isAdmin);

// Admin edit of the Custom Zones list. zonesJson is a JSON array of
// {id,name,shape,x,y,rx,ry,color}. required is how many zones a player must
// visit (0 = all). Returns false with a reason in err.
bool SetZones(const std::string& zonesJson, int required, std::string& err);

// Notification wording for a slot: the task's name. Loss text is empty
// because a completed task is never taken back.
const wchar_t* SlotName(int slot);
const wchar_t* LossMessage();

} // namespace ETUM::custom_prime
