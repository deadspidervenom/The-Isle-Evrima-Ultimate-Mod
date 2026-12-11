// ============================================================
// PURPOSE: UE5→Mumble coordinate space conversion implementation.
//
// Notes:
//   Conversion formulas:
//   Mumble.x = UE.Y/100   (right  → Mumble X)
//   Mumble.y = UE.Z/100   (up     → Mumble Y)
//   Mumble.z = -UE.X/100  (forward→ -Mumble Z so right-handed)
//   Forward vector formula:
//   fwd.x = cos(p)*sin(y)
//   fwd.y = sin(p)
//   fwd.z = -cos(p)*cos(y)
//   where p=pitch in radians, y=yaw in radians.
//   World-up in Mumble is always {0,1,0} for dinos (no roll).
// ============================================================

#include "mod_coord_converter.h"

namespace ETUM::coord {

ETUM::Vec3f ue5_to_mumble(double ue_x, double ue_y, double ue_z) noexcept
{
    return {
        static_cast<float>(ue_y  / 100.0),   // UE right → Mumble X
        static_cast<float>(ue_z  / 100.0),   // UE up    → Mumble Y
        static_cast<float>(-ue_x / 100.0)    // -UE fwd  → Mumble Z
    };
}

ETUM::Vec3f camera_forward(double pitch_deg, double yaw_deg) noexcept
{
    constexpr double D2R = 3.14159265358979323846 / 180.0;
    const double p = pitch_deg * D2R;
    const double y = yaw_deg   * D2R;

    // Derived in UE space and mapped to Mumble right-handed system:
    // UE forward (cos(p)*cos(y), cos(p)*sin(y), -sin(p))
    // Mapped: Mumble X ← UE Y component, Mumble Y ← UE Z component, Mumble Z ← -UE X component
    // Mumble fwd.x =  cos(p)*sin(y)
    // Mumble fwd.y =  sin(p)          — pitch up is positive in Mumble Y-up
    // Mumble fwd.z = -cos(p)*cos(y)
    return {
        static_cast<float>( std::cos(p) * std::sin(y)),
        static_cast<float>( std::sin(p)),
        static_cast<float>(-std::cos(p) * std::cos(y))
    };
}

ETUM::Vec3f world_up() noexcept
{
    // Mumble is Y-up; world up is always (0,1,0) when roll ≈ 0.
    // All dinosaur species keep roll near zero — this is always valid.
    return { 0.0f, 1.0f, 0.0f };
}

} // namespace ETUM::coord
