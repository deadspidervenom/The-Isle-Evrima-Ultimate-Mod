#pragma once
// shared_types.h — IsleETUM shared POD types and enums
// Header-only. No UE or Windows headers included here; consumers add what they need.
//
// [Rename fix] This file previously declared everything under `namespace ETUM`
// with a struct named `ETUMPlayerState`. Every mod_*.h/.cpp file was renamed to
// the ETUM project and now references `ETUM::Vec3f` / `ETUM::ETUMPlayerState`
// directly (unqualified, from inside `namespace ETUM`). This header is updated
// to match. shared_cipher.h / shared_obfuscation.h are DELIBERATELY left under
// `namespace ETUM::cipher` / `namespace ETUM::obfuscation` — those are still
// consumed as `ETUM::` by the Mumble plugin project (plg_host_discovery.cpp) —
// do not rename those two headers; fix call sites instead (see
// mod_ice_host_publish.cpp / mod_ice_obfuscation.cpp).

#include <cstdint>
#include <cstring>

namespace ETUM {

    // ── Mumble positional audio vector (metres, right-handed) ─────────────────
    struct Vec3f {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };

    // ── Snapshot of one player's ETUM-relevant state ─────────────────────────
    // Written by the position poll thread; read by the TCP GETPOS handler.
    // Kept POD so it fits in a cache-friendly contiguous store.
    struct ETUMPlayerState {
        // Positions in Mumble space (metres, right-handed Y-up)
        float   avatarPosX   = 0.0f;   // pawn world position (transmit FROM here)
        float   avatarPosY   = 0.0f;
        float   avatarPosZ   = 0.0f;
        // Raw UE world translation
        // (root+sc_TranslationX/Y/Z), BEFORE coord::ue5_to_mumble's
        // conversion — deliberately kept separate from avatarPosX/Y/Z
        // above rather than reusing/reversing them, since gateway-map.webp's
        // calibration (MAP_BOUNDS) is expressed in the game's own raw
        // world units, not Mumble space. double, not float, matching
        // sc_TranslationX/Y/Z's own on-the-wire precision (this project's
        // UE5 fork uses double-precision FVector) and DinoFullSnapshot's
        // own locX/Y/Z.
        double  worldPosX    = 0.0;
        double  worldPosY    = 0.0;
        double  worldPosZ    = 0.0;
        float   cameraPosX   = 0.0f;   // camera world position (listen FROM here)
        float   cameraPosY   = 0.0f;
        float   cameraPosZ   = 0.0f;
        float   fwdX         = 0.0f;   // camera forward unit vector
        float   fwdY         = 0.0f;
        float   fwdZ         = 0.0f;
        float   topX         = 0.0f;   // world up unit vector (0,1,0 in Mumble space)
        float   topY         = 1.0f;
        float   topZ         = 0.0f;
        // Game state flags
        bool    isAlive      = false;
        bool    isSpectating = false;
        bool    isAIControlled = false; // never true in practice — filtered before insert
        bool    hasValidPawn = false;   // false while on spawn screen
        // True when the currently-possessed pawn is BP_AdminPawn_C
        // (admin free-cam), not a normal ATICharacterBase/ATIDinosaurBase.
        // Deliberately distinct from isSpectating: a spectator has NO pawn
        // at all, while an admin in free-cam has a real, positioned pawn.
        bool    isAdminFreeCam = false;
        int32_t groupId      = 0;       // 0 = solo; non-zero = pack member

    // [Map zones] ETIFoodType of this player's dino, or 0xFF when unknown
    // (no live pawn, or a pawn that isn't a dinosaur). Used to decide
    // whether a species-scoped migration is active FOR THIS PLAYER —
    // a migration for types they can't use is not news to them.
    uint8_t     foodType = 0xFF;

    // ATICharacterBase::ID. The int32 the game uses to identify a
    // character: GetCharacterById(int32) resolves it, and the same value
    // appears in a zone's MigrationVisitorIDs, which is how the game tracks
    // who has already been counted at a migration zone.
    //
    // 0 when unknown (no live pawn, or the read failed).
    int32_t     characterId = 0;

    // ATIDinosaurBase::PlayerMigrationZone: address of the ATIEdibleSpawner
    // the game has assigned to this player's dinosaur as its personal
    // migration zone, or 0 when it has none or the read failed. Compared
    // against MapZone::actorPtr to tell which zone is "active for you".
    uintptr_t   migrationZone = 0;
        float   growth       = 0.0f;   // 0.0 hatchling → 1.0+ adult
        // Metadata
        uint64_t timestampMs = 0;       // GetTickCount64() when this snapshot was taken
    };

    // ── Channel routing state ─────────────────────────────────────────────────
    enum class ChannelTarget : uint8_t {
        None      = 0,  // no change (player still connecting)
        Alive     = 1,  // alive_channel from config
        Group     = 2,  // group_channel_prefix + groupId
        Dead      = 3,  // dead_channel from config
        Global    = 4,  // global_channel from config (spectators, admins)
    };

    // ── Chat hook mode ────────────────────────────────────────────────────────
    enum class ChatHookMode : uint8_t {
        UpdateChat     = 0,  // experimental; one call per message
        GetChatMessage = 1,  // confirmed safe; one call per receiver — deduplicate
    };

    // ── Log level ─────────────────────────────────────────────────────────────
    enum class LogLevel : int {
        Off       = 0,
        Basic     = 1,
        Diag      = 2,
        Verbose   = 3,
        Trace     = 4,
        Excessive = 5,
    };

    // ── Build tag ─────────────────────────────────────────────────────────────
    inline constexpr uint32_t KNOWN_PE_TIMESTAMP = 0xB4CFB087u; // build 0.21.1425

} // namespace ETUM