#pragma once
// ============================================================
// PURPOSE: — captures a full snapshot of each connected player's
//          dinosaur state, persisted to disk, so an admin can restore a player's
//          dino to a recent-past state.
//
// Notes:
//   TWO CAPTURE TRACKS: Track B is the primary one and Track A is kept
//   as a backup:
//             Track B (PRIMARY, this file's main content) — hooks
//             TISaveManager:GetCharacterData (mod_hooks.cpp's
//             HookedGetCharacterData) and parses the complete FTIPlayerData
//             struct the engine hands back. This is the near-total capture
//             — for the full
//             field-offset table and how it was confirmed (a person-
//             supplied ScriptStruct dump of TIPlayerData and every one of
//             its sub-structs, cross-referenced against independent
//             UE4SS-Lua documentation).
//             Track A (FALLBACK) — the
//             pre-existing manual ring buffer (DinoSnapshot/Feed/
//             GetHistory/FindNearest/ClearHistory below), fed by
//             mod_heartbeat.cpp's own poll reads. Deliberately NOT wired
//             into an active trigger condition yet (e.g. "kick
//             in if Track B hasn't produced a snapshot for an online
//             player within N seconds") — that logic is a reasonable next
//             step once Track B itself is confirmed working end-to-end,
//             not before.
//   REVISED — hooking doesn't work here. GetCharacterData returns a
//   struct BY VALUE, and the original plan was to hook rather than
//   call it (avoiding a return-buffer-allocation risk). Confirmed
//   by live testing that this never fires: the engine's internal
//   save cycle calls the real C++ implementation directly,
//   bypassing the reflected UFunction dispatch a native-body hook
//   intercepts (a known UE modding gotcha — only Blueprint-graph
//   calls or explicit ProcessEvent/reflection invocations go
//   through the hooked address; direct C++-to-C++ calls from other
//   engine code don't). Pivoted to CALLING this function
//   ourselves via ProcessEvent — same technique already proven in
//   mod_camerapositionmath.cpp for UCurveFloat::GetFloatValue.
//   This reintroduces the buffer-ownership question the original
//   plan avoided, but it's solvable now that the full struct
//   layout is confirmed: zero-initialize a buffer sized for the
//   params + full FTIPlayerData, call via ProcessEvent, parse it
//   with the existing offset-based parser. See
//   CallAndCaptureNow()'s own comment on the resulting small,
//   deliberately-accepted memory leak (the struct's heap-backed
//   FString/TArray fields are never freed — this project doesn't
//   resolve GMalloc/FMemory::Free yet, and guessing at that risks
//   crashing the server, a worse outcome than a slow, small leak).
//   CALL TARGET: ProcessEvent(Object, Function, Params) needs a
//   live object to invoke the function ON. TISaveManager has
//   exactly one live instance in the entire game (confirmed via
//   the project's full UE4SS_ObjectDump.txt — no other class holds
//   a property referencing it, and every one of its functions
//   takes its data via explicit params rather than member state):
//   Default__TISaveManager, its Class Default Object. CDOs are
//   always alive for the process lifetime, so this is a
//   resolve-once-at-startup value, no per-call lookup needed —
//   see ScanResults::saveManagerCDO.
//   TRIGGERS: as specified, capture fires on
//   three conditions, all funneled through
//   MaybeCaptureFromHeartbeat() (called from
//   mod_heartbeat.cpp's pollSinglePlayer, which already computes
//   everything needed — live pawn pointer, alive/dead state):
//             "login"  — first valid-pawn poll seen for a player since
//                        connect (not the raw connect event itself, since
//                        a pawn may not exist yet at character-select).
//             "timer"  — periodic, kPeriodicCaptureIntervalMs (60s,
//                        matches the originally-planned Track A cadence).
//             "death"  — edge-triggered on the alive→dead transition
//                        (compares against the PREVIOUS poll's state via
//                        SnapshotStore::get(), called before ::update()
//                        overwrites it). Captures the dino's state at the
//                        moment death is first observed — as close to
//                        "the pawn is still fully readable" as this
//                        project's poll cadence allows.
//   "About to die" (a proactive low-health threshold, distinct
//   from the death-transition itself) is NOT implemented this
//   pass — it would need a live Health read wired into the fast
//   heartbeat poll loop, which currently reads no vitals at all
//   (Health is GAS-attribute-backed, needs its own ProcessEvent
//   call, same cost/complexity class as this whole feature) —
//   flagged as a reasonable next step, not half-built here.
//   FIELD LAYOUT: every offset below is transcribed directly from
//   the supplied ScriptStruct dumps — this
//   project's highest-confidence source tier (a direct,
//   build-specific memory dump), not inferred or guessed. Sub-
//   struct internals (Mutations, MutationRequirements,
//   NegativeEffects, SavedSkinEffects, SavedNutrientsStruct,
//   CustomizedData, EligiblePrimeData) are ALSO fully resolved —
//   there is no "opaque blob" fallback needed anywhere in this
//   struct; every field is individually named and typed.
//   PERSISTENCE: one file per snapshot, written into the
//   player's current per-dino-life folder — see
//   mod_dino_folders.h for the full active/dead/stored folder
//   lifecycle, caps, and the growth-threshold load-displacement
//   rule (revised from an earlier flat-layout design this file
//   originally had). This pass builds the folder groundwork and
//   the death-transition wiring only — restore/write-back
//   itself (actually applying a chosen snapshot back to a live
//   player via kill+respawn) is still not built.
//   STEAMID RESOLUTION: TIPlayerData carries its own SteamId field
//   (offset 0x08) — the captured struct is self-identifying, no
//   separate presence-registry lookup via the Character pointer
//   is required for attribution (though `characterPtr` is still
//   passed through and logged for cross-validation).
// ============================================================

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#include <optional>

namespace ETUM::dino_restore {

// ── Track B: full TIPlayerData snapshot ─────────────────────────────────────

struct LinearColorSnap {
    float r = 0, g = 0, b = 0, a = 0;
};

// FCustomizerDataBase, 200 bytes. Base-struct gap at 0x0-0x7 (this is the
// one dumped struct with a non-null super-struct pointer) — bIsFemale is
// the first field THIS struct itself declares, at 0x8.
struct CustomizerSnapshot {
    bool             isFemale = false;
    float            skinVariation = 0;
    int32_t          patternIndex = 0;
    int32_t          themeIndex = 0;
    LinearColorSnap  maleDisplayColor, markingsColor, bodyColor, flankColor,
                     underbellyColor, teethColor, mouthColor, clawsColor,
                     detail1Color, eyesColor;
    std::string      skinCode;
};

// FNutrientsValues, 36 bytes.
struct NutrientsSnapshot {
    float   carbValue = 0, proteinValue = 0, lipidValue = 0;
    uint8_t lastNutrientEaten = 0; // raw enum byte value
    bool    malnutrition = false;
    float   bonesValue = 0, cannibalValue = 0, magyValue = 0,
            rottenFleshValue = 0, mushroomsValue = 0;
};

// FNegativeEffects, 8 bytes — 8 sequential bools.
struct NegativeEffectsSnapshot {
    bool slovenly = false, fluidDeficient = false, hasCataracts = false,
         glassBones = false, isSickState = false, isHeadFractured = false,
         isBodyFractured = false, isLegsFractured = false;
};

// FReplicatedMutationsData, 160 bytes. Same struct type for both the live
// gameplay field (pawn.ReplicatedMutationsData) and TIPlayerData.Mutations
// — an earlier note incorrectly flagged these as different structs
// based on a stale size figure; they are the same type.
struct MutationsSnapshot {
    std::string slot1, slot2, slot3, slot4;
    std::string parentSlot1, parentSlot2, parentSlot3, parentSlot4;
    std::string elderSlot1A, elderSlot2A, elderSlot3A, elderSlot4A;
    std::string elderSlot1B, elderSlot2B, elderSlot3B, elderSlot4B;
    float photosyntheticTissueStatAdder = 0, photosynthesisStatAdder = 0,
          nocturnalStatAdder = 0, featherweightTimeReducer = 0,
          hydrodynamicSwimSpeedAdder = 0, canPitOrgan = 0, waderMultiplier = 0;
    bool  canDeciferHumanWriting = false;
};

// FMutationsRequirements, 40 bytes (only 28 accounted for by known fields; the other 8 bytes are
// unexplained, likely padding).
struct MutationRequirementsSnapshot {
    std::vector<std::string> unlockRequiredMutations;
    float fractureMovementTime = 0;
};

// FSkinEffects, 40 bytes — NOT cosmetic color data despite the
// "SavedSkinEffects" field name on TIPlayerData; this is environmental
// grime/wetness state.
struct SkinEffectsSnapshot {
    float wetAmount = 0, duckweedAmount = 0, dryDuckweedAmount = 0,
          mudAmount = 0, dryMudAmount = 0, bloodAmount = 0,
          dryBloodAmount = 0, dirtAmount = 0, dustAmount = 0, vomitAmount = 0;
};

// FEligiblePrimeElder-equivalent (EligiblePrimeData field), 12 bytes — 11
// bools (10 condition flags + 1 cached output) + 1 padding byte. Field
// order is inferred's declaration
// order (not independently re-confirmed byte-by-byte for THIS struct, but
// the 12-byte total size is a strong corroborating match).
struct EligiblePrimeSnapshot {
    bool cond1 = false, cond2 = false, cond3 = false, cond4 = false,
         cond5 = false, cond6 = false, cond7 = false, cond8 = false,
         cond9 = false, cond10 = false;
    bool isEligiblePrime = false;
};

// FTIEgg (Eggs array element). CONFIRMED from Shared-Solution-main's
// _simple_structs.hpp (RC::Unreal::TheIsle::FTIEgg) — bExists (bool,
// 0x00), Progress (float, 0x04), ProteinContent (float, 0x08),
// LipidContent (float, 0x0C), CarbContent (float, 0x10); total size 0x14
// (20 bytes). This struct exists so egg data has somewhere to round-trip
// through SerializeToJson/ParseJsonToSnapshot and the save-string
// serializer — an admin's manual edit (once the companion UI exposes
// these fields) will still flow through to a restore correctly.
//
// `exists` (bExists) is captured/stored faithfully for our own internal
// format's fidelity, but is deliberately NOT emitted into the save-string
// — the confirmed save-string schema sample (handoff doc) has no
// "ExistsN"/"bExistsN" key for any egg slot at all, so how (or whether)
// StringToPlayerData infers existence from Progress/Carb/Lipid/Protein
// being nonzero is unconfirmed; fabricating a key not in the real sample
// risks StringToPlayerData rejecting/mis-parsing the whole string, same
// conservative posture as lastNutrientEaten's "EN_None" fallback below.
struct EggSnapshot {
    bool exists = false;
    float progress = 0, protein = 0, lipid = 0, carb = 0;
};

// Mirrors FTIPlayerData in full (Eggs/PersistentInventoryData intentionally
// excluded — low priority, not restore-critical).
struct DinoFullSnapshot {
    uint64_t    capturedAtMs = 0;      // wall-clock epoch ms (NOT GetTickCount64 — deliberate, see mod_dino_restore.cpp's WallClockEpochMs() comment)
    std::string captureReason;         // "login" | "timer" | "death" — see MaybeCaptureFromHeartbeat
    std::string steamId;               // from the struct's own SteamId field — self-identifying
    uintptr_t   characterPtr = 0;       // cross-validation only, not persisted as authoritative identity

    int32_t     key = 0;
    int32_t     id = 0;
    int32_t     mateId = 0;
    std::string mateName;
    std::string classPath;
    std::vector<int32_t> ancestors;

    CustomizerSnapshot customizer;

    double  locX = 0, locY = 0, locZ = 0;  // FVector, double-precision (UE5 fork)
    float   yaw = 0;
    float   growth = 0;
    float   health = 0;
    float   stamina = 0;
    float   hunger = 0;
    float   thirst = 0;
    float   oxygen = 0;
    float   blood = 0;
    float   lockedDamage = 0;
    float   maxStamina = 0, maxHunger = 0, maxThirst = 0;
    int32_t groupId = 0;
    float   mouthGore = 0;
    std::vector<float> bleedingDamages;
    std::vector<float> bleedingTimers;
    float   vomitDuration = 0;

    NutrientsSnapshot nutrients;

    float   headFracturedHealth = 0, bodyFracturedHealth = 0, legsFracturedHealth = 0;
    float   dietMeter = 0;
    float   special1 = 0;
    float   hallucinationMeter = 0;

    NegativeEffectsSnapshot negativeEffects;
    MutationsSnapshot mutations;
    MutationRequirementsSnapshot mutationRequirements;

    float   mutationProlificReproductionChild = 0;

    SkinEffectsSnapshot skinEffects;

    float   wetDirection = 0;
    bool    isSheltered = false;
    bool    canUseSpawnCode = false;
    int32_t spawnCodeTimesUsed = 0;
    int32_t elderReplicationStacksAmount = 0;

    EligiblePrimeSnapshot eligiblePrime;

    // Eggs[0..3] — see EggSnapshot's own comment above. NOW populated by
    // ParseFullSnapshot (Shared-Solution-main confirmed FTIEgg's layout).
    // Max 4 slots read even if the live TArray has more/fewer — extras
    // beyond index 3 are silently dropped (matches the save-string
    // schema's fixed 4-slot shape; the game's own clutch-size limits mean
    // this should rarely if ever actually truncate real data).
    EggSnapshot eggs[4];

    // [Dead Dinos detail view — "How you died"] Custom field, NOT sourced
    // from the game at all (no known engine field for cause of death) —
    // person's own request: "a custom field we can make functional later,
    // it simply tracks how the player died." Currently always empty
    // (nothing populates it yet); the companion app displays "Unknown"
    // for an empty value rather than a blank field. Round-trips through
    // SerializeToJson/ParseJsonToSnapshot like every other field so it's
    // ready to receive real data (e.g. from a future kill-attribution
    // hook) without another schema change.
    std::string howDied;
};

// Called from mod_heartbeat.cpp's pollSinglePlayer, once per poll, for
// every player with a valid (non-admin-pawn) pawn. Internally decides
// whether this poll should trigger a capture (login/timer/death — see
// and, if so, calls GetCharacterData via ProcessEvent and persists
// a snapshot file. Cheap to call every poll when no capture is due — the
// decision itself is just a few integer/bool comparisons under a mutex;
// the actual engine call + file write only happens when `doCapture` comes
// out true.
//   wasAliveBefore/isAliveNow — pollSinglePlayer already computes both
//   (isAliveNow is this poll's out.isAlive; wasAliveBefore should be
//   read from SnapshotStore::get() BEFORE calling SnapshotStore::update()
//   with the new state, or the death transition can never be detected).
void MaybeCaptureFromHeartbeat(const std::wstring& steamId64, uintptr_t pawnPtr);

// Unthrottled — forces an immediate capture attempt on
// pawnPtr right now, bypassing MaybeCaptureFromHeartbeat's throttle
// entirely. Exists specifically so a caller needing a GUARANTEED fresh
// capture attempt (e.g. handleAdminRestoreDino seeding the
// FCustomizerDataBase vtable cache on a cold session — see
// mod_dino_restore.cpp's s_customizerVtable comment) doesn't silently
// no-op just because the heartbeat happened to poll this same pawn
// recently. Returns whatever the underlying capture itself returns
// (false on read failure — pawn invalid, not a dinosaur, etc.).
bool ForceCaptureNow(const std::wstring& steamId64, uintptr_t pawnPtr);

// Call on player disconnect/eviction (mirrors ClearHistory below) so a
// reconnecting player is treated as a fresh "login" rather than resuming
// stale timer/login-seen state from their previous session.
void ClearCaptureTrack(const std::wstring& steamId64);

// Whether steamId64's most recently
// captured active dino has the "Cannibalistic" mutation in ANY of its 12
// mutation-name fields (slot1..4, parentSlot1..4, elderSlot1A/B..4A/B) —
// not just slot1..4. [Correction] Entombing keeps a dino's mutations but
// can re-derive which field each one lands in, so slot1..4 alone isn't
// safe to assume covers "currently has it" post-entomb; see
// CallAndCaptureNow's own comment for the full field list reasoning.
// Backed by a cache populated as a side effect of CallAndCaptureNow's
// existing periodic full capture (see MaybeCaptureFromHeartbeat) —
// deliberately NOT a fresh GetCharacterData call of its own. That call is
// an expensive game-thread UFunction invocation; piggybacking on the
// capture that already happens every dinoLiveUpdateIntervalMs (rather
// than firing one per player on every ~3-5s map poll) means this can lag
// up to one capture interval behind the dino's actual current mutation
// set. Accepted as fine: the mutation is a permanent choice made once at
// maturity, so "eventually accurate, cheaply" beats "always accurate,
// expensively" here.
// [Correction — respawn/entomb] That lag applies only WITHIN one dino's
// life. Across a life change (death->new dino, or entomb) the cache is
// cleared to false SYNCHRONOUSLY the moment MaybeCaptureFromHeartbeat
// notices the pawn address changed — deliberately not left showing the
// PREVIOUS dino's value until the next periodic capture catches up, per
// the project's own instruction that a dino without the mutation must
// never be shown as having it. MaybeCaptureFromHeartbeat also forces an
// immediate out-of-band capture on that same pawn-change edge, so the
// window where a genuinely-cannibal new/entombed dino reads back false
// is normally just that one capture, not a full interval.
// Returns false for a steamId64 that's never had a successful capture
// yet (fresh login, or the player isn't currently possessing a dinosaur
// pawn) — same "absent = assume not dangerous" default
// GET_LIVE_MAP_POSITIONS' species-mode filter relies on.
bool HasCannibalMutationCached(const std::wstring& steamId64);

// The
// health<=0/blood<=0 verdict from this file's own death edge (see that
// comment for why blood is checked at all), cached every time this file's
// periodic capture runs — i.e. refreshed on the SAME cadence as
// everything else this cache backs (dinoLiveUpdateIntervalMs, 5s default,
// or immediately on a pawn-change/login edge), NOT on every heartbeat
// tick. Deliberately not a live per-call check: as requested the
// existing slower, already-running capture cycle's own answer, not a new
// engine call at heartbeat's 50ms cadence. Returns false (nothing cached
// yet) for a steamId64 with no capture yet this session — caller decides
// the fallback, same as HasCannibalMutationCached/GetCachedWorldPosition.
bool GetCachedAlive(const std::wstring& steamId64, bool& outAlive);

// steamId64's most recently captured
// active dino's species (ExtractSpeciesName(classPath) — same source of
// truth the dead-dino roster uses), or an empty wstring if never
// captured yet. Same cache/cadence/reasoning as HasCannibalMutationCached
// just above, INCLUDING the respawn/entomb clear-on-pawn-change behavior
// — see that one's comment.
std::wstring GetCachedSpecies(const std::wstring& steamId64);

// Last captured raw world position (UE units) for a player,
// from GetCharacterData's own TIPlayerData.Location — the one position
// source in this codebase verified against the game's own Asset Location
// display. Returns false if nothing has been captured for this player yet
// (fresh login before the first capture, or a player with no live dino).
// Axis mapping, confirmed by that same comparison: X = the game's "Long",
// Y = "Lat", Z = "Alt".
// outAgeMs, when supplied, receives how long ago this position was
// captured. Callers comparing it against the live heartbeat read MUST
// check it: the capture refreshes on dinoLiveUpdateIntervalMs (5s by
// default) while the heartbeat refreshes every 50ms, so on a moving player
// the two legitimately differ by however far they travelled in between.
// Treating that as a discrepancy produces a stream of false alarms.
bool GetCachedWorldPosition(const std::wstring& steamId64, double& outX, double& outY, double& outZ,
                            long long* outAgeMs = nullptr);

// Look up a previously-decoded FName's (ComparisonIndex, Number) by its
// resolved string — see mod_dino_restore.cpp's s_fnameCache comment for
// the full rationale. Returns false (leave the caller's slot as "None")
// on a cache miss; NEVER guesses or fabricates an index. `name` empty is
// always a miss (an empty string means "None"/unset, not a real FName).
bool LookupCachedFName(const std::string& name, int32_t& outCompIdx, int32_t& outNumber);

// Real vtable pointer for FCustomizerDataBase, captured
// from a live instance the first time one is read — see
// mod_dino_restore.cpp's s_customizerVtable comment for the full
// rationale (FCustomizerDataBase inherits Epic's FTableRowBase, which has
// virtual methods, so every instance needs a real, non-null vtable
// pointer as its first 8 bytes — critical for the WRITE side, which
// builds a fresh instance from scratch rather than reading an existing
// one). Returns false if no CustomizerData has been captured yet this
// session — callers MUST treat that as "cannot safely build this struct
// yet", never fall back to zero/null.
bool GetCachedCustomizerVtable(uintptr_t& outVtable);

// Every distinct FName string currently cached
// (see s_fnameCache) — sourced entirely from names this session has
// actually decoded read-side, so every entry is guaranteed writable via
// LookupCachedFName (nothing here can produce a cache-miss downstream).
// Used to populate the admin panel's mutation-slot dropdowns instead of a
// hardcoded/potentially-stale name list. Alphabetical, for a stable UI.
std::vector<std::string> ListCachedFNames();

// Inverse of SerializeToJson (mod_dino_restore.cpp, internal — this is the
// only externally-callable direction, since restoring is the only
// cross-file consumer of a snapshot's on-disk JSON; capture's own
// SerializeToJson call stays internal to that file). Returns false on any
// structural JSON parse failure (see mod_json_value.h) — callers must
// treat that as "corrupt/unreadable snapshot file", not crash.
bool ParseJsonToSnapshot(const std::string& jsonText, DinoFullSnapshot& out);

//
// Serializes a DinoFullSnapshot into the engine's OWN save-string JSON
// schema — the exact format UTISaveManager::StringToPlayerData/
// PlayerDataToString read and write, confirmed via a real captured
// example (see handoff doc's "Confirmed save-string JSON schema" section
// for the full annotated sample + every naming/shape divergence from this
// project's own internal SerializeToJson format: flat X/Y/Z, the "ERROR"
// mate-name sentinel, HallucinationStatus vs hallucinationMeter,
// bPrimeConditionN vs cond1..cond10, mutation slots as readable name
// strings rather than FName-cache indices, and the flattened Egg0..3
// slots). Intended to be handed to StringToPlayerData via ProcessEvent
// (mod_dino_apply.cpp's RestoreDinoFromSnapshot) to get back a fully
// engine-constructed FTIPlayerData — never written to disk directly, and
// NOT the inverse of ParseJsonToSnapshot above (that pairs with
// SerializeToJson/this project's own internal format instead).
// Egg0..3 fields are now sourced from DinoFullSnapshot.eggs(see
// EggSnapshot's own comment) — real values if an admin has edited them,
// zeros ("no eggs") otherwise, since capture doesn't populate them yet.
// lastNutrientEaten is always emitted as "EN_None" regardless of the
// captured raw value, since only that one enum name is actually confirmed
// (see handoff doc) and a wrong guessed name risks StringToPlayerData
// rejecting/mis-parsing the whole string.
std::string SerializeSnapshotToSaveString(const DinoFullSnapshot& s);


// ── Track A: manual ring-buffer capture (FALLBACK) ─────────────
// One historical snapshot of a single
// player's dino state, fed by mod_heartbeat.cpp's own poll reads — no new
// offset reads are introduced by this feature.
struct DinoSnapshot {
    uint64_t timestampMs = 0;
    float    posX = 0.f, posY = 0.f, posZ = 0.f;  // Mumble-space (see mod_coord_converter.h) for consistency with existing snapshots
    float    growth = 0.f;
    bool     isAlive = false;
    int32_t  groupId = 0;
};

// Placeholder sizing — at 1 snapshot/60s this gives ~50 minutes of history
// per player at negligible memory cost.
// Was kRingCapacity. Now companion.ini [dino_restore]
// snapshot_ring_capacity — it bounds disk usage per player.
// Was kSnapshotIntervalSec. Now companion.ini
// [dino_restore] snapshot_interval_ms (milliseconds, not seconds).

// Called from mod_heartbeat.cpp's existing poll cycle (NOT yet wired in —
// groundwork only) with a fully-computed
// snapshot for one player. Pushes into that player's ring buffer, evicting
// the oldest entry past kRingCapacity.
void Feed(const std::wstring& steamId64, const DinoSnapshot& snap);

// Returns up to kRingCapacity historical snapshots for a player, oldest
// first. Empty if the player has no history yet.
std::deque<DinoSnapshot> GetHistory(const std::wstring& steamId64);

// Returns the snapshot closest to (but not after) `targetTimestampMs` for
// the given player, if any exists.
std::optional<DinoSnapshot> FindNearest(const std::wstring& steamId64, uint64_t targetTimestampMs);

// Drops all history for a player (call on disconnect/eviction — see
// PresenceRegistry::setEvictCallback in mod_main.cpp — NOT yet wired in).
void ClearHistory(const std::wstring& steamId64);


// ── TIPlayerData field offsets (shared: read side in mod_dino_restore.cpp,
// write side in mod_dino_apply.cpp) ─────────────────────────────────────────
// Every value here is transcribed directly from the supplied
// ScriptStruct dumps — see mod_dino_restore.h and
// for the full table + sourcing.
// Named exactly after the struct field they correspond to, so this block
// can be diffed against the doc's table directly.
namespace off {
    // These are plain variables, not constants: offsets.ini overrides them at startup.
    // TIPlayerData top-level fields
    inline uintptr_t Key                              = 0x00;
    inline uintptr_t SteamId                           = 0x08;
    inline uintptr_t ID                                = 0x18;
    inline uintptr_t MateId                            = 0x1C;
    inline uintptr_t MateName                          = 0x20;
    inline uintptr_t Class                             = 0x30;
    inline uintptr_t Ancestors                         = 0x40;
    inline uintptr_t CustomizedData                    = 0x50;
    inline uintptr_t Location                          = 0x118;
    inline uintptr_t Yaw                                = 0x130;
    inline uintptr_t Growth                             = 0x134;
    inline uintptr_t Health                             = 0x138;
    inline uintptr_t Stamina                            = 0x13C;
    inline uintptr_t Hunger                             = 0x140;
    inline uintptr_t Thirst                             = 0x144;
    inline uintptr_t Oxygen                             = 0x148;
    inline uintptr_t Blood                              = 0x14C;
    inline uintptr_t LockedDamage                       = 0x150;
    inline uintptr_t MaxStamina                         = 0x154;
    inline uintptr_t MaxHunger                          = 0x158;
    inline uintptr_t MaxThirst                          = 0x15C;
    inline uintptr_t GroupId                            = 0x160;
    inline uintptr_t MouthGore                          = 0x164;
    inline uintptr_t BleedingDamages                    = 0x168;
    inline uintptr_t BleedingTimers                     = 0x178;
    inline uintptr_t VomitDuration                      = 0x188;
    inline uintptr_t SavedNutrientsStruct               = 0x18C;
    inline uintptr_t HeadFracturedHealth                = 0x1B0;
    inline uintptr_t BodyFracturedHealth                = 0x1B4;
    inline uintptr_t LegsFracturedHealth                = 0x1B8;
    inline uintptr_t DietMeter                          = 0x1BC;
    inline uintptr_t Special1                           = 0x1C0;
    inline uintptr_t HallucinationMeter                 = 0x1C4;
    inline uintptr_t NegativeEffects                    = 0x1C8;
    inline uintptr_t Mutations                          = 0x1D0;
    inline uintptr_t MutationRequirements               = 0x270;
    inline uintptr_t MutationProlificReproductionChild  = 0x298;
    inline uintptr_t SavedSkinEffects                   = 0x29C;
    inline uintptr_t WetDirection                       = 0x2C4;
    inline uintptr_t bIsSheltered                       = 0x2C8;
    inline uintptr_t bCanUseSpawnCode                   = 0x2C9;
    inline uintptr_t SpawnCodeTimesUsed                 = 0x2CC;
    inline uintptr_t ElderReplicationStacksAmount       = 0x2D0;
    inline uintptr_t EligiblePrimeData                  = 0x2D4;
    // TArray<FTIEgg> HEADER only (16 bytes) — CONFIRMED (offset table, and independently corroborated by
    // Shared-Solution-main's FTIPlayerData.hpp field-declaration order:
    // EligiblePrimeData, then Eggs, then PersistentInventoryData last —
    // exact match). Per-element FTIEgg layout is ALSO now confirmed (see
    // EggSnapshot's own comment) — stride 0x14 (20 bytes) per element.
    inline uintptr_t Eggs                               = 0x2E0;
    // Size of the buffer used to receive a TIPlayerData return value: a little more than
    // the last field's end. Loaded from offsets.ini [TIPlayerData] ReturnBufferSize.
    inline uintptr_t ReturnBufferSize                   = 0x310;
    // Size of one TIPlayerData value (offsets.ini [TIPlayerData] StructSize).
    inline uintptr_t StructSize                         = 0x300;

    // FCustomizerDataBase (relative to CustomizedData's own base)
    namespace cust {
        inline uintptr_t Size = 0xC8;   // size of the whole struct (offsets.ini [CustomizerDataBase] Size)
        inline uintptr_t bIsFemale       = 0x08;
        inline uintptr_t SkinVariation   = 0x0C;
        inline uintptr_t PatternIndex    = 0x10;
        inline uintptr_t ThemeIndex      = 0x14;
        inline uintptr_t MaleDisplayColor= 0x18;
        inline uintptr_t MarkingsColor   = 0x28;
        inline uintptr_t BodyColor       = 0x38;
        inline uintptr_t FlankColor      = 0x48;
        inline uintptr_t UnderbellyColor = 0x58;
        inline uintptr_t TeethColor      = 0x68;
        inline uintptr_t MouthColor      = 0x78;
        inline uintptr_t ClawsColor      = 0x88;
        inline uintptr_t Detail1Color    = 0x98;
        inline uintptr_t EyesColor       = 0xA8;
        inline uintptr_t SkinCode        = 0xB8;
    }
    // FNutrientsValues (relative to SavedNutrientsStruct's own base)
    namespace nutr {
        inline uintptr_t CarbValue         = 0x00;
        inline uintptr_t ProteinValue      = 0x04;
        inline uintptr_t LipidValue        = 0x08;
        inline uintptr_t LastNutrientEaten = 0x0C;
        inline uintptr_t bMalnutrition     = 0x0D;
        inline uintptr_t BonesValue        = 0x10;
        inline uintptr_t CannibalValue     = 0x14;
        inline uintptr_t MagyValue         = 0x18;
        inline uintptr_t RottenFleshValue  = 0x1C;
        inline uintptr_t MushroomsValue    = 0x20;
    }
    // FNegativeEffects (relative to NegativeEffects' own base)
    namespace neg {
        inline uintptr_t bSlovenly        = 0x0;
        inline uintptr_t bFluidDeficient  = 0x1;
        inline uintptr_t bHasCataracts    = 0x2;
        inline uintptr_t bGlassBones      = 0x3;
        inline uintptr_t bIsSickState     = 0x4;
        inline uintptr_t bIsHeadFractured = 0x5;
        inline uintptr_t bIsBodyFractured = 0x6;
        inline uintptr_t bIsLegsFractured = 0x7;
    }
    // FReplicatedMutationsData (relative to Mutations' own base)
    namespace mut {
        inline uintptr_t MutationSlot1       = 0x00;
        inline uintptr_t MutationSlot2       = 0x08;
        inline uintptr_t MutationSlot3       = 0x10;
        inline uintptr_t MutationSlot4       = 0x18;
        inline uintptr_t ParentMutationSlot1 = 0x20;
        inline uintptr_t ParentMutationSlot2 = 0x28;
        inline uintptr_t ParentMutationSlot3 = 0x30;
        inline uintptr_t ParentMutationSlot4 = 0x38;
        inline uintptr_t ElderMutationSlot1A = 0x40;
        inline uintptr_t ElderMutationSlot2A = 0x48;
        inline uintptr_t ElderMutationSlot3A = 0x50;
        inline uintptr_t ElderMutationSlot4A = 0x58;
        inline uintptr_t ElderMutationSlot1B = 0x60;
        inline uintptr_t ElderMutationSlot2B = 0x68;
        inline uintptr_t ElderMutationSlot3B = 0x70;
        inline uintptr_t ElderMutationSlot4B = 0x78;
        inline uintptr_t PhotosyntheticTissueStatAdder = 0x80;
        inline uintptr_t PhotosynthesisStatAdder        = 0x84;
        inline uintptr_t NocturnalStatAdder             = 0x88;
        inline uintptr_t FeatherweightTimeReducer       = 0x8C;
        inline uintptr_t HydrodynamicSwimSpeedAdder     = 0x90;
        inline uintptr_t CanPitOrgan                    = 0x94;
        inline uintptr_t WaderMultiplier                = 0x98;
        inline uintptr_t bCanDeciferHumanWriting        = 0x9C;
    }
    // FMutationsRequirements (relative to MutationRequirements' own base)
    namespace mutreq {
        inline uintptr_t UnlockRequiredMutations = 0x00;
        inline uintptr_t FractureMovementTime    = 0x18;
    }
    // FSkinEffects (relative to SavedSkinEffects' own base)
    namespace skinfx {
        inline uintptr_t WetAmount         = 0x00;
        inline uintptr_t DuckweedAmount    = 0x04;
        inline uintptr_t DryDuckweedAmount = 0x08;
        inline uintptr_t MudAmount         = 0x0C;
        inline uintptr_t DryMudAmount      = 0x10;
        inline uintptr_t BloodAmount       = 0x14;
        inline uintptr_t DryBloodAmount    = 0x18;
        inline uintptr_t DirtAmount        = 0x1C;
        inline uintptr_t DustAmount        = 0x20;
        inline uintptr_t VomitAmount       = 0x24;
    }
    // FTIEgg (relative to one element of the Eggs array)
    namespace egg {
        inline uintptr_t bExists        = 0x00;
        inline uintptr_t Progress       = 0x04;
        inline uintptr_t ProteinContent = 0x08;
        inline uintptr_t LipidContent   = 0x0C;
        inline uintptr_t CarbContent    = 0x10;
        inline uintptr_t Stride         = 0x14;   // bytes per array element
    }
} // namespace off

// Parameter layouts of the TISaveManager functions the mod calls (the position of each
// parameter and of the return value inside the call's parameter block). Loaded from
// offsets.ini, sections [GetCharacterData], [PlayerDataToString], [StringToPlayerData].
namespace fn {
    inline uintptr_t GetCharacterData_Character    = 0x00;
    inline uintptr_t GetCharacterData_bForceSafe   = 0x08;
    inline uintptr_t GetCharacterData_ReturnValue  = 0x10;
    inline uintptr_t PlayerDataToString_PlayerData  = 0x00;
    inline uintptr_t PlayerDataToString_ReturnValue = 0x300;
    inline uintptr_t StringToPlayerData_String      = 0x00;
    inline uintptr_t StringToPlayerData_ReturnValue = 0x10;
}

// Registers every off:: and fn:: value with the layout loader (see mod_layouts.h), so offsets.ini
// can override the built-in values above.
void RegisterLayouts();

} // namespace ETUM::dino_restore
