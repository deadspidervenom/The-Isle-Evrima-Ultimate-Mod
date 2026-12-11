# Features

What each feature does, how a player or admin meets it, and which settings control it. `STATUS.md` says how much of each has been tested.

Every setting named here is read by the code. Default values are the ones in the shipped `.ini` files. Most features have an on/off switch in `feature_toggle.ini` (the key is given in each section). A feature whose requirements are switched off is forced off, and the mod logs a warning saying which requirement is missing.

Contents: [Player recognition and chat](#player-recognition-and-chat) · [Kill feed](#kill-feed) · [Points and shop](#points-and-shop) · [Content creators](#content-creators) · [Skins](#skins) · [Dinos](#dinos) · [Map](#map) · [Notifications](#notifications) · [Administration](#administration) · [Offsets refresh](#offsets-refresh) · [Mumble integration](#mumble-integration) · [MySQL storage](#mysql-storage) · [Companion app](#companion-app) · [Mumble plugin](#mumble-plugin)

## Player recognition and chat

Toggles: `presence_tracking`, `chat_hook`.

- The mod keeps a list of who is online and links each player to their Steam ID. An entry expires after `presence_ttl_sec` (180) without a refresh. `refresh_interval_sec` is 15.
- Joins and leaves are also detected by reading the game's own log (`TheIsle.log`). The text it looks for is set in `config.ini` `[log_patterns]` (`join_text`, `leave_text`, `not_safelogged_text`), so a game update that changes the wording can be handled without a rebuild.
- Chat is read with the hook named in `[chat]` `chat_hook` (`getchatmessage` by default). Chat lines are logged when `chat_log = true`. The same line seen twice within `dedup_window_ms` (400) is counted once.
- Admins can read live chat in the app (Chat Logs).

## Kill feed

Toggle: `kill_feed` (settings in `companion.ini` `[killfeed]`).

- Deaths are recorded with who or what caused them. There are two sources. The main one is the game's damage function (`ApplyDamage`). The second is the game's own kill log line, read from the log. If both exist, the log's kill record outranks inferring a cause from the dino's vitals.
- When neither source names a killer, and `infer_environmental_cause = true`, the mod infers a cause from the dino's vitals (for example blood or another stat running out). `depletion_threshold_pct`, `depletion_floor` and `blood_critical_pct` tune that.
- A kill is attributed to an attacker only if the damage happened within `attribution_window_ms` (30 000) before death.
- Every death is appended to a server-wide kill log, capped at `log_max_bytes` (8 MB). Admins search it in the app's **Kill Feed** panel. A single query returns at most `query_max_rows` (500) rows.
- The cause of death is also shown on each dead dino (see [Dinos](#dinos)).

## Points and shop

Toggles: `points`, `point_shop`, `point_shop_storage_slot`, `point_shop_skin_preset`, `point_shop_custom_skin_slot`. Settings in `companion.ini` `[points]`, `[dino_storage]` and `[skins]`.

**Earning.**
- Playtime: `points_per_playtime_interval` (1) every `playtime_interval_minutes` (10), counted once a minute.
- Watching a creator's stream in the app: `points_per_watch_milestone` (5) every `watch_milestone_minutes` (30). The app sends a heartbeat every `watch_heartbeat_interval_sec` (60).
- Game events: see [Notifications](#notifications) for growth, full growth, prime and mutation unlock rewards.

**Spending (Point Shop).**
- **Storage slots:** `points_per_slot` (50). Players start with `default_slots` (2) and can reach `max_slots` (10).
- **Skin presets:** `default_preset_points_cost` (500) unless the preset sets its own price.
- **Custom skins:** a one-time unlock (`custom_skin_unlock_points_cost`, 5000) that gives `custom_skin_slot_count` (2) slots, extra slots at `custom_skin_extra_slot_points_cost` (1000) up to `custom_skin_max_slots` (6).
- **Animated skins:** a one-time unlock (`animated_skins_unlock_points_cost`, 5000).

**History.** The **Points History** panel shows a player's own ledger.

**Admins.** An admin can adjust a player's points, grant items for free, or revoke them. Mass grant and mass revoke show a preview first, then apply in a second step. The **Shop Editor** panel creates, edits and deletes skin presets.

## Content creators

Toggle: `content_creators` (needs points and the companion server).

- A creator is a small `.ini` file in `TheIsleETUM\data\affiliates\`. Admins create, edit and delete creators in the app. A creator can edit their own entry in **Creator Self-Service** and see their own stats.
- The **Content Creators** panel lists creators. It opens an embedded viewer for their stream. Twitch and YouTube chat can be shown next to it after signing in. This needs the app IDs in `companion.ini` `[oauth]` (`twitch_client_id`, `google_client_id`). Without them, the viewer works but sign-in does not.
- Watching earns points (see [Points and shop](#points-and-shop)).
- Admins can grant creator-only skins, which show in **Content Creator Skins**.

## Skins

Toggles: `skins`, `animated_skins` (`custom_skins_enabled` in `companion.ini` `[skins]`).

- **Presets** are defined by admins. A preset is bought in the **Skin Shop** and applied from the **Skins** page. Presets are one of three kinds: shop, legacy, and content-creator.
- **Custom skins:** after the unlock, a player saves colors into slots. Each saved slot has a shareable color code that another player can paste in.
- Colors are written onto the player's living dino in place, with no respawn. A player can ask for their skin to be re-applied automatically on login (off by default).
- **Screenshots:** a preset or slot can have a picture. The main route is to upload it to the server (png, jpg, gif or webp, up to `screenshot_max_image_bytes`, 4 MB). A link to another host (https only, for example Imgur) also works, and so does a YouTube link.
- **Animated skins** cycle colors. They need the skins feature. Settings: `skin_animation_interval_ms` (100), `skin_animation_max_active` (8), `animated_skin_max_colors` (5), `animation_min_colors` (2), duration between `animation_min_duration_ms` (500) and `animation_max_duration_ms` (600 000), and `animation_admin_max_colors` (32). `skin_animation_need_other_players = false` means animations run even when nobody else is near.

## Dinos

Toggles: `snapshot_capture`, `dino_storage`, `dino_restore` (settings in `companion.ini` `[dino_restore]` and `[dino_storage]`).

- **Snapshots.** For each online player the mod takes a full snapshot of their dino every `snapshot_interval_ms` (60 000) and keeps the last `snapshot_ring_capacity` (50). A smaller "live" record is refreshed every `live_update_interval_ms` (5000). Snapshot folders are kept under size caps (`active_snapshot_cap_*`, `dead_snapshot_cap_*`: 1000 snapshots or 3 MB for living dinos, 10 000 or 30 MB for dead ones).
- **Storage.** In **Dino Storage** a player can store their current dino, load a stored one, store and load in one step, rename, or delete. The number of slots is limited (see [Points and shop](#points-and-shop)). A dino whose growth drops by more than `identity_growth_drop_threshold` (0.05) is treated as a different dino. Loading a stored dino at growth `stored_load_growth_threshold` (0.27) or higher displaces the dino the player is currently on.
- **Dead dinos.** **Dead Dinos** lists the player's dead dinos with cause of death. A player can rename them and mark up to `max_favorite_dead_dinos` (10) as favorites, which are kept.
- **Admin restore.** Admins can list a player's snapshots and restorable dinos and restore one (**Dino Restore**).
- **Admin creation.** **Dino Creation** lets an admin create a dino for a player.
- **Custom prime conditions.** Any of the ten prime conditions can be replaced with a task chosen in `custom_prime.ini` (one `[slotN]` section per condition; a slot set to `none` keeps the game's own condition). Turn the feature on with `custom_prime_condition = true` in `feature_toggle.ini` (off by default). Every task is earned per life: progress is kept under the dinosaur's character ID, so it survives a server restart but a new dinosaur starts again. Once complete it stays complete for that dinosaur, and the normal prime condition notifications announce it. Tasks: connected to Mumble, connected to the app, both, watch content creators N minutes, play N minutes, be in a group, visit the Custom Zones, earn N points, visit N game zones of chosen kinds (sanctuary, mass migration, species migration, your own migration zone, other migration), walk N km, stamina intervals, fast then feast, time sheltered, heal a broken bone, play a stored dino for N minutes, defeat N different players, unlock a gated mutation, and survive a close call (very low health or blood). **Custom Zones** are drawn by an admin in the app (Map, Edit custom zones, which only works while a custom condition is on): right-click to add a zone, pick it in the list to rename it, change its shape, size and colour, then save. They are stored in `data\misc\custom_zones.json` with how many a player must visit, and players get their own Custom zones toggle on the map when a slot uses them. The app's prime list shows each replaced condition's task name, how to unlock it and the player's progress, taken from the server. The mod writes the condition bytes in the dino's prime data. That works (a dino became prime through a custom condition in testing).


## Map

Toggles: `map`, `map_zones`, `map_heatmap`, `map_party`, `map_species`, `waypoints` (settings in `companion.ini` `[map]`).

- **Live positions.** The app asks for positions every `refresh_interval_ms` (250). What a player sees depends on the mode they pick (party or species) and on which modes the server allows (`party_mode_enabled`, `species_mode_enabled`). The server enforces this itself. `show_all_players = true` skips all of that filtering and shows every online player.
- **Party.** Players in the same in-game group see each other. A player can also set an explicit party code to see others who use the same code. This covers mixed-species or mixed-pack servers.
- **Species mode.** Colors dots by species.
- **Zones.** Shows the game's migration, mass-migration and sanctuary zones. A recent game update removed nesting and patrol zones, so those are no longer shown. A zone counts as active for a player when it is the personal migration zone the game has assigned to that player's dinosaur, when it is a sanctuary, or when a migration names the player's species. The app draws six zone types, each with its own colour that the player can change: your own migration zone, species migration, mass migration, other migration, sanctuary, and idle zones (hidden by default). The mod finds them by scanning the game's objects, which is slow, so it repeats that only every `zone_rediscover_interval_ms` (600 000).
- **Heatmap.** Shows how many different players have been in each map cell. Cell size is `heatmap_cell_size` (5000 game units) and each position covers `heatmap_stamp_radius` (7500). The colour bands start at `heatmap_thresholds` (10, 25, 50, 100, 200 distinct players); cells below the first number are not drawn. `heatmap_max_trail_points` (256) is the trail length kept per player, for memory and visual density. `heatmap_admin_only = true` (shipped) limits it to admins.
- **Waypoints.** Players place waypoints (at most `waypoints_max_per_player`, 20) and can share them with their party (`waypoints_sharing_allowed`).
- **Calibration.** The map picture is placed on the game's world coordinates with a transform worked out from reference points (the shipped file has 41). Admins can recalibrate in the app; the mod rejects anyone else and rejects transforms that cannot be inverted. The file is stored at `TheIsleETUM\data\misc\map_calibration.ini`. The calibration is close but not exact because of the map itself.
- **Overlays.** The app can show a mini-map, prime tracker and mutation tracker over the game. See [Companion app](#companion-app).

## Notifications

Toggles: `event_rewards`, `vitals_warnings`, `prime_condition_notifications`, and the per-item toggles listed below.

A notification is an on-screen message shown by the game itself to one player. It is best effort: if the player is not connected, nothing happens.

- **Event rewards.** Each event can reward points, notify the player, or both, and each has its own toggle (`reward_…` and `notify_…`). The amounts are in `companion.ini` `[points]`:
  - growth milestone, every `growth_milestone_step` (0.25) of growth: `points_per_growth_milestone` (10)
  - full growth: `points_for_full_growth` (25)
  - prime achieved: `points_for_prime_achieved` (50)
  - unlocking a secret or quest-gated mutation: `points_per_mutation_requirement_unlock` (20). Ordinary mutation picks at growth stages do not count.
- **Vitals warnings.** Warns about hunger, thirst, oxygen, blood and nutrients, each with its own toggle. There are two tiers: a warning at `vitals_warning_high_pct` (0.25) and a critical warning at `vitals_warning_low_pct` (0.10). A tier fires again only after the stat has recovered above the warning level. Warnings give no points.
- **Prime conditions.** Tells the player when one of the ten prime conditions is met or lost. There is one toggle per condition (`prime_condition_1` to `prime_condition_10`).

## Administration

- **Admin list.** Admins are read from the game's `Game.ini` (`companion.ini` `[admin]`, reloaded every `admin_list_reload_sec`, 60). Every admin action is checked again on the server.
- **Bans** (`bans`). The mod keeps its own ban list. Anyone on it is kicked at once, if online, and again if they reconnect.
- **Log relay** (`log_relay`). Streams the server log and the mod's own log to connected admins live. Admins see them in the app's Logs panels.
- **RCON** (`rcon`, **off by default**). Connects to the game's RCON port (`config.ini` `[rcon]`, default `127.0.0.1:8888`) and lets admins announce, direct message, list players, kick, ban and unban, and run commands from the app. It also needs the RCON password set in `config.ini`.
- **Mass grant and revoke.** See [Points and shop](#points-and-shop).
- **Offset health report.** At startup the mod writes `TheIsleETUM\data\reports\offset_health.txt`. It lists every scan target and whether it was found, plus the offsets this build depends on and where each came from. It is a file, not an app panel, so you can read it even if the server is broken. After a game update, read it first.
- **Limits.** The companion server limits non-admins to `non_admin_max_requests_per_sec` (20) and `non_admin_max_in_flight_requests` (8) per connection, and rate-limits suspicious-activity log entries per player.

## Offsets refresh

Setting: `config.ini` `[offsets]` `auto_update` (true).

A game update changes where things are in memory, which makes `offsets.ini` out of date. There are two ways to refresh it. Both read a UE4SS log and a UE4SS object dump from the **new** game build. See `UPDATING_RVAS.md` for the steps.

- **Automatic.** When the game build changes, the mod updates `offsets.ini` itself (and keeps a backup) if it finds the log and dump. The files do not have to come from the same run, but both must be from the new game build. The mod does not check this.
- **By hand.** Run `UpdateOffsets.bat` in `TheIsleETUM`.

## Mumble integration

Toggles: `voip`, `channel_routing`. Settings in `config.ini` `[mumble]` and `[channels]`.

- The mod connects to the Mumble server over Ice (`ice_host`, `ice_port` 6502, `auto_connect`).
- It publishes the server's address into the Mumble root channel description (scrambled when `obfuscate_description = true`), so players' plugins can find it. The description is checked again every `obfuscation_recheck_interval_sec` (300).
- Admins only need to create the Alive channel. The mod creates Dead and Global by copying it if they are missing.
- **Group channels.** Every `refresh_interval_sec` (15) the mod checks which in-game groups have players online. It creates a voice channel for each one as a copy of Alive, with its own password, and removes it once the group is empty. Nobody is moved into a group channel automatically: a player goes into it only when they press the join button in the app, and back out with the leave button. A player's choice lasts only for the current session.
- **Channel routing.** The channel names are set in `[channels]` (`alive_channel`, `dead_channel`, `global_channel`, `group_channel_prefix`), and the routing information goes to the plugin every `routing_interval_sec` (2).

## MySQL storage

Toggle: `mysql_mirroring` (**off by default**, experimental). Connection settings in `config.ini` `[data]`.

- With it on, player data is stored in a MariaDB or MySQL database instead of files. Data goes to the database only, not to both.
- If the database is empty at startup, the mod applies `TheIsleETUM\mysql\schema.sql` itself. If the `players` table already exists, it does nothing, so it never overwrites an existing database.
- The admin **MySQL Transfer** panel moves one data group at a time between files and the database, in either direction.
- `snapshot_storage_mode` (`blob`) chooses how snapshots are stored in the database.

## Companion app

The app talks to the server on port `27021`. It stores its settings, logs and saved servers next to the exe.

- **Builds.** The general-purpose build shows a server chooser. A baked-in build is locked to one server (see `SETUP_AND_USAGE.md`).
- **Player panels.** Account Info, Creator Self-Service (creators only), Dino Storage, Skins, Dead Dinos, Map, Overlays, Skin Shop, Point Shop, Points History, Content Creators, Setup and Graphic Settings.
- **Admin panels** (shown only to admins). Dino Restore, Admin Logs (Chat Logs, Server Log, Mod Log, Mixed Log, Plugin Log Stream), Admin Overrides, Kill Feed, RCON, Shop Editor, Dino Creation, Config (including offsets), Content Creators, MySQL Transfer.
- **Overlays.** A mini-map, a prime tracker and a mutation tracker, drawn in separate windows on top of the game. The game must be in Borderless Windowed mode. The app does not touch the game's memory or process.

## Mumble plugin

Positional audio for Mumble 1.5, in `plugin_isle_positional.dll`.

- It asks the server for each player's position, camera direction and state, and feeds them to Mumble. It finds the server by reading the address the mod published into the Mumble root channel.
- It connects to the mod's TCP port (`config.ini` `[tcp]` `port`, 27020).
- `[audio]` `camera_mode` chooses how the listening point is worked out: `basic` (the dino's position), `boom` (the position plus a distance behind the dino, `boom_distance`, rotated with the camera) or `advanced_boom` (the default; it replicates the game's own camera calculation, but does not follow manual zoom).
- `[proximity]` sets the hearing range (`pa_min_dist`, `pa_max_dist`, `pa_bloom`).
