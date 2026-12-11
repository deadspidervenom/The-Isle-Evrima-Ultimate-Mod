# Project Status

## Testing

- Everything listed under **Built** has been tested by the developer.
- Most testing was done on the developer's own server. Multiplayer testing has been limited because of connection bugs found in earlier tests; those bugs should hopefully have been fixed.
- **Positional audio:** the plugin and server side are built and each audio mode (`basic`, `boom`, `advanced_boom`) can be tried. The sound itself has not been tested yet.
- **New in this release, not yet built or run:** the automatic offsets update, the move of the game struct layouts into `offsets.ini` (`mod_layouts`), and the settings that used to be compiled in (startup waits, kill-feed caches, skin and zone limits, dino thresholds, game log patterns). Their defaults are the values that were in the code before. The offsets updater's parsing and rewriting logic was tested against a real UE4SS log, object dump and `offsets.ini`: every value reproduced, and a corrupted file was restored byte for byte.
- **MySQL storage is experimental.** It has been tested, but not extensively. When it is on, data is written to the database only, not to files.

## Built

**Server mod (`version.dll`)**
- Hooks installed by name at startup (no fixed addresses needed for them), player recognition on connect, chat reading, join and leave detection from the server log.
- Kill feed from two sources: the damage hook, with the server's own kill log line as the fallback.
- Points, points ledger and points history; point shop with a shop editor.
- Content creators: directory, watch-time points, creator skins, self-service panel.
- Skins: presets (shop, legacy and content-creator), custom slots, live skin updates, optional re-apply on login, skin screenshots (hosted by the server itself, static or GIF, or linked from another host such as Imgur), animated skins.
- Dinos: snapshots, storage with slot caps, restore, creation, dead dinos with cause of death.
- Map: live positions, party, zones, waypoints, heatmap, simple map calibration (close, not exact).
- Notifications: event rewards, vitals warnings, prime-condition and mutation notices.
- Bans, log relay, RCON, mass grant and revoke, offset health report (`offset_health.txt`).
- Offsets refresh after a game update: automatic from UE4SS's log and object dump (new, see Testing), or by hand with `UpdateOffsets.bat`.
- Mumble: Ice connection, address publishing for plugin discovery, channel routing, group-channel creation.
- MySQL storage (experimental, see above).

**Companion app**
- Server chooser (the general-purpose build) or a locked build for one server.
- Player panels: Account Info, Creator Self-Service, Dino Storage, Skins, Dead Dinos, Map, Overlays, Skin Shop, Point Shop, Points History, Content Creators, Setup, Graphic Settings.
- Overlays: mini-map, prime tracker, mutation tracker (borderless-windowed mode).
- Admin panels: Dino Restore, Admin Logs, Admin Overrides, Kill Feed, RCON, Shop Editor, Dino Creation, Config (offsets), Content Creators, MySQL Transfer.

**Mumble plugin (`plugin_isle_positional.dll`)**
- Positional audio and channel routing. Known limitation (from `config.ini`): the `advanced_boom` camera mode cannot follow manual zoom.

## Not built

Each item below says what it is and where the existing code it would build on lives, so someone else can pick it up.

### Dino meal time
Spawn food for a starving young dino so that scarce food stops killing babies.
- **Trigger:** per player, reactive. The capture loop already reads `hunger` and `maxHunger` for every player every 5 seconds (`dinoLiveUpdateIntervalMs`).
- **Gate on growth:** only at 50% growth or below.
- **Gate on population:** only when the dino population is around 100 or more, so it engages when scarcity is real.
- **Carnivores** get a **corpse**. All dino AI spawns fully grown, so a live one would deliver a predator, not a meal.
- **Herbivores** get an edible plant.
- **Spawn at a distance**, so the player has to forage. This is why the in-game notification system is a dependency.
- **Anti-abuse:** per-player cooldown, a genuinely low hunger threshold, and a server-wide hourly cap.
- **Starting points:** `mod_dino_apply.cpp` already builds spawn requests. `ATIEdibleSpawner` is understood well enough that the map zone overlay (`mod_map_zones.cpp`) is built on it. `TIAIWorldSpawner` is covered in the SDK reference.

### Death recap
When a player's dino dies while they are tabbed out of the app, show what killed it. Companion app only, no game hooks needed. The kill feed already carries the cause of death end to end.

### Death location marker
Drop a map waypoint automatically where the player's dino died. Companion app only. Player positions are already captured and waypoints already exist.

### Time to next growth stage
Show an estimate of how long until the next growth stage, calculated from the growth value already shown in Account Info. Companion app only.

### Fog off during water-sense
Turn the fog effect off while the dino is using water-sense. This is a client-visible state change rather than a message to the player, so it needs game-side work. It is the most expensive item on this list.

### Overlay additions
- Draw map zones (circles) and waypoints on the mini-map overlay.
- A global hotkey for the overlay's move mode. Move mode is currently a toggle in the panel only.

### Diet channels for voice
Route players into a channel per diet (herbivore, carnivore, omnivore, human) as another tier next to alive, dead, group and global.
- Routing decisions are made in the plugin, in `ChannelRouter::evaluateAndRoute()` (`plg_channel.cpp`).
- The server tells the plugin the player's state on the `STATE` line of the `GETPOS` feed (`mod_tcp_server.cpp`, parsed in `plg_positional.cpp`). The diet would need to be added to that line. The diet type is the `FoodType` field on `ATICharacterBase`.
- The channels themselves would be created over Ice. `mod_ice_group_channels.cpp` is the existing example of creating channels that way.

### Embedded Mumble client in the app
Let players talk without running the separate Mumble program. This is a project, not a feature. The pieces:
- **Control channel** over TCP with TLS and protobuf messages: login, channels, text. Authentication uses a client certificate. The certificate hash is what the server mod already uses to link a Mumble session to a SteamID64, so linking keeps working if the app keeps a permanent certificate.
- **Voice transport** over UDP, with the TCP-tunnel fallback (without it, players behind restrictive NATs fail silently).
- **Opus** encode and decode, which needs a native `opus` library shipped per platform.
- **Playback:** jitter buffer, packet-loss concealment and mixing. This is the part that decides whether it sounds good.
- **Capture:** device selection, push-to-talk, voice detection. Avalonia has no audio stack, so a cross-platform audio backend has to be chosen.
- **Echo cancellation, noise suppression and gain** are optional for a first version. Without echo cancellation, players on speakers will feed back.
- **Positional audio:** positions travel in the voice packets the sender emits, and the receiver pans and attenuates. The companion connection already carries the local player's position, so the app can supply it itself.
- **Channel routing** is already driven from the server through Ice. A client only has to follow the channel it is moved to.

Two ways to get the protocol layer: **`libmumble`** (C++, BSD-3-Clause; its maintainers call the API unstable, and it must be built and shipped as a native DLL), or a managed C# implementation such as **MumbleSharp** (NuGet 2.0.1; covers nearly everything except voice polish, and its licence needs to be checked). Writing the control channel directly is also an option, as was done for the Ice client.

### Server tick-rate capture
An idea that never got much work and was never tested. It would capture dino data on the game's per-tick function instead of the 5-second heartbeat, with a shorter throttle and an optional queued write for `live_dino.json`. The unfinished code was removed from this release. [TICK_RATE_CAPTURE.md](TICK_RATE_CAPTURE.md) says how it was planned, so anyone attempting it has a guide.

### Third-party libraries not integrated
These were researched as additions and never worked in. The licence of each is listed in the developer's notes as MIT, BSD, zlib or Boost; check each one before vendoring it. "Vendor in" means copying the source into a `vendor/<name>/` folder and adding it to the project, the same way MinHook is under `ETUM/mod/vendor/minhook`.

| Library | What it is | Where it would plug in |
|---|---|---|
| **nlohmann/json** | Single-header JSON library. | `ETUM/MumblePlugin/src/plg_config.cpp`: the hand-written `GETCONFIG` parser uses `strstr()`, so a value containing a comma or an escaped quote is mis-parsed silently instead of failing. The mod also has its own JSON code in `mod_json_value.h` and `mod_companion_json.h`. |
| **mINI** | Header-only INI reader and writer. | `mod_ini_reader.cpp`, one of the hand-written INI readers in the mod. The offsets updater (`mod_offset_updater_core.h`) rewrites values in place to keep comments, so a replacement would have to keep that behaviour. |
| **safetyhook** | Inline hooking library, the same job as MinHook with a different trampoline engine. | Not a planned migration. A second opinion if a future game build has a hook that will not install cleanly under MinHook. It needs Zydis internally. |
| **spdlog** | Fast logging with rotation, async writes and level filters. | `mod_logger.h` and `plg_logger.h` are two hand-written loggers. Lowest priority; only worth it if log writing becomes a bottleneck at high player counts. |
| **kananlib** | Helper code for Unreal Engine modding: `FName` resolution, `GUObjectArray` iteration, module discovery. | `mod_offset_scanner.cpp`, and the duplicate engine-layout constants in `mod_camerapositionmath.cpp` and `mod_killfeed.cpp`. Consumed selectively, a pair of files at a time. |
| **Zydis** (amalgamated build) | An x86/x64 length disassembler. | Hook safety: before hooking by hand or trusting a pattern hit as a function start, check that the first bytes are a sane instruction sequence. Zycore is its dependency; both are compiled as C. |
| **moodycamel::ConcurrentQueue** | Lock-free multi-producer, multi-consumer queue, single header. | The three `std::mutex` + `std::deque` queues: the player store write queue (`mod_player_store.h`), the TCP server send queues, and the game-thread queue (`mod_game_thread_pump.cpp`). |
| **Standalone Asio** | Header-only async I/O. | `mod_tcp_server.cpp`, which uses about two threads per connected client. Only worth it if thread count becomes a measured problem. |
| **magic_enum** | Enum to string, no code generation. | The hand-written `switch` in `ChatModeName()` (`mod_chat_hook.h`), and any other enum that gets logged or serialized. |
| **unordered_dense** | Drop-in replacement for `std::unordered_map` with a dense hash table. | The maps in `mod_presence.cpp` and `mod_snapshot.cpp`, which are looked up on every position poll. A one-line change per declaration. |
| **xxHash** | Fast non-cryptographic hash. | The `djb2_hash()` that builds the chat de-duplication key in `mod_chat_hook.cpp`. Better bit distribution means fewer different messages dropped as false duplicates. |
| **fmt** | Type-safe string formatting. | The `LOG_*` macros in `mod_logger.h` and `plg_logger.h` use printf-style formatting, where a format/argument mismatch is only caught at runtime. |
| **doctest** | Single-header unit test framework. | Development only, never shipped. Candidates: `mod_coord_converter.cpp` (the UE to Mumble position and rotation maths), the INI reader round trip, the `GETCONFIG` JSON builder and parser, and the offsets updater core (`mod_offset_updater_core.h`), which has no Windows dependencies. |
| **cpr** (libcurl wrapper) | Outbound HTTP requests. | Optional: a Discord webhook on admin actions or player connect and disconnect. It needs libcurl, the largest dependency on this list. |
| **Dumper-7** | A live Unreal Engine SDK dumper. Injected into a running server, it walks `GUObjectArray` and the name pool and writes C++ headers for every loaded class with offsets baked in. | A maintainer tool, never shipped or linked. After a game update it could replace the UE4SS object dump as the source for member offsets. It needs the same global pointers UE4SS finds and has its own scanner for them, so it does not need UE4SS. Kept in its own folder, for example `tools/dumper7/`. |
