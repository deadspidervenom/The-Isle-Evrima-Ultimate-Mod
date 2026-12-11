// ============================================================
// PURPOSE: Heartbeat thread implementation — 15s presence validation + 50ms position poll.
//
// Notes:
//   Design spec.
//   Position poll reads: ctrl+ctrl_Pawn (pawn), pawn+actor_RootComponent (root),
//   root+sc_TranslationX/Y/Z (world pos, double). Orientation (pitch/yaw)
//   reads from AController::ControlRotation at
//   ctrl+ctrl_ControlRotPitch/Yaw. No camera-manager object is ever
//   fetched — APlayerCameraManager's CamCache is only ever written by
//   ServerUpdateCamera, whose native body no-ops on this engine fork
//   (TIPlayerCameraManager::bUseClientSideCameraUpdates = false), and
//   APlayerCameraManager never ticks server-side anyway
//   (bAllowTickOnDedicatedServer = false) — so it would be frozen at
//   spawn/possess time, not live, even if read. ControlRotation is
//   populated via movement/ServerMove RPC processing instead, which
//   stays live regardless of the camera-RPC gating — this is why the
//   camera model was simplified to pawn-position + ControlRotation +
//   a fixed "boom" offset (see cameraMode in mod_config.h) instead of
//   chasing the camera manager at all.
//   ARCHITECTURE: ProcessEvent never fires on
//   this engine fork. DrainUFunctionCallQueue() is called DIRECTLY
//   from this thread's 15-second presence cycle — immediately after
//   QueuePresenceEviction() enqueues the validation lambdas for each
//   player. The lambdas only do direct memory reads (re-reading
//   controller's SteamId field to confirm it still matches), so
//   running them here on the heartbeat thread is safe; no actual
//   UFunction calls are made inside the lambdas.
//
//   EVERY character-pawn field read in pollSinglePlayer()
//   now goes through g_cfg.offsets instead of hardcoded literals.
//   Previously this function hardcoded pre-patch offsets (e.g.
//   pawn+0x18B8 for bIsDead, pawn+0x1A40 for GroupId, pawn+0x19D8 for
//   bIsAIControlled) even though offsets.ini had already been
//   correctly rescanned to new values after a game patch changed the
//   PE timestamp. Symptom: alive/groupId/isAIControlled all silently
//   read stale/garbage memory at the wrong byte offset instead of
//   failing loudly, since the reads themselves succeed (the memory is
//   readable) — they just read the wrong field. This is why "alive"
//   could get stuck at 1 forever after death, and why groupId-based
//   channel routing could silently target a channel that either
//   doesn't exist or coincidentally equals the current channel.
//   g_cfg.offsets.ctrl_Pawn and g_cfg.offsets.actor_RootComponent were
//   already present in modOffsets but were likewise not being used
//   here — only sc_TranslationX/Y/Z were correctly pulled from config.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cmath>
#include <vector>
#include <mutex>
#include <functional>
#include <unordered_map>
#include <algorithm>
#include <string>

#include "mod_heartbeat.h"
#include "mod_heatmap.h"
#include "mod_presence.h"
#include "mod_snapshot.h"
#include "mod_custom_prime.h"
#include "mod_dino_restore.h"   // MaybeCaptureFromHeartbeat — login/timer/death capture triggers
#include "mod_memory.h"
#include "mod_coord_converter.h"
#include "mod_ice_group_channels.h"   // ReconcileGroupChannels — was never called
#include "mod_logger.h"
#include "mod_config.h"
#include "mod_hooks.h"   // canonical declaration of EnqueueGameThreadCall(std::function<void(void*)>)
#include "mod_offset_scanner.h"  // OffsetScanner::ClassifyPawn, g_scanResults
#include "mod_camerapositionmath.h"
#include "mod_dino_skins.h"      // CheckAutoReapplyForPlayer — piggybacks on this file's own already-running poll tick, see that function's own doc comment for why
#include "mod_killfeed.h"        // SweepExpired — TTL eviction for the hit cache, kept off the combat path


namespace ETUM {

    HeartbeatThread g_heartbeat;

    // ── Internal helpers ─────────────────────────────────────────────────────────────

    // Forward declaration for the call queue eviction callback (implemented in mod_hooks.cpp)
    extern void QueuePresenceEviction(const std::wstring& steamId);

    // Forward declaration — defined in mod_main.cpp. All offset-driven reads in
    // this file go through g_cfg.offsets rather than hardcoded literals.
    extern InjConfig g_cfg;

    // Read a double from an in-process address safely.
    static inline double safeReadDouble(uintptr_t addr)
    {
        double v = 0.0;
        mem::safeRead(addr, v);
        return v;
    }



    static std::unordered_map<std::wstring, uint64_t> s_lastPollTickMs;

    static void LogPollCadence(const std::wstring& steamId, int configuredTargetMs)
    {
        if (ETUM::log::g_debugLevel < 3) return; // VERBOSE

        uint64_t now = GetTickCount64();
        auto it = s_lastPollTickMs.find(steamId);
        if (it != s_lastPollTickMs.end())
        {
            uint64_t actualMs = now - it->second;
            int64_t driftMs = (int64_t)actualMs - (int64_t)configuredTargetMs;
            LOG_EXCESSIVE("[PollCadence] %ls actual=%llums target=%dms drift=%+lldms",
                steamId.c_str(), (unsigned long long)actualMs,
                configuredTargetMs, (long long)driftMs);
        }
        s_lastPollTickMs[steamId] = now;
    }

    void HeartbeatThread::pollSinglePlayer(const std::wstring& steamId, uintptr_t ctrl, int configuredPollMs)
    {
        if (!ctrl) return;

        LogPollCadence(steamId, 50);

        ETUMPlayerState out{};

        // ── Pawn ──────────────────────────────────────────────────────────────────
        uintptr_t pawn = 0;
        if (!mem::safeRead(ctrl + g_cfg.offsets.ctrl_Pawn, pawn) || !pawn)
        {
            out.hasValidPawn = false;
            out.timestampMs = GetTickCount64();
            g_snapshots.update(steamId, out);
            return;
        }
        out.hasValidPawn = true;

        // [Admin free-cam crash] Classify FIRST, before any read that uses a
        // TICharacterBase/TIDinosaurBase offset. bIsAIControlled sits at
        // 0x1AA8, well past the end of an admin free-cam pawn, so even this
        // read has to be conditional — mem::safeRead keeps it from faulting,
        // but the value it returns on a non-character pawn is whatever
        // neighbouring heap byte happens to be there, and treating that as
        // a real "is AI controlled" answer sends the whole tick down the
        // corpse/death-capture path for no reason.
        const auto pawnKind = OffsetScanner::ClassifyPawn(pawn);

        // Logged on CHANGE only, not per tick. At position_poll_ms=50 a
        // per-tick line would be 20 lines/player/second and would bury the
        // very thing it exists to show; on transition it is a handful of
        // lines around each free-cam entry and exit, which is exactly the
        // window worth inspecting after a crash.
        {
            static std::mutex s_kindMtx;
            static std::unordered_map<std::wstring, int> s_lastKind;
            std::lock_guard<std::mutex> lk(s_kindMtx);
            auto it = s_lastKind.find(steamId);
            int nowKind = (int)pawnKind;
            if (it == s_lastKind.end() || it->second != nowKind) {
                s_lastKind[steamId] = nowKind;
                LOG_DIAG("[Heartbeat] Pawn classification for %ls changed to %s (pawn=0x%llX). "
                    "Dinosaur = full reads; NotDinosaur = admin free-cam or similar, dino reads "
                    "skipped; Unknown = classification unavailable, also skipped.",
                    steamId.c_str(),
                    pawnKind == OffsetScanner::PawnKind::Dinosaur ? "Dinosaur" :
                    pawnKind == OffsetScanner::PawnKind::NotDinosaur ? "NotDinosaur" : "Unknown",
                    (unsigned long long)pawn);
            }
        }
        bool isDinoPawn  = (pawnKind == OffsetScanner::PawnKind::Dinosaur);
        bool isAdminPawn = (pawnKind == OffsetScanner::PawnKind::NotDinosaur);

        if (pawnKind == OffsetScanner::PawnKind::Unknown)
        {
            uintptr_t pawnClassU = 0;
            if (g_scanResults.adminPawnClassObj &&
                mem::safeRead(pawn + g_cfg.offsets.obj_ClassPrivate, pawnClassU) && pawnClassU)
            {
                isAdminPawn = (pawnClassU == g_scanResults.adminPawnClassObj);
            }
            // [Admin free-cam crash — fallback direction corrected]
            // Previously `isDinoPawn = !isAdminPawn`, i.e. an unclassifiable
            // pawn was treated as a dinosaur. Every read gated by
            // isDinoPawn below goes through mem::safeRead so it cannot
            // fault, but the VALUES it returns for a non-dinosaur are
            // whatever neighbouring heap happens to hold — a garbage
            // bIsDead flips the death-capture path, a garbage
            // bIsAIControlled diverts the whole tick, and a garbage
            // groupId routes the player into an arbitrary Mumble channel.
            // None of that is better than simply reporting nothing for a
            // pawn we can't identify.
            isDinoPawn = false;
        }

        bool isAI = false;
        if (isDinoPawn)
            mem::safeRead(pawn + g_cfg.offsets.char_bIsAIControlled, isAI);
        out.isAIControlled = isAI;
        if (isAI)
        {
            // This branch used to return here
            // unconditionally, which silently swallowed death detection:
            // a dino getting reclassified as AI-controlled (no longer
            // player-controlled — ownerless corpse) is very plausibly
            // EXACTLY the death moment, not an unrelated NPC. The Mumble
            // dead-channel feature (mod_tcp_server.cpp/plg_channel.cpp)
            // "worked" through this same gap only by accident — `out`'s
            // isAlive defaults to false (ETUMPlayerState{}'s own default),
            // which happens to be the correct value for channel routing
            // regardless of whether it was ever explicitly computed. That
            // default-false never reaches this project's own
            // wasAliveBefore-vs-isAliveNow TRANSITION check below though,
            // since this function returned before ever calling it — see
            // the project's own diagnosis in chat. Fixed by treating
            // isAI==true as isAlive=false explicitly and running the same
            // transition-detection + capture-trigger logic every other
            // path already gets, since the pawn pointer is still valid/
            // readable here (a corpse, not yet destroyed) — exactly the
            // state a death-moment capture needs.
            out.isAlive = false;
            out.timestampMs = GetTickCount64();

            bool wasAliveBeforeAI = out.isAlive;
            if (auto prevAI = g_snapshots.get(steamId)) wasAliveBeforeAI = prevAI->isAlive;

            g_snapshots.update(steamId, out);

            // [Admin free-cam crash] Same gate as the main path below —
            // bIsAIControlled was itself read from a possibly-out-of-bounds
            // offset if this pawn isn't a character at all, so reaching
            // here does not imply "dead dinosaur".
            if (OffsetScanner::ClassifyPawn(pawn) != OffsetScanner::PawnKind::NotDinosaur)
                ETUM::dino_restore::MaybeCaptureFromHeartbeat(steamId, pawn);
            return;
        }

        // ── Avatar position (pawn RootComponent world translation) ───────────────
        uintptr_t root = 0;
        double pawnX = 0.0, pawnY = 0.0, pawnZ = 0.0;

        if (mem::safeRead(pawn + g_cfg.offsets.actor_RootComponent, root) && root)
        {
            pawnX = safeReadDouble(root + g_cfg.offsets.sc_TranslationX);
            pawnY = safeReadDouble(root + g_cfg.offsets.sc_TranslationY);
            pawnZ = safeReadDouble(root + g_cfg.offsets.sc_TranslationZ);
            // Raw world units, stored
            // before coord::ue5_to_mumble converts pawnX/Y/Z below into
            // avatarPosX/Y/Z's Mumble-space metres — see ETUMPlayerState::
            // worldPosX's own comment (shared_types.h) for why the two
            // can't share one field.
            out.worldPosX = pawnX;
            out.worldPosY = pawnY;
            out.worldPosZ = pawnZ;
            auto ap = coord::ue5_to_mumble(pawnX, pawnY, pawnZ);
            out.avatarPosX = ap.x;
            out.avatarPosY = ap.y;
            out.avatarPosZ = ap.z;
        }

        // ── Pawn-type detection — admin free-cam vs. normal dinosaur ─────
        // [Admin free-cam crash] The classification itself now happens right
        // after the pawn is resolved, above, because bIsAIControlled already
        // needs it. Two bugs lived in the version that sat here:
        //   1. It was gated on `root` being non-null. RootComponent has
        //      nothing to do with what CLASS a pawn is, so a pawn whose root
        //      read failed silently became "not an admin pawn".
        //   2. It matched only BP_AdminPawn_C, a BlueprintGeneratedClass on
        //      the heap that only enters GUObjectArray once loaded — a
        //      startup scan running before that left adminPawnClassObj at 0
        //      and every admin free-cam pawn was treated as a dinosaur,
        //      logged only at DIAG as "optional".
        out.isAdminFreeCam = isAdminPawn;

        // ── Camera / listener position — [Simplified] two static modes only ──────
        // No PlayerCameraManager fetch, no CamCache, no zoom read, no UFunction
        // call. Just pawn position + live ControlRotation.
        double pitch = safeReadDouble(ctrl + g_cfg.offsets.ctrl_ControlRotPitch);
        double yaw = safeReadDouble(ctrl + g_cfg.offsets.ctrl_ControlRotYaw);

        // [Admin free-cam crash] !isDinoPawn, not isAdminPawn — the
        // advanced_boom branch below calls ComputeAdvancedBoomCameraPos,
        // which reads this pawn's own per-species camera curve assets. That
        // is a dinosaur-only read, so an unclassifiable pawn belongs on the
        // simple "listener sits at the pawn" path with the admin cam.
        if (!isDinoPawn)
        {
            out.cameraPosX = out.avatarPosX;
            out.cameraPosY = out.avatarPosY;
            out.cameraPosZ = out.avatarPosZ;
        }
        else if (root && g_cfg.cameraMode == "advanced_boom")
        {
            // Advanced_Boom — live per-dino, per-growth-stage boom arm, derived from
            // that pawn's own camera-yaw-offset curve assets (see camerapositionmath.h).
            auto cp = cammath::ComputeAdvancedBoomCameraPos(
                pawn, root, pawnX, pawnY, pawnZ, pitch, yaw,
                steamId, g_cfg.cameraBoomHeightOffset);
            out.cameraPosX = cp.x;
            out.cameraPosY = cp.y;
            out.cameraPosZ = cp.z;
        }
        else if (root && g_cfg.cameraMode == "boom")
        {
            // V2 — fixed boom offset behind + above the pawn.
            auto cp = coord::third_person_listener_pos(
                pawnX, pawnY, pawnZ, pitch, yaw,
                g_cfg.fixedBoomDistance, g_cfg.cameraBoomHeightOffset);
            out.cameraPosX = cp.x;
            out.cameraPosY = cp.y;
            out.cameraPosZ = cp.z;
        }
        else
        {
            // V1 "basic" (or no root available) — listener sits at the pawn.
            out.cameraPosX = out.avatarPosX;
            out.cameraPosY = out.avatarPosY;
            out.cameraPosZ = out.avatarPosZ;
        }

        auto fwd = coord::camera_forward(pitch, yaw);
        out.fwdX = fwd.x; out.fwdY = fwd.y; out.fwdZ = fwd.z;
        auto up = coord::world_up();
        out.topX = up.x; out.topY = up.y; out.topZ = up.z;

        // ── Game state flags ─────────────────────────────────────────────────────
        bool spec = false;
        mem::safeRead(ctrl + g_cfg.offsets.ti_bIsSpectating, spec);
        out.isSpectating = spec;

        // [Admin free-cam crash] Keyed off isDinoPawn, not !isAdminPawn.
        // char_GroupId/dino_Growth are TICharacterBase and TIDinosaurBase
        // offsets in the 0x19xx-0x1E68 range; an admin free-cam pawn's
        // entire allocation ends around 0x3C8, so running this branch on
        // one reads several KB past the object.
        if (!isDinoPawn)
        {
            out.isAlive = true;
            out.groupId = 0;
            out.growth = 0.0f;
        }
        else
        {
            // 
            // Reads mod_dino_restore.cpp's own death-edge verdict
            // (health<=0 OR blood<=0 — see that file's "isAI/bIsDead-based
            // detection was replaced" note for why char_bIsDead alone
            // missed bleed-out deaths) via GetCachedAlive — a plain cache
            // lookup, NOT a new engine call. This is deliberately the
            // SAME cadence as before: the cache only updates when that
            // file's own capture runs (dinoLiveUpdateIntervalMs, 5s
            // default, or immediately on a pawn-change/login edge), same
            // as it always has — this tick just reads whatever it last
            // wrote, instead of this file computing its own answer.
            //
            // No cached value yet (fresh login, first tick after a pawn
            // change, before that first capture lands) falls back to the
            // previous isAlive rather than guessing — same "don't invent
            // a death" posture used everywhere else in this file.
            if (!ETUM::dino_restore::GetCachedAlive(steamId, out.isAlive)) {
                out.isAlive = true;
                if (auto prev = g_snapshots.get(steamId)) out.isAlive = prev->isAlive;
            }

            mem::safeRead(pawn + g_cfg.offsets.char_GroupId, out.groupId);

            float growth = 0.0f;
            mem::safeRead(pawn + g_cfg.offsets.dino_Growth, growth);
            out.growth = growth;

            // Undo any flip of a replaced prime condition by the game's own logic.
            ETUM::custom_prime::Guard(steamId, pawn);

            // Read here rather than on demand: it is one byte on a pawn we
            // have already classified as a dinosaur, and the map's zone
            // handler needs it per request without touching live pawns of
            // its own.
            uint8_t foodType = 0xFF;
            if (mem::safeRead(pawn + g_cfg.offsets.char_FoodType, foodType))
                out.foodType = foodType;

            // Same reasoning, same pawn read. The character ID is the key
            // the game uses in each zone's visitor list, so "already
            // visited" is only answerable against the asking player's own ID.
            int32_t charId = 0;
            if (mem::safeRead(pawn + g_cfg.offsets.char_ID, charId) && charId > 0)
                out.characterId = charId;

            // The zone the game has assigned to this dinosaur personally.
            uintptr_t migZone = 0;
            if (mem::safeRead(pawn + g_cfg.offsets.dino_PlayerMigrationZone, migZone))
                out.migrationZone = migZone;
        }

        out.timestampMs = GetTickCount64();

        // Must read the PREVIOUS state before update()
        // overwrites it, or the alive→dead transition (the "death" capture
        // trigger) can never be detected. Missing previous snapshot (first
        // poll ever for this player) defaults wasAliveBefore to the
        // CURRENT isAlive value — guarantees no spurious "death" fire on
        // incomplete data; the "login" trigger (mod_dino_restore.cpp's own
        // first-capture-ever check) fires instead for a brand new player
        // regardless of this value.
        bool wasAliveBefore = out.isAlive;
        if (auto prev = g_snapshots.get(steamId)) wasAliveBefore = prev->isAlive;

        g_snapshots.update(steamId, out);

        // Feed the density heatmap from the same snapshot the map already
        // uses. Deliberately here rather than from a client upload: this
        // path sees EVERY player, whether or not they run the companion
        // app, so the heatmap reflects the server instead of reflecting app
        // adoption. Observe() is cheap — it drops the sample unless the
        // player has moved a full cell, and death clears the trail.
        ETUM::companion::g_heatmap.Observe(
            steamId, out.worldPosX, out.worldPosY,
            out.isAlive && out.hasValidPawn && !out.isAdminFreeCam);

        // Skip anything that isn't positively a dinosaur. CallAndCaptureNow
        // now re-checks this itself (it has other callers), but keeping the
        // check here too avoids the pointless call and keeps the reason
        // visible at the site where the pawn was classified.
        if (isDinoPawn && pawn)
        {
            ETUM::dino_restore::MaybeCaptureFromHeartbeat(steamId, pawn);
        }

        LOG_EXCESSIVE("pollSingle %ls: pos=(%.2f,%.2f,%.2f) fwd=(%.2f,%.2f,%.2f) "
            "pitch=%.2f yaw=%.2f alive=%d grp=%d adminFreeCam=%d",
            steamId.c_str(),
            out.avatarPosX, out.avatarPosY, out.avatarPosZ,
            out.fwdX, out.fwdY, out.fwdZ,
            pitch, yaw,
            (int)out.isAlive, out.groupId, (int)out.isAdminFreeCam);
    }
   

    // ── Thread entry point ───────────────────────────────────────────────────────────

    void HeartbeatThread::threadFunc(int positionPollMs, int presenceRefreshSec)
    {
        using Clock = std::chrono::steady_clock;
        using Ms = std::chrono::milliseconds;
        using Sec = std::chrono::seconds;

        auto lastPresenceCheck = Clock::now() - Sec(presenceRefreshSec); // run immediately first tick

        LOG_DIAG("HeartbeatThread started — poll=%dms refresh=%ds",
            positionPollMs, presenceRefreshSec);

        while (m_running.load(std::memory_order_relaxed))
        {
            auto tick_start = Clock::now();

            // ── 15-second presence validation ────────────────────────────────────
            auto elapsed = std::chrono::duration_cast<Sec>(tick_start - lastPresenceCheck);
            if (elapsed.count() >= presenceRefreshSec)
            {
                lastPresenceCheck = tick_start;

                // TTL eviction safety net (primary eviction is the log watcher —
                // K2_OnLogout is disabled per your request; log watcher is now
                // the sole disconnect signal alongside this TTL fallback).
                // evictStale() routes each expired entry through the same
                // evictNow() call the log watcher uses, so the single BASIC
                // "<player> left" line and snapshot/player-store teardown
                // already happened inside evictStale() itself.
                //
                // Was hardcoded `180`, completely
                // disconnected from config.ini's [presence] presence_ttl_sec
                // key (g_cfg.presenceTtlSec) despite that key already
                // existing and being loaded — an operator changing
                // presence_ttl_sec in config.ini had zero effect on this
                // safety-net eviction path. Now honors the configured value.
                const int ttlSec = g_cfg.presenceTtlSec;
                auto evicted = g_presence.evictStale(ttlSec);
                if (!evicted.empty())
                    LOG_DIAG("HeartbeatThread: TTL safety net evicted %zu stale entr%s "
                        "(should be rare — indicates the log watcher missed a disconnect)",
                        evicted.size(), evicted.size() == 1 ? "y" : "ies");

                // Queue a re-validation lambda for every currently-known player, then
                // drain the queue immediately on this thread. The lambdas only do
                // direct memory reads (re-reading controller's SteamId field) and
                // do NOT call UFunctions, so running them here is safe.
                auto allSteam = g_presence.allSteamIds();
                for (const auto& sid : allSteam)
                {
                    QueuePresenceEviction(sid);
                }

                // Drain immediately — all lambdas execute now on this heartbeat thread.
                DrainUFunctionCallQueue(nullptr);

                // Evict hit-cache entries past their TTL. Done
                // here rather than in the ApplyDamage hook on purpose: the
                // hook is on a combat code path and should never be the
                // thing that pays for map maintenance. 15s is far tighter
                // than the default 60s TTL, so entries never accumulate
                // meaningfully past their expiry.
                ETUM::killfeed::SweepExpired();

                LOG_DIAG("HeartbeatThread: presence check completed for %zu players",
                    allSteam.size());
            }

            // ── 50ms position poll ────────────────────────────────────────────────
            // Collect snapshot of current presence (copy to avoid holding lock while reading)
            auto allSteam = g_presence.allSteamIds();

            // Distinct non-zero GroupIds seen THIS
            // tick, for group_channels::ReconcileGroupChannels below. mod_
            // ice_group_channels.h asks for exactly this set; g_snapshots
            // has no bulk-read API and adding one just for this would be a
            // second way to get the same data pollSinglePlayer already
            // computes per player below. A local set costs nothing extra
            // on a loop that already visits every online player each tick.
            std::vector<int32_t> seenGroupIds;

            for (const auto& sid : allSteam)
            {
                auto rec = g_presence.findBySteamId(sid);
                if (!rec.has_value()) continue;
                if (!rec->controllerAddr) continue;

                pollSinglePlayer(sid, rec->controllerAddr, positionPollMs);

                // Auto-reapply on login/respawn — see
                // CheckAutoReapplyForPlayer's own doc comment
                // (mod_dino_skins.h) for why this rides this file's own
                // already-running tick instead of a new loop/thread.
                // Cheap when there's nothing to do (one map lookup) —
                // fine to run every tick for every online player, same
                // budget class as pollSinglePlayer just above.
                ETUM::companion::CheckAutoReapplyForPlayer(sid, rec->controllerAddr);

                // pollSinglePlayer just wrote this player's groupId into
                // g_snapshots; read it back rather than threading a second
                // output parameter through that function's signature.
                if (auto snap = g_snapshots.get(sid); snap.has_value() && snap->groupId != 0) {
                    if (std::find(seenGroupIds.begin(), seenGroupIds.end(), snap->groupId)
                        == seenGroupIds.end()) {
                        seenGroupIds.push_back(snap->groupId);
                    }
                }
            }

            // Reconcile on the SAME 15s cadence as the
            // presence check above, not every 50ms tick — a Mumble channel
            // create/remove is Ice round-trip work, and nothing about group
            // membership needs 50ms freshness. Reuses `elapsed` computed at
            // the top of this iteration rather than a second timer.
            if (elapsed.count() >= presenceRefreshSec) {
                ETUM::ice::group_channels::ReconcileGroupChannels(
                    seenGroupIds.data(), seenGroupIds.size());
            }

            // ── Sleep for remainder of poll interval ──────────────────────────────
            auto elapsed_us = std::chrono::duration_cast<Ms>(Clock::now() - tick_start);
            int  remaining = positionPollMs - static_cast<int>(elapsed_us.count());
            if (remaining > 0)
                std::this_thread::sleep_for(Ms(remaining));
        }

        LOG_DIAG("HeartbeatThread exited");
    }

    // ── Public API ──────────────────────────────────────────────────────────────────

    void HeartbeatThread::start(int positionPollMs, int presenceRefreshSec)
    {
        if (m_running.exchange(true)) return; // already running
        m_thread = std::thread(&HeartbeatThread::threadFunc, this,
            positionPollMs, presenceRefreshSec);
    }

    void HeartbeatThread::stop()
    {
        m_running.store(false, std::memory_order_release);
        if (m_thread.joinable()) m_thread.join();
    }

} // namespace ETUM