#pragma once
// ============================================================
// PURPOSE: UE5→Mumble coordinate space conversion declarations.
//
// Notes:
//   Conversion formulas and coord systems defined.
//   UE5.6 uses doubles for FVector; all inputs are double.
//   Mumble uses floats (metres). See shared_types.h Vec3f.
//   UE space: cm, X=forward, Y=right, Z=up, left-handed.
//   Mumble space: m, right-handed, Y-up.
//   Mapping: Mumble.X = UE.Y/100, Mumble.Y = UE.Z/100, Mumble.Z = -UE.X/100
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <cmath>
#include "../../Shared/shared_types.h"

namespace ETUM::coord {

    // ── Position conversion ────────────────────────────────────────────────────
    // Converts UE5 world position (centimetres, double) to Mumble space (metres, float).
    // UE: X=forward, Y=right, Z=up, left-handed, centimetres
    // Mumble: right-handed, Y-up, metres
    // Mapping: M.x = UE.Y/100, M.y = UE.Z/100, M.z = -UE.X/100
    ETUM::Vec3f ue5_to_mumble(double ue_x, double ue_y, double ue_z) noexcept;

    // ── Orientation vectors ────────────────────────────────────────────────────
    // Computes Mumble-space camera forward unit vector from UE camera pitch + yaw (degrees).
    // pitch_deg: up/down angle  yaw_deg: left/right angle
    // Used for BOTH avatarDir and cameraDir (same orientation for voice transmit & listen).
    ETUM::Vec3f camera_forward(double pitch_deg, double yaw_deg) noexcept;

    // World-up vector in Mumble space. Valid when roll ≈ 0 (true for all dino species).
    // Returns { 0, 1, 0 } — the Mumble Y-up convention.
    ETUM::Vec3f world_up() noexcept;


    // "boom" mode: boomDistance is a FIXED, admin-configured
    // value (InjConfig::fixedBoomDistance), not derived from any live camera/zoom
    // read. This function only does the orbit math; it has no opinion on where
    // the distance number comes from.
    inline ETUM::Vec3f third_person_listener_pos(double pawnX, double pawnY, double pawnZ,
                                                  double pitch_deg, double yaw_deg,
                                                  float boomDistance, float boomHeight) noexcept
    {
        constexpr double D2R = 3.14159265358979323846 / 180.0;
        const double p = pitch_deg * D2R;
        const double y = yaw_deg   * D2R;

        // UE-space forward vector: X=forward, Y=right, Z=up.
        const double fwdX = std::cos(p) * std::cos(y);
        const double fwdY = std::cos(p) * std::sin(y);
        const double fwdZ = std::sin(p);

        // The real in-game camera sits BEHIND the pawn along -forward
        // (orbiting as pitch/yaw change), lifted up by boomHeight.
        const double camX = pawnX - fwdX * static_cast<double>(boomDistance);
        const double camY = pawnY - fwdY * static_cast<double>(boomDistance);
        const double camZ = pawnZ - fwdZ * static_cast<double>(boomDistance)
                                   + static_cast<double>(boomHeight);

        return ue5_to_mumble(camX, camY, camZ);
    }

    // decode_cam_pitch_yaw — REMOVED. Only consumer was OnServerUpdateCamera,
    // which no longer exists (ETUM no longer hooks/calls ServerUpdateCamera;
    // listener orientation comes from AController::ControlRotation instead).

} // namespace ETUM::coord
