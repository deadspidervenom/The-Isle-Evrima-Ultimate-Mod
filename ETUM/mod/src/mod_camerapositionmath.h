#pragma once
// ============================================================
// PURPOSE: "Advanced_Boom" camera mode — a third camera_mode option
//          alongside "basic" and "boom" (see mod_config.h/mod_heartbeat.cpp).
//          Computes a live, per-dino, per-growth-stage boom-arm distance by
//          reading and sampling THAT PAWN'S OWN camera curve assets at
//          runtime, instead of a hardcoded per-species distance table.
//
// WHY NOT A HARDCODED TABLE (deliberate design decision):
//   An earlier draft of this feature considered hand-transcribing sampled
//   curve values per species into a static table. That approach goes stale
//   the moment a game update changes any species' camera curve — the whole
//   point of this file is that it re-derives the answer from the live
//   curve object every time a NEW curve pointer is seen, so it can never
//   drift out of sync with the shipped game data. The only thing baked in
//   here is the ENGINE-LEVEL field layout (which offsets hold which curve
//   pointers, and how to call UCurveFloat::GetFloatValue) — never a
//   per-species number.
//
// NOTE ON mod_test_logging.*: that module is an explicitly TEMPORARY
// diagnostic tool (see its own header comment) and must not be depended on.
// This file reimplements the handful of techniques it demonstrated
// (GUObjectArray FName scan for GetFloatValue, calling it via ProcessEvent,
// FString/FName decoding) as its own self-contained, production code path.
// Nothing in this file includes or calls into mod_test_logging.*.
//
// ARCHITECTURE (per the confirmed design):
//   1. On every poll, read the pawn's 8 camera-curve UCurveFloat* fields
//      (Horizontal/Downwards/Upwards/Up45, each with a "Zoomed" sibling).
//      These are plain UPROPERTY pointers — reading them is a cheap direct
//      memory read, safe on any thread.
//   2. The first time a given curve OBJECT POINTER is seen, sample it at
//      the five fixed "age" break points the game itself uses for these
//      curves (0.00 / 0.25 / 0.50 / 0.75 / 1.00) by calling the curve's own
//      UCurveFloat::GetFloatValue(float) via a manual ProcessEvent call
//      (same "call the real engine function ourselves" technique already
//      used elsewhere in this project — see mod_chat_hook.cpp's
//      ReadFTextAsString). The five sampled floats are cached forever by
//      curve-object address, so a shared/reused curve asset is only ever
//      sampled once.
//   3. The dino's current growth ("age", 0..1) is read directly from the
//      pawn's ROOT COMPONENT RelativeScale3D — NOT the ATIDinosaurBase
//      Growth field. All three axes of RelativeScale3D are always
//      identical, so only X is read.
//   4. Given that age, each of the four curves (Horizontal/Downwards/
//      Upwards/Up45) is linearly interpolated between whichever pair of
//      the five fixed break points brackets the current age — e.g. an age
//      of 0.10 interpolates between the age=0.00 and age=0.25 samples.
//   5. The four per-angle distances are then blended against each other
//      using the listener's CURRENT camera pitch (AController::
//      ControlRotation.Pitch — already read every tick by
//      mod_heartbeat.cpp), piecewise-linear across the four anchor
//      pitches: -90° (Downwards), 0° (Horizontal), +45° (Up45), +90°
//      (Upwards). This is what "move that position based on the camera
//      rotation" means for the DISTANCE side of the calculation.
//   6. The blended value's absolute value is taken (some curves — see the
//      confirmed sample data — report negative numbers; the game clearly
//      does not use a negative real-world arm length, so this matches the
//      "make any negatives position[ive]" requirement).
//   7. That final scalar distance is handed to the EXISTING
//      coord::third_person_listener_pos() helper (mod_coord_converter.h),
//      which does the actual "rotate a boom arm behind the pawn by pitch+
//      yaw and add to pawn position" math and returns the result already
//      converted to Mumble space — i.e. this file supplies a dynamic
//      distance in place of the "boom" mode's fixed InjConfig::
//      fixedBoomDistance; everything else about how that distance is
//      turned into a world position is unchanged and reused as-is.
//
// PERSISTENCE:
//   The first time a curve pointer is newly resolved (i.e. an actual
//   sampling call happened, not a cache hit), the full set of currently-
//   known curve samples for that pawn/steamId is written to a per-player
//   file, `camera_curves.json`, alongside (but NOT inside) the existing
//   player_data.json. This deliberately does not share a file with
//   PlayerStore's onConnect()-authored player_data.json: that file is
//   unconditionally OVERWRITTEN by PlayerStore on every connect/heartbeat
//   with a small, fixed set of fields, and writing camera-curve data into
//   the same file from a second, independent writer would race the two
//   overwriters and silently lose data. camera_curves.json is this
//   feature's own file, in the same per-player directory, for exactly
//   that reason.
//
// ZOOM STEPS (not yet trackable live — see SetZoomStep() below):
//   Evrima's third-person zoom has 8 discrete steps. Per the confirmed
//   design: step 7 (0-indexed) is the default/most-zoomed-out state, step 0
//   is fully zoomed in. No live read/hook for the CURRENT zoom step has
//   been found yet, so GetZoomStep() defaults to 7 for every pawn until
//   SetZoomStep() is wired up to a real signal. In the meantime this file
//   uses the step only as a heuristic for whether to prefer the "Zoomed"
//   curve variant over the base variant (see .cpp), and as an index into
//   an all-1.0 distance-scale table reserved for future tuning once a
//   live zoom-step source is found.
//
// THREADING: All entry points here are safe to call from ANY thread,
// including a background thread (this project's HeartbeatThread calls it
// every ~50ms per player — see mod_heartbeat.cpp). The only non-trivial
// thread-safety concern is the one-time-per-curve-pointer ProcessEvent call
// into UCurveFloat::GetFloatValue; this is the same pattern the project's
// own (temporary/diagnostic) curve sampler already used from a background
// thread, and is safe here because UCurveFloat::GetFloatValue is a pure,
// side-effect-free data read (no Blueprint graph execution, no game-state
// mutation) — unlike calling into gameplay UFunctions, which line is
// explicitly reserved for the game thread elsewhere in this project (see
// mod_chat_hook.h's ReadFTextAsString caution).
// ============================================================

#include <cstdint>
#include <string>
#include "../../Shared/shared_types.h"

namespace ETUM::cammath {

// ── Zoom step (best-effort / future-proofing hook) ────────────────────────
// step: 0 = fully zoomed in, 7 = default / fully zoomed out (8 steps total).
// Call this from wherever a live zoom-step signal is eventually found (a
// hook, a polled field, etc.) to improve Advanced_Boom's accuracy. Until
// then every pawn reads back GetZoomStep() == 7 (the safe/default assumption).
void SetZoomStep(uintptr_t pawn, int step);
int  GetZoomStep(uintptr_t pawn);

// Removes any cached zoom-step / need to call on disconnect/eviction is
// NOT required — the cache is small (int per pawn address) and harmless if
// stale; provided for completeness / memory hygiene on long-running servers.
void ClearZoomStep(uintptr_t pawn);

// ── Main entry point ───────────────────────────────────────────────────────
// pawn:      live ATIDinosaurBase* (or any pawn with the same camera-curve
//            field layout). Required.
// root:      live root USceneComponent* for this pawn (for reading
//            RelativeScale3D / "age"). Pass 0 if unavailable — age then
//            defaults to 0.0 (hatchling-scale distances).
// pawnX/Y/Z: pawn world position, UE space (centimetres, doubles).
// pitchDeg/yawDeg: current listener rotation in degrees (this project reads
//            these from AController::ControlRotation — see mod_heartbeat.cpp).
// steamId64: current player's SteamID64, wide string. Used ONLY for the
//            camera_curves.json persistence context; pass an empty wstring
//            to skip persistence entirely (computation still proceeds).
// boomHeight: fixed vertical lift added on top of the boom offset, same
//            semantics/units as InjConfig::cameraBoomHeightOffset used by
//            the existing "boom" mode. Pass 0.0f to disable.
//
// Returns the camera's world position, ALREADY converted to Mumble space
// (metres, right-handed, Y-up) — the same return convention as
// coord::third_person_listener_pos(), which this function wraps.
ETUM::Vec3f ComputeAdvancedBoomCameraPos(
    uintptr_t pawn,
    uintptr_t root,
    double pawnX, double pawnY, double pawnZ,
    double pitchDeg, double yawDeg,
    const std::wstring& steamId64,
    float boomHeight);

} // namespace ETUM::cammath
