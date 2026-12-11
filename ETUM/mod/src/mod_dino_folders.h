#pragma once
// ============================================================
// PURPOSE: Manages the on-disk folder lifecycle for dino snapshots — one
//          folder per dino-life, suffix-tagged active/dead/stored,
//          transitioning in place as the dino dies, gets stored, or a
//          stored dino gets loaded. Deliberately factored OUT of
//          mod_dino_restore.cpp (which owns the actual GetCharacterData
//          capture) so future features sharing the same snapshot files —
//          dino storage, a skins feature, anything else wanting "the
//          player's dino history" — can reuse this without depending on
//          capture internals. As specified: "lay
//          groundwork for other features that share this mechanism."
//
// Notes:
//   LAYOUT (person-specified, revised from an earlier nested
//   design this file originally had — this is the current,
//   confirmed-correct one):
//     players\<steamId>\dino_snapshots\<Species>_<SpawnDate>_active\
//         <epochMs>.json                — capped PER-FOLDER
//     players\<steamId>\dino_snapshots\<Species>_<SpawnDate>_dead\
//         <epochMs>.json                — capped SHARED across every
//                                          "*_dead" folder under
//                                          dino_snapshots\
//     players\<steamId>\dino_snapshots\<Species>_<SpawnDate>_stored\
//         <epochMs>.json                — UNCAPPED here (a future
//                                          dedicated dino-storage feature
//                                          may impose its own cap; not
//                                          this module's concern)
//     players\<steamId>\dead_dinos\<Species>_<SpawnDate>.json
//                                        — ONE file per death (the
//                                          newest snapshot at time of
//                                          death), UNCAPPED. Flat — no
//                                          subfolder, no suffix on the
//                                          filename itself.
//     players\<steamId>\stored_dinos\<Species>_<SpawnDate>.json
//                                        — ONE file per stored dino
//                                          (newest snapshot at time of
//                                          storing), UNCAPPED here, same
//                                          flat shape as dead_dinos\.
//   dead_dinos\ and stored_dinos\ are pure lookup/summary
//   folders for the companion app's dead-dino and stored-dino
//   screens — a quick "what are this player's dead/stored dinos
//   and their final states" without opening each per-dino
//   folder under dino_snapshots\ and finding its newest file.
//   BASE NAME: "<Species>_<SpawnDate>" (no suffix) is the
//   identity used everywhere in this API — callers append/strip
//   the _active/_dead/_stored suffix only when touching
//   dino_snapshots\ itself. Species is derived from
//   TIPlayerData's `classPath` (second-to-last '/'-separated
//   segment) — this project has no separate "dino nickname"
//   field. A future companion-app feature giving dinos custom
//   display names (mentioned by the project owner, for the dead-dino
//   panel) should store that as separate app-side metadata keyed
//   by baseName, NOT by renaming these folders — nothing here
//   should ever need to change once created.
//   SAME-LIFE DETECTION: characterPtr is used only as a
//   same-mod-session correlation key (is this capture the same
//   pawn as the last one for this player) — never persisted,
//   never meaningful across a version.dll reload/server restart.
//   A missed death-transition (e.g. mod restarted mid-life) can
//   leave a stale "*_active" folder that never gets rotated —
//   harmless clutter, not corruption; not fully solved.
//   EVICTION: "*_active" caps are per-folder, oldest FILE first.
//   "*_dead" caps are SHARED across every "*_dead" folder in
//   dino_snapshots\, oldest FOLDER evicted first (whole folder
//   removed, not individual files) — matches the project's own
//   "10 dinos with maxed-out snapshots" sizing description
//   (10000 / 1000-per-dino = 10 dinos' worth). "*_stored" is
//   uncapped by this module. UPDATE: favorited dinos (see
//   dead_dinos_meta.json below) are now SKIPPED entirely during
//   "*_dead" eviction, even if they're the oldest — per the
//   project owner's explicit "favoriting prevents auto-wipe" request.
//   They still count toward the total for threshold purposes
//   (favoriting doesn't grant extra space, just protects from
//   eviction), so a player with all 10 favorite slots full AND
//   over the shared cap will simply stay over cap rather than
//   evict a favorite — bounded by the fixed 10-favorite cap
//   (kMaxFavoriteDeadDinos), not unbounded.
//   LOAD-DISPLACEMENT RULE (person-specified): loading a stored
//   dino makes it the player's new active dino. If the player
//   already HAS an active dino, that one is displaced —
//   growth < 0.27 -> deleted outright, no death recorded;
//   growth >= 0.27 -> treated as a death (full normal dead
//   transition), even though nothing killed it in-game. This
//   mirrors the base game's own hatchling-abandonment leniency
//   (very young dinos can be walked away from consequence-free;
//   anything more grown counts as a real loss). Growth is read
//   from the displaced dino's OWN newest on-disk snapshot (this
//   module never triggers a live capture itself).
// ============================================================

#include <cstdint>
#include <optional>
#include "mod_data_transfer.h" // Outcome/Counts/Direction
#include <string>
#include <vector>
#include <unordered_map> // DinoStorageSlotsCache::m_purchased below — pre-existing gap, only surfaced now because mod_tick_test.cpp includes this header in a context with no transitive pull-in of <unordered_map> first
#include <mutex>         // DinoStorageSlotsCache::m_mtx — same pre-existing gap, same reason

namespace ETUM::dino_folders {

// Growth threshold for the load-displacement rule. A named
// constant (not buried in the .cpp) since it's a real gameplay-balance
// number someone may want to tune later, same tier as the configurable
// snapshot caps in CompanionConfig, just not wired to companion.ini this
// pass since the project owner gave a specific number rather than asking for it
// to be configurable.
// (the value is companion.ini [dino_storage] stored_load_growth_threshold)

// "<Species>_<SpawnDate>" — no suffix.
std::wstring MakeDinoBaseName(const std::string& classPathA, uint64_t spawnWallClockMs);

// ── Snapshot key ─────────────────────────────────────────────────────────
//
// A dino's identity is currently its FOLDER NAME —
// "<Species>_<YYYY-MM-DD_HH-MM-SS>" — minted whenever
// GetOrCreateActiveDinoFolder sees a characterPtr it doesn't recognise.
// That has two consequences that look like separate bugs but are one:
//
//   * A relog is a new pawn pointer, so the same logical dino gets a new
//     folder and a fresh snapshot lineage every session — "a new snapshot
//     for the same trex every day".
//   * A pointer freed on death can be handed straight back to the respawn,
//     so a NEW dino can look like the old one and the death edge is missed.
//
// Both come from using an address as an identity. The key replaces it with
// something the address can't collide with and a restart can't lose:
// steamId + spawn timestamp + species + a 10-digit random, hashed. The
// random is what makes an accidental overlap impossible rather than merely
// unlikely — two dinos of the same species spawned in the same second by
// the same player would otherwise hash identically.
//
// It lives in a plain "snapshotkey" file INSIDE the dino's folder, so it
// follows the folder through every rename (active -> tempstore -> stored ->
// dead) for free, with no separate index to keep in sync. It is also
// written into the snapshot JSON as "snapshotKey" so an exported or
// hand-copied snapshot still knows which dino it belongs to.
std::wstring MakeSnapshotKey(const std::wstring& steamId64, const std::string& classPathA,
                             uint64_t spawnWallClockMs);

// Reads the key from a dino folder. Empty when absent — every folder
// created before this existed has no key, and that has to stay readable
// rather than being treated as corruption.
std::wstring ReadSnapshotKey(const std::wstring& steamId64, const std::wstring& baseName,
                             const wchar_t* stateSuffix);

void WriteSnapshotKey(const std::wstring& steamId64, const std::wstring& baseName,
                      const wchar_t* stateSuffix, const std::wstring& key);

// Finds an existing "_active" folder belonging to this player whose species
// matches, for adopting after a relog or a server restart instead of
// minting a new identity for a dino that already has one. Returns an empty
// string when there is nothing to adopt.
std::wstring FindAdoptableActiveFolder(const std::wstring& steamId64, const std::string& classPathA);

// Extract "Tyrannosaurus" from
// ".../Dinosaurs/Tyrannosaurus/BP_Tyrannosaurus.BP_Tyrannosaurus_C" — the
// same species-name logic MakeDinoBaseName/ListMyDeadDinos already use
// internally, now also exposed publicly so mod_dino_restore.cpp's
// periodic-capture species cache (see GetCachedSpecies) can reuse this
// exact source of truth instead of re-deriving species some other way.
// [Correction] Previously only defined inside this .cpp's anonymous
// namespace (internal linkage) — moved out to file scope, within this
// same namespace, specifically so it can be called from another
// translation unit; every existing in-file caller (unqualified) is
// unaffected by the move.
std::wstring ExtractSpeciesName(const std::string& classPathA);

// Returns the FULL folder name (base + "_active") to write this capture
// into. Creates dino_snapshots\<base>_active\ if this is a new life for
// this player (first capture ever this session, or characterPtr differs
// from the last tracked one).
// growth is the live dino's current growth, used together with the species
// to notice that a REUSED pawn pointer is actually a different animal —
// see ActiveDinoState in the .cpp. Pass -1.0 when it isn't known; the check
// is then skipped rather than guessed at.
std::wstring GetOrCreateActiveDinoFolder(const std::wstring& steamId64, uintptr_t characterPtr,
    const std::string& classPathA, uint64_t nowWallClockMs, double growth = -1.0);

// Writes one capture. Callers that used
// to build the dino_snapshots\<base>_active\<epoch>.json path themselves
// and write it directly (mod_dino_restore.cpp's periodic capture) should
// go through this instead, so the write itself — not just the cap check
// after it — routes to MySQL when that's the active store. activeFolderName
// is the FULL name (base + "_active"), same convention EnforceActiveCap
// already uses; this function strips the suffix internally. Does NOT call
// EnforceActiveCap itself — callers still call that separately right after,
// same two-step sequence as before (this function existing doesn't change
// that contract, it just replaces the caller's own raw file write). Returns
// false on a file-open/DB-write failure (same signal WriteSnapshotFile's own
// caller already checks via its own return value).
bool WriteActiveSnapshot(const std::wstring& steamId64, const std::wstring& activeFolderName,
    uint64_t capturedAtEpochMs, const std::string& snapshotJson);

// Call once after writing a snapshot file into an active folder —
// enforces the per-folder active cap (oldest FILE evicted first).
// activeFolderName is the FULL name (base + "_active").
void EnforceActiveCap(const std::wstring& steamId64, const std::wstring& activeFolderName);

// Death transition: renames
// dino_snapshots\<base>_active\ -> dino_snapshots\<base>_dead\ IN PLACE,
// writes lastSnapshotJson to dead_dinos\<base>.json, enforces the shared
// dead cap, clears active-tracking so this player's next capture starts
// a fresh life. Call AFTER the death snapshot has already been written
// into the (still-active) folder.
void MarkCurrentDinoDead(const std::wstring& steamId64, const std::string& lastSnapshotJson);

// Store transition: renames dino_snapshots\<base>_active\ ->
// dino_snapshots\<base>_stored\ IN PLACE, writes lastSnapshotJson to
// stored_dinos\<base>.json, clears active-tracking. NOT wired to any
// trigger yet — groundwork for a future dino-storage feature.
void MarkCurrentDinoStored(const std::wstring& steamId64, const std::string& lastSnapshotJson);

// ── Temp store (store-and-load staging) ─────────────────────────────────
//
// "Store this dino AND load that one" cannot be done as store-then-load or
// load-then-store:
//
//   store first — storing consumes a slot, so with full storage it fails
//                 before the load can free one.
//   load first  — LoadStoredDino DISPLACES whatever is active, and marks it
//                 DEAD when its growth is above the displacement threshold.
//                 The dino you were trying to save would be killed.
//
// So the active dino moves to a third state, "tempstore", first. It is a
// real folder on disk (nothing is held in memory across the operation) but
// it writes NO entry under stored_dinos\, and ListMyStoredDinos counts
// those entries — so a temp-stored dino occupies no slot and the cap is
// never even transiently exceeded.
//
// It also clears s_active, which is what stops LoadStoredDino finding
// anything to displace. That is the part that keeps the dino out of the
// dead list.
//
// Returns false if there was no active dino to move.
bool MarkCurrentDinoTempStored(const std::wstring& steamId64, const std::string& lastSnapshotJson);

// tempstore -> stored, writing the stored_dinos\ entry that makes it count
// against the cap. Call once the load has freed a slot.
bool PromoteTempStore(const std::wstring& steamId64);

// tempstore -> active, restoring s_active. For when the load fails after
// the dino has already been moved out of the way.
bool RollbackTempStore(const std::wstring& steamId64);

// Promotes any tempstore folder left behind by a crash or restart mid
// store-and-load. A stranded tempstore is invisible to the player — it
// occupies no slot and appears in no list — so it must be resolved rather
// than left, and promoting is the safe direction: being briefly one over
// the cap is recoverable, silently losing a stored dino is not.
size_t RecoverOrphanTempStores(const std::wstring& steamId64);

// Load transition : reactivates a stored dino
// (dino_snapshots\<storedBaseName>_stored\) as the player's new active
// dino, first resolving whatever the player's CURRENT active dino is (if
// any) per the growth-threshold displacement rule. Deletes
// stored_dinos\<storedBaseName>.json (no longer stored) on success.
// Does NOT take a characterPtr — the real new pawn
// pointer isn't known at call time (AddSpawnRequest is very likely
// deferred to a later tick, see mod_dino_apply.h), so this instead
// marks a pending restore that GetOrCreateActiveDinoFolder consumes on
// the first real poll where the new characterPtr is actually observed.
// Returns false if storedBaseName doesn't have a "_stored" folder to
// load from.
bool LoadStoredDino(const std::wstring& steamId64, const std::wstring& storedBaseName);

// Same as LoadStoredDino above, but reactivates a "_dead"
// folder instead of a "_stored" one — same displacement policy, same
// pending-restore bookkeeping, sourced from dead_dinos\ instead of
// stored_dinos\. Returns false if deadBaseName doesn't have a "_dead"
// folder to restore from.
bool RestoreDeadDino(const std::wstring& steamId64, const std::wstring& deadBaseName);

// [Dino Storage — "Delete" action] Transitions a "_stored" folder directly
// to "_dead" — person's own spec: "deleting just marks it dead." No kill/
// live-apply step (the dino isn't alive to begin with) — purely a folder/
// lookup-file move plus the same EnforceDeadCapShared pass every other
// death goes through. A custom name set via RENAME_STORED_DINO carries
// over into the dead-dino metadata rather than being lost. Returns false
// if baseName doesn't have a "_stored" folder to delete.
bool DeleteStoredDino(const std::wstring& steamId64, const std::wstring& baseName);

struct DinoFolderSummary {
    std::wstring baseName;               // "<Species>_<SpawnDate>", no suffix
    uint64_t     snapshotCount = 0;       // files in the full dino_snapshots\<base>_<state>\ folder
    uint64_t     newestSnapshotEpochMs = 0;
};

// Lists every "*_dead" / "*_stored" folder under dino_snapshots\ for this
// player, for the companion app's dead/stored dino screens.
std::vector<DinoFolderSummary> ListDeadDinos(const std::wstring& steamId64);
std::vector<DinoFolderSummary> ListStoredDinos(const std::wstring& steamId64);
std::optional<DinoFolderSummary> GetActiveDino(const std::wstring& steamId64);

// category: "active" | "dead" | "stored" — resolves to
// dino_snapshots\<baseName>_<category>\.
std::vector<uint64_t> ListSnapshotTimestamps(const std::wstring& steamId64,
    const std::wstring& category, const std::wstring& baseName);
std::string ReadSnapshotJson(const std::wstring& steamId64, const std::wstring& category,
    const std::wstring& baseName, uint64_t epochMs);

// Quick lookup — reads the flat dead_dinos\<baseName>.json /
// stored_dinos\<baseName>.json summary file directly, without touching
// the full per-dino folder under dino_snapshots\. What the companion
// app's list screens use day-to-day; ReadSnapshotJson above is for
// drilling into full history once a specific dino is picked.
std::string ReadDeadDinoSummaryJson(const std::wstring& steamId64, const std::wstring& baseName);
std::string ReadStoredDinoSummaryJson(const std::wstring& steamId64, const std::wstring& baseName);

// ── Live dino reference file (NEW — separate from the snapshot/restore
// system above) ─────────────────────────────────────────────────────────
// players\<steamId>\live_dino.json — a SINGLE always-overwritten file,
// updated frequently (see mod_dino_restore.cpp's kLiveUpdateIntervalMs),
// reflecting the player's current dino state. Purpose: a fast, always-
// current reference for things like a live prime/mutation tracker, and
// — the other half of why this exists — Health reaching 0 in this data
// is now the authoritative death signal for the snapshot system's own
// death transition, replacing the heartbeat's isAI/bIsDead-based
// detection (which turned out to have surprising semantics — the
// approach was unreliable).
// This file is NOT part of the capped snapshot history and is never
// moved/renamed on death/store/load — it just always reflects "right
// now," whatever that currently is (including a fresh 0-growth hatchling
// right after a death, once the player respawns).
void WriteLiveDinoFile(const std::wstring& steamId64, const std::string& jsonText);
std::string ReadLiveDinoJson(const std::wstring& steamId64);

// ── MySQL Transfer page — live dino group ─────
// No merge: one record per player. A player present on both sides
// with different contents is skipped and reported; structurally identical
// JSON (key order/whitespace ignored — MySQL's JSON column re-normalises
// text) counts silently. Note live dino data is volatile by design (rewritten
// every few seconds while a player is in-game), so a "different contents"
// skip is expected for any player who has played since the other side was
// last written — that is accurate, not an error. Key in transferredKeys: steamId64.
void   LiveDinoTransferCount(ETUM::transfer::Counts& out);
void   LiveDinoTransfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& out);
size_t LiveDinoTransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys);

// ── MySQL Transfer page — dino lives group ──
// One item = one LIFE ((steamId64, baseName)) moved together with ALL of its
// captures, its current state (active/dead/stored/tempstore), its snapshot
// key, and its custom-name/favorite/admin-gift meta. No merge: a life
// on both sides is "identical" only if state AND the full set of capture
// timestamps match; otherwise it is skipped and reported. Captures go
// through the existing mode-aware dbInsertSnapshot / dbListSnapshotTimestamps /
// dbReadSnapshotJsonByEpoch, so blob vs wide is handled by the same code that
// handles it in normal operation — nothing is duplicated here.
// Known losses: MySQL's created_at is reset to transfer time (the file format
// has no equivalent); meta attached to an active/tempstore life has no file
// representation and is not written to files.
// Key in transferredKeys: "<steamId64>|<baseName>".
void   DinoLivesTransferCount(ETUM::transfer::Counts& out);
void   DinoLivesTransfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& out);
size_t DinoLivesTransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys);

// ── Dead-dino player metadata (NEW — custom names + favorites) ──────────
// players\<steamId>\dead_dinos_meta.json — a JSON array of flat objects,
// [{"baseName":"...","customName":"...","favorited":true}, ...], one entry
// per dead dino the player has customized in SOME way (renamed and/or
// favorited — a dead dino with neither has no entry at all, not a
// default-valued one, keeping the file small for a player who never
// touches this feature). Deliberately separate from dead_dinos\<base>.json
// (the snapshot summary) — per this file's own note above, a
// display-name feature should be app-side metadata keyed by baseName, NOT
// anything that touches the actual snapshot folders, so nothing about the
// existing dead-dino capture/eviction path has to change to support it.
struct DeadDinoMeta {
    std::wstring customName;   // empty if never renamed
    bool         favorited = false;
};

// Fixed cap (person-specified, not config — same tier as
// kStoredLoadDisplacementGrowthThreshold above). Enforced by
// SetDeadDinoFavorite; ListMyDeadDinos/EnforceDeadCapShared just trust
// whatever's on disk already satisfies it.
// Was kMaxFavoriteDeadDinos. Now companion.ini
// [dino_restore] max_favorite_dead_dinos.

enum class DinoMetaResult { Ok, NotFound, FavoriteCapReached };

// Both verify baseName actually has a real dead_dinos\<baseName>.json
// entry first (nothing to rename/favorite otherwise) — NotFound covers
// both "never died" and "evicted by EnforceDeadCapShared already" (the
// latter is the ordinary, expected way a non-favorited old dino
// eventually goes away — see EnforceDeadCapShared's own updated comment
// on why favorited ones are now skipped there).
DinoMetaResult SetDeadDinoCustomName(const std::wstring& steamId64, const std::wstring& baseName,
    const std::wstring& customName);
DinoMetaResult SetDeadDinoFavorite(const std::wstring& steamId64, const std::wstring& baseName,
    bool favorited);

struct DeadDinoInfo {
    std::wstring baseName;
    std::wstring species;              // ExtractSpeciesName(classPath) from the dead_dinos\<base>.json content itself, not a baseName split — see .cpp
    std::wstring customName;           // empty if never renamed
    bool         favorited = false;
    uint64_t     diedAtEpochMs = 0;    // the snapshot's own capturedAtMs (death moment), not filesystem mtime
    // DinoFullSnapshot::howDied straight out of the same
    // dead_dinos\<base>.json this row is already parsed from — so it costs
    // nothing extra to surface here, and the list row and the detail page
    // can never disagree about who killed this dino.
    // Empty for any dino that died before the kill feed existed; the
    // client renders that the same way it renders an unattributed death.
    std::string  howDied;
};

// The companion app's player-facing (non-admin, self-only) Dead Dinos
// panel. IMPORTANT: reads ONLY the flat dead_dinos\<baseName>.json summary
// files (the single newest-at-death snapshot for each dino that's ever
// died) — NOT dino_snapshots\<base>_dead\'s own per-life timestamped
// history folder. Those per-life folders are what ListDeadDinos above (the
// ADMIN restore/drill-down flow) reads, since an admin restore benefits
// from picking an earlier point within one dino's life; this panel just
// needs "the list of dinos that have died," one row each, which is exactly
// what dead_dinos\ already is. Sorted by species (ascending, ordinal) then
// by diedAtEpochMs DESCENDING within species (newest death first) — the
// project owner's explicit sort spec.
std::vector<DeadDinoInfo> ListMyDeadDinos(const std::wstring& steamId64);

// ── Dino Storage — player-facing list (parallel to ListMyDeadDinos above,
// reading the flat stored_dinos\<baseName>.json files rather than
// dino_snapshots\<base>_stored\'s own per-life history — same "just the
// one canonical snapshot, not snapshot-browsing" simplicity as dead dinos'
// own player-facing list). UPDATE: now supports renaming (customName),
// same as dead dinos — NOT favoriting, which stays dead-dino-only (there's
// no auto-wipe for "_stored" folders to protect against — see
// EnforceDeadCapShared's own comment: "*_stored is uncapped by this
// module" — so favoriting would have nothing to actually protect here).
// ─────────────────────────────────────────────────────────────────────
struct StoredDinoMeta {
    std::wstring customName;   // empty if never renamed

    /// placed by an admin rather than stored by the
    /// player. Does not count against their storage cap.
    ///
    /// Lives in the meta file rather than in the snapshot JSON because the
    /// snapshot is a DinoFullSnapshot and is round-tripped by restore/apply
    /// code that has no business knowing how the dino got there. The meta
    /// file already exists for exactly this kind of side-band fact.
    bool isAdminGift = false;
};

// players\<steamId>\stored_dinos_meta.json — same JSON-array-of-flat-
// objects shape as dead_dinos_meta.json, just without the favorited field.
DinoMetaResult SetStoredDinoCustomName(const std::wstring& steamId64, const std::wstring& baseName,
    const std::wstring& customName);

struct StoredDinoInfo {
    std::wstring baseName;
    std::wstring species;          // ExtractSpeciesName(classPath), same as DeadDinoInfo
    std::wstring customName;       // empty if never renamed
    uint64_t     storedAtEpochMs = 0; // the snapshot's own capturedAtMs (moment it was stored)
    bool         isAdminGift = false; // see StoredDinoMeta::isAdminGift
};

// How many stored dinos count against the player's slot cap — everything
// ListMyStoredDinos returns EXCEPT admin gifts.
//
// Its own function rather than a filter at the call site: the cap is checked
// in one place today and getting it wrong there is silent (a player quietly
// unable to store, or able to store past their cap). A named function is
// harder to forget than a predicate someone has to remember to copy.
// Creates a stored dino from a snapshot with no active dino involved —
// the Dino Creation path. Returns the new base name, or empty on failure.
//
// Every other way into stored\ moves an existing active folder; this makes
// one from nothing, because an admin-authored dino was never alive.
std::wstring CreateStoredDinoFromSnapshot(const std::wstring& steamId64,
    const std::string& snapshotJson, const std::string& classPathA, uint64_t nowWallClockMs);

int CountStoredAgainstCap(const std::wstring& steamId64);

// Tags an already-stored dino as an admin gift. Returns false when there is
// no such stored entry.
bool MarkStoredDinoAsAdminGift(const std::wstring& steamId64, const std::wstring& baseName);

// Sorted newest-stored-first — there's no species grouping need here (no
// UI request for one, unlike Dead Dinos), so no secondary sort key.
std::vector<StoredDinoInfo> ListMyStoredDinos(const std::wstring& steamId64);

// ── Dino Storage (NEW) ───────────────────────────────────────────────────
// Every player starts with companion.ini's [dino_storage] default_slots
// storage slots for free; the Point Shop lets them buy more, one at a
// time, up to max_slots total (default + purchased combined). This class
// only tracks the PURCHASED count — see mod_companion_config.h's own
// comment on the three config fields for the rest.
class DinoStorageSlotsCache {
public:
    // Warm-loads from disk (PlayerStore::PeekPurchasedStorageSlots) on
    // first touch this process run — same lazy warm-start contract as
    // mod_companion_points.h's PointsCache/PlaytimeCache.
    int GetOrLoad(const std::wstring& steamId64);

    // Applies delta and returns the new purchased-slot count. Caller
    // (handleBuyStorageSlot, mod_companion_server.cpp) is responsible for
    // the points deduction and the max_slots ceiling check BEFORE calling
    // this — this class only tracks the count, same division of
    // responsibility as PointsCache::ApplyDelta not floor-checking either.
    int ApplyDelta(const std::wstring& steamId64, int delta);

private:
    std::mutex                              m_mtx;
    std::unordered_map<std::wstring, int>   m_purchased;
};

extern DinoStorageSlotsCache g_dinoStorageSlots;

// Total slots this player currently has RIGHT NOW: config's default_slots +
// g_dinoStorageSlots.GetOrLoad(steamId), clamped at config's max_slots
// (clamped rather than asserted, in case an admin ever lowers max_slots
// below what someone already purchased — they keep whatever they already
// have stored, per StoreDino's own "can't store MORE than this" check, but
// this total display never claims more slots exist than the admin now
// allows).
int GetTotalStorageSlots(const std::wstring& steamId64);

} // namespace ETUM::dino_folders
