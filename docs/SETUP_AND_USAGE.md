# Setup and Usage

How to build, install, configure and use the mod. `STATUS.md` lists what is built and how much of it has been tested.

> Back up your server and its save data before installing. The mod is a DLL that runs inside the dedicated server process and reads game memory.

## 1. The three parts

| Part | File you build | Goes on | Needed? |
|---|---|---|---|
| Server mod | `version.dll` | The game server | Yes |
| Companion app | `IsleCompanion.exe` | Each player's PC and admins' PCs | Optional |
| Mumble plugin | `plugin_isle_positional.dll` | Each player's PC | Optional (proximity voice only) |

The mod takes the place of Windows' `version.dll` in the server's folder. The server loads it on start, and it passes every real `version.dll` call on to the genuine one in `System32`. No separate injector is needed.

Features can be switched on and off in `feature_toggle.ini`.

## 2. What you need

**Server owner**
- A Windows machine running the Isle Evrima dedicated server (64-bit).
- To build: Visual Studio with the C++ desktop workload. The projects use platform toolset **v145**, C++17, x64.
- **`libmariadb.dll`** (MariaDB Connector/C 3.4.x, 64-bit). The project links to `libmariadb.lib`, which is an import library for that DLL, so the DLL must be present at runtime. See section 4.
- Optional: a MariaDB or MySQL server for database storage; a Mumble server with its Ice interface enabled for voice features.
- After a game update: UE4SS in `...\Win64\ue4ss` (see `UPDATING_RVAS.md`).

**Players**
- A Windows PC.
- To build the app: the **.NET 8 SDK**.
- For voice: the Mumble 1.5 client.

## 3. Building

### Server mod and Mumble plugin
1. Open `IsleETUMmod.sln` in Visual Studio.
2. Choose **Release | x64** and build the solution.
3. The output is `version.dll` (project `IsleETUMmod`) and `plugin_isle_positional.dll` (project `MumbleVoipPlugin`). The Output window shows where they were written.

Notes:
- Compiler deprecation warnings are treated as errors in this project, so use the `_s` versions of C functions (for example `sscanf_s`).
- The mod links against `ETUM\mod\vendor\mariadb-connector-c\lib\libmariadb.lib`. To use the connector from another folder, build with `/p:MariaDbConnectorDir=<folder>`.
- The Mumble plugin finds the server address automatically. Its built-in fallback address is `0.0.0.0`. To set a fallback, define `PLG_SERVER_HOST_DEFAULT` (and optionally `PLG_TCP_PORT_DEFAULT`) in the plugin project's preprocessor definitions.

### Companion app
```
cd IsleCompanion\src\IsleCompanion.App
dotnet publish -c Release -r win-x64 --self-contained false
```

**This release builds the general-purpose app,** which opens a server chooser. To build a locked version for one server, open `CompanionEndpoint.cs`, set `UseBakedInServer = true`, set `BakedInHost` and `BakedInPort` to your server (default port `27021`), and rebuild.

## 4. Installing on the game server

The server's binary folder is `...\TheIsle\Binaries\Win64\`. It contains `TheIsleServer-Win64-Shipping.exe`.

1. Stop the server.
2. Copy `version.dll` into the `Win64` folder.
3. Put **`libmariadb.dll`** (MariaDB Connector/C 3.4.x, x64, from mariadb.org) next to `version.dll`. This repository does not include it.
4. Create a folder named `TheIsleETUM` inside `Win64` and copy these files from `ETUM\deploy\` into it:
   - `config.ini`
   - `companion.ini`
   - `feature_toggle.ini`
   - `offsets.ini` (must match your game build; see `UPDATING_RVAS.md`)
   - `UpdateOffsets.bat` and `UpdateOffsets.ps1` (the manual alternative to the automatic offsets update)
   - `mysql\schema.sql`, into a `mysql` folder inside `TheIsleETUM` (only for MySQL storage; see section 7)
   - `map_calibration.ini`, into `TheIsleETUM\data\misc\` (optional; without it the map falls back to default bounds, which are less accurate)
5. Edit the files as described in section 5, then start the server.

The mod creates everything else under `TheIsleETUM\data\` and writes its log to `TheIsleETUM\TheIsleETUM.log`.

## 5. Configuration

Edit while the server is stopped and restart afterwards.

### Required
| File | Setting | What to do |
|---|---|---|
| `config.ini` `[server]` | `server_external_ip` | Your server's **public IP address or hostname**. The shipped `0.0.0.0` means "not set": the mod will not publish an address for voice auto-discovery and logs a warning. |
| `config.ini` `[mumble]` | `payload_cipher_key` | Change it from `ChangeMe123`. The default is public. This scrambles the published address; it is not encryption. |
| `offsets.ini` | all values | Must match your game build. |
| Server `Game.ini` | `AdminsSteamIDs=` | Comma-separated SteamID64s. This decides who is an admin in the app. The mod re-reads it every 60 seconds. |

### Other settings
| Setting | Notes |
|---|---|
| `config.ini` `[logging]` `debug_level` | Ships at `1`, the normal day-to-day level. `0` writes no log file. Higher levels (2 to 4) write progressively more and are for diagnosing problems. |
| `config.ini` `[offsets]` `auto_update` | On by default. After a game update the mod refreshes `offsets.ini` itself from UE4SS's log and object dump. See `UPDATING_RVAS.md`. |
| `config.ini` `[startup]`, `[threading]`, `[log_patterns]` | Limits and game log wording that used to be fixed in the code: how long to wait for the map to load, the game-thread queue size, and the text of the game's ready, kill, join and leave log lines. If a game update changes that wording, fix it here. |
| `companion.ini` | Lists the rewards, prices, slot counts, retention caps, heatmap tuning and skin limits, with their defaults. |
| `config.ini` `[tcp]` `normalize_local_test_ips` | Set to `false` on a production server so two players behind one router are not treated as the same player. |
| `config.ini` `[channels]` passwords | Blank by default. Set them to keep ordinary Mumble users out of the managed channels. |

### Feature toggles
`feature_toggle.ini` switches features on or off. Everything is on except `rcon` and `mysql_mirroring`. Some features depend on core ones (`presence_tracking`, `chat_hook`, `tcp_server`). If a core one is off, the features that depend on it are switched off and the log says so.

### Optional integrations
- **Twitch and YouTube chat sending** (`companion.ini`, section `[oauth]`): all blank. Instructions are in the file. Players can watch streams without it. The values are sent in plain text to every connecting app, because the app connection is not encrypted.
- **MySQL:** section 7. Experimental.
- **RCON:** set `rcon = true` in `feature_toggle.ini` and `rcon_enabled = true` in `config.ini` `[rcon]`, then fill in the rest of that section. The game's RCON must be enabled, with its password in `rcon_password`.

### Ports
| Port | Open to players? | Used for |
|---|---|---|
| Your game port | Yes | The game |
| 27020 (TCP) | Yes, if you use voice | Mumble plugin to the mod |
| 27021 (TCP) | Yes | Companion app to the mod |
| 64738 | Yes, if you use voice | Mumble server (Mumble's default) |
| 6502 (TCP) | No, keep local | Mumble Ice interface |
| 3306 (TCP) | No, keep local | MySQL |
| RCON port | No, keep local | RCON |

## 6. Voice (optional)

1. Run a Mumble server with the **Ice** interface enabled on `127.0.0.1:6502`, and set an Ice secret.
2. In `config.ini` `[mumble]`: leave `ice_host` blank to auto-detect (it tries `server_external_ip`, then `127.0.0.1`), keep `ice_port = 6502`, put the secret in `ice_secret`, and keep `auto_connect = true`.
3. In Mumble, create the channel named in `alive_channel` (default `EVRIMA Alive`). When the Ice link connects, the mod creates the Dead and Global channels by copying Alive if they do not exist, and publishes your server address into the root channel description (scrambled) so players' plugins can find it.
4. Each player installs `plugin_isle_positional.dll` from Mumble's plugin settings and turns on positional audio. The plugin finds the address by itself and connects to port 27020.
5. The `camera_mode` setting in `config.ini` `[audio]` takes `basic`, `boom` or `advanced_boom`. The sound of these modes has not been tested yet, so feedback on them is welcome.

## 7. MySQL storage (experimental)

Off by default. Tested, but not extensively. **When it is on, data goes to the database only, not to files.** Back up before switching.

1. Create an empty database (default name `isle_ETUM`) and a user with rights on it.
2. Put the details in `config.ini` `[data]`: `mysql_host`, `mysql_port`, `mysql_user`, `mysql_password`, `mysql_database`.
3. Put `schema.sql` in `TheIsleETUM\mysql\`. When the database is empty, the mod applies it by itself at startup. You can also run it by hand; it can safely be run again.
4. Set `mysql_mirroring = true` in `feature_toggle.ini` and restart.
5. The admin **MySQL Transfer** panel moves data between files and MySQL in either direction.

## 8. Using the companion app

**First launch.** The app opens the server chooser. Pick *Direct connect*, enter your server's address and port `27021`, or save servers for next time (stored in `config\servers.json` next to the exe). Settings, logs and the credential file are kept next to the exe too, so the app is portable.

**Getting recognised.** The app has no password. The server works out who you are from your game or voice session. Until you have joined the game or the voice server at least once, the app shows a waiting state instead of an error. Connect from the same network you play from: the server compares the app's IP address with the one on file.

**Player panels.** Account Info · Creator Self-Service (creators only) · Dino Storage · Skins · Dead Dinos · Map · Overlays (mini-map, prime tracker, mutation tracker; game in Borderless Windowed mode) · Skin Shop · Point Shop · Points History · Content Creators · Setup · Graphic Settings.

**Admin panels.** Dino Restore · Admin Logs (chat, server, mod, mixed and plugin logs) · Admin Overrides · Kill Feed · RCON · Shop Editor · Dino Creation · Config (including offsets) · Content Creators · MySQL Transfer.

Admin status comes from the server. Every admin action is checked again on the server.

## 9. First-run checklist

1. Start the server and open `TheIsleETUM\TheIsleETUM.log`. The mod should load, with no `PE timestamp mismatch` warning.
2. Open `TheIsleETUM\data\reports\offset_health.txt` and check for unresolved targets.
3. Join the game. Your player should appear in `data\players\`.
4. Start the app, connect, and check that Account Info fills in.
5. If you use voice, check that the Dead and Global channels appeared and the plugin connects.

## 10. Troubleshooting

| Problem | Where to look |
|---|---|
| No `TheIsleETUM.log` appears | `version.dll` and `libmariadb.dll` must both be in the `Win64` folder. `debug_level = 0` also writes no log. |
| `GUObjectArray never became populated` | The `GObjects` value is wrong for this build. See `UPDATING_RVAS.md`. |
| `PE timestamp mismatch` | The game was updated. See `UPDATING_RVAS.md`. |
| `server_external_ip` warning | `server_external_ip` is still `0.0.0.0`. |
| The app cannot connect | Port 27021, `[companion] enabled`, and the address you entered. |
| Features stop working after a patch | Field offsets in `offsets.ini` changed. See `UPDATING_RVAS.md`. |
| `NetConnection::RemoteAddr read back implausible value` | `RemoteAddr` in `offsets.ini` is wrong. See `UPDATING_RVAS.md` section 5. |

## 11. Licence and credits

See the `LICENSE` file in the repository root. Third-party parts keep their own licences: MinHook, the Mumble plugin API, MariaDB Connector/C (LGPL-2.1-or-later, linked dynamically, licence text in `ETUM\mod\vendor\mariadb-connector-c\COPYING.LIB`) and Avalonia. The map image `gateway-map.webp` comes from a community map project; check its terms and credit it before you publish.
