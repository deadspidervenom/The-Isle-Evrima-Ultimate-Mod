# Server tick-rate capture (not built)

This is a guide for anyone who wants to try it. The idea was started, never finished, and never tested. The unfinished code was removed from this release. This page says what it was meant to do, how it was going to be done, and what is still unknown.

## 1. The idea

Today the mod looks at each online player's dino on a timer. The aim of this work was to look at it on every **server tick** instead, which is every time the game server runs one update of the world. Two things were expected to improve:

- **Spawn and respawn detection.** A new dino would be noticed on the next tick instead of on the next timer pass.
- **Death detection.** The mod would look at health and blood more often, so a death would be noticed sooner.

How much it would improve either one was never measured.

## 2. How it works today

- A heartbeat runs every `position_poll_ms` (50 ms, `config.ini`). For each online player it reads the position and the dino's pawn pointer (the address of the dino's game object), and calls `MaybeCaptureFromHeartbeat` in `mod_dino_restore.cpp`.
- `MaybeCaptureFromHeartbeat` decides whether to capture the dino's state now:
  - If the pawn pointer is different from the last one seen for that player, it captures at once. A different pointer means a different dino: a spawn, a respawn, or an entomb. It also clears the cached species, mutation and position for that player first.
  - Otherwise it captures only if `live_update_interval_ms` (5000 ms, `companion.ini` `[dino_restore]`) has passed since the last capture for that player.
- A capture calls into the game, builds the dino's data, and writes `live_dino.json`. That write happens every time a capture happens, even when nothing in it has changed.

So a spawn is already caught within one heartbeat (50 ms), but a death is only caught on the 5-second pass.

## 3. Where the "tick" comes from

The mod already hooks one game function that fires on every server tick: `K2_OnLogout`. It was found by live testing. Despite the name it is not a logout signal, and treating it as one once evicted real players from the presence list on every tick, which was a real bug. Today the hook (`HookedK2OnLogout` in `mod_hooks.cpp`) only drains the game-thread pump, which is the mod's queue of work that must run on the game's own thread.

Things to keep in mind:

- This is an observed behavior of the hook, not a documented one. It may not hold on another game build, so any use of it should log a warning if it stops firing.
- The hook runs on the game thread. Anything added to it delays the server's tick.

## 4. The plan

The test system was made of three parts. Each was off by default, each sat behind a master switch in a separate test-only settings file, and the whole thing could be deleted in a few steps.

1. **Capture on the tick.** On each tick, for every online player, read the pawn pointer from the player's controller (one safe memory read) and call the existing `MaybeCaptureFromHeartbeat` with a shorter throttle. No new capture logic. The only change to the existing function was one optional parameter, the throttle to use for this call. Because a changed pawn pointer already skips the throttle, spawn and respawn would be caught on the next tick. Death is not a pawn change, so it would still wait for the shorter throttle. The throttle was a setting; `0` meant "every tick".
2. **Skip unchanged writes.** Remember the exact text last written to `live_dino.json` for each player, and skip a write if the new text is identical. This is useful by itself, because the file is currently rewritten on every capture. With tick capture on, it matters more.
3. **Write off the game thread.** A capture on the tick means the file write would run on the game thread. The plan was to hand writes to a small, dedicated worker thread that only did this, kept separate from the mod's main player-data writer so the test could be deleted without touching it.

To compare, each part could be switched on alone: tick capture, then the unchanged-write check, then the worker thread. Changes to capture timing and write volume could then be attributed to a single part. If you try this, record what you measure; nobody did.

## 5. What was not done

These were looked at and left. None of them is built.

- **Other things that could run on the tick.** The heartbeat's per-player poll is private to its file. Running it on the tick would need a small public wrapper, and the interval override would have to be passed down through it. Skin auto-reapply is not inside that poll and would need its own call from the tick.
- **Thread safety.** The capture throttle's shared state is already used from more than one thread. A tick-driven caller would add another, and whether that is safe was not settled.
- **`ForceCaptureNow`.** Whether it is safe to call from the tick was not decided.
- **The zone watcher.** Moving it to the tick was judged risky and not decided.
- **A real measurement.** The server's actual tick rate was never recorded. The only fact known is that the hook fires on every tick. Recording the rate (for example, timestamps from the hook over a minute with several players online) would be the first step.

## 6. How "dead" is decided

A player's `isAlive` flag has two sources. One, in `mod_dino_restore.cpp`, treats a dino as dead when health is 0 or less or blood is 0 or less. The other, in `mod_heartbeat.cpp`, sets `isAlive = false` for any pawn the game reports as AI-controlled. They do not conflict in practice, because a dino a player is controlling is never AI-controlled. The heartbeat rule exists to catch a death that leaves an ownerless corpse, and the health and blood check is the one that matters while the player is still in control. Anything that captures more often can rely on both.
