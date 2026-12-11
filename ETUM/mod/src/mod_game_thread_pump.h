#pragma once
// ── Game-thread pump ────────────────────────────────
//
// EnqueueGameThreadCall (mod_hooks.h) already exists, but despite its name
// it drains on the HEARTBEAT thread, not the game thread — its own doc
// comment says so: "memory reads only, no UFunction calls". Calling into
// ProcessEvent (any UFunction call — Conv_StringToText, ClientShowNotification,
// anything) is only safe from the real game thread, inside a native-body
// hook (see mod_chat_hook.h's ReadFTextAsString safety contract, and
// mod_hooks.cpp's SeedZoneNameObjectPtrFromEngine, which is the one place
// this project has already done this successfully — from mod_main.cpp's
// startup sequence, which itself runs on the game thread at DLL init).
//
// This is the real pump asked for: "a queue drained
// from inside a frequently-firing hook. That pump is reusable by anything
// else needing to call into the engine on demand." Drained from inside
// HookedAddSpawnRequest (mod_hooks.cpp) — the most frequently-firing
// native-body hook already confirmed live in this codebase (its own
// existing diagnostic dump is rate-limited specifically because it "fires
// on every spawn, which could be frequent"). No Tick-equivalent hook
// exists in this codebase yet, and adding one would mean hooking a brand
// new, extremely hot-path native function with no way to verify the
// offset without a live server — AddSpawnRequest is the best already-proven
// candidate. On any populated Isle Evrima server, world spawns (AI, food,
// corpses) happen every few seconds at worst, which is a perfectly
// acceptable latency for a notification — a delayed notification is a
// UX nitpick, an engine call from the wrong thread is a crash.
#include <functional>

namespace ETUM {

// Queues fn to run on the real game thread, the next time
// HookedAddSpawnRequest fires and calls DrainGameThreadWork(). fn should be
// small and self-contained — it runs inside a native-body hook, so it must
// not block, sleep, or take a lock also held elsewhere on the game thread.
void EnqueueGameThreadWork(std::function<void()> fn);

// Called ONLY from inside HookedAddSpawnRequest (mod_hooks.cpp), on the
// real game thread. Drains and runs everything queued since the last
// drain. Each item is individually SEH-guarded (see mod_game_thread_pump.cpp)
// so one bad call can't take down the drain loop, the hook, or the game
// thread.
void DrainGameThreadWork();

} // namespace ETUM
