# The Ultimate Mod

> A server-side mod for *The Isle: Evrima* dedicated servers, with an companion app and an optional Mumble plugin for proximity voice. Standalone: it does not run inside UE4SS.(but currently needs ue4ss server dumps and logs for updates and easy updates)

**Status:** in development since May 2026. The source is published here. See [docs/STATUS.md](docs/STATUS.md) for what is built, what has been tested, and what is not built yet.

[Discord](https://discord.gg/dAUp9E6CdD)

## Warnings

- **Map calibration is not perfect.** The map image does not line up exactly with the game's world coordinates, because of the nature of the map itself. A shipped calibration file (`ETUM/deploy/map_calibration.ini`) gets close, and admins can adjust it in the app, but positions on the map can still be slightly off.
- **Not stress tested.** None of these mods or tools have been stress tested. How they behave on servers with larger player populations is unknown.
- **No proper MP testing** While i did my best to test MP support, a lot of features are not testing with another person.
- **May not be up to date** I partially rushed the job to up date this to the latest version and may not have caught everything. I bring it up because i noticed the 2 migration zones condition seemed to like triggering almost at random during testing.
- **Future updates may not get immediate updates** While i will try to keep this repo up to date, depending on my sitation, memory, and mood i could be up to a year behind. If something breaks make a issue or fix it yourself and push it to the repo. I keep an eye on my emails so if you do that ill get notified.

## What is in this repository

| Folder | What it is |
|---|---|
| `ETUM/mod` | The server mod (`version.dll`) |
| `ETUM/MumblePlugin` | The Mumble positional-audio plugin |
| `IsleCompanion` | The companion app for players and admins |
| `ETUM/deploy` | Default config files, the MySQL scripts and the offsets updater |

## Features

Each feature below is described in more detail in [docs/FEATURES.md](docs/FEATURES.md). Most of them can be switched off in `feature_toggle.ini`; see that file for the full list.

**Server mod (`version.dll`)**
- **Player recognition and chat:** recognises each player on connect, reads chat, and detects joins and leaves from the server log. ([details](docs/FEATURES.md#player-recognition-and-chat))
- **Kill feed:** reports kills from the game's damage hook, with the server's own kill log line as the fallback. ([details](docs/FEATURES.md#kill-feed))
- **Points and shop:** points, a points ledger and history, and a point shop that admins edit in the app. ([details](docs/FEATURES.md#points-and-shop))
- **Content creators:** a creator directory, points for watch time, creator skins and a self-service panel. ([details](docs/FEATURES.md#content-creators))
- **Skins:** presets (shop, legacy and content-creator), custom slots, live skin updates, optional re-apply on login, skin screenshots (hosted by the server itself, static or GIF, or linked from another host such as Imgur) and animated skins. ([details](docs/FEATURES.md#skins))
- **Dinos:** snapshots, storage with slot caps, restore, creation, and a list of dead dinos with their cause of death. ([details](docs/FEATURES.md#dinos))
- **Map:** live positions, party, zones, waypoints and a heatmap, drawn on a map image that is calibrated to the game's world coordinates. ([details](docs/FEATURES.md#map))
- **Notifications:** event rewards, vitals warnings, and prime-condition and mutation notices. ([details](docs/FEATURES.md#notifications))
- **Administration:** bans, log relay, RCON, mass grant and revoke, and an offset health report (`offset_health.txt`). ([details](docs/FEATURES.md#administration))
- **Offsets refresh after a game update:** automatically from UE4SS's log and object dump, or by hand with `UpdateOffsets.bat`. ([details](docs/FEATURES.md#offsets-refresh))
- **Mumble integration:** Ice connection, address publishing so the plugin can find the server, channel routing and group-channel creation. ([details](docs/FEATURES.md#mumble-integration))
- **Custom Prime Conditions** Customize what each prime condition is outside of the defaults if you like.([details](docs/FEATURES.md#dinos))
- **MySQL storage (experimental):** an optional database in place of files. When it is on, data goes to the database only. ([details](docs/FEATURES.md#mysql-storage))

**Companion app (`IsleCompanion.exe`)**
- **Two builds:** a server chooser (general purpose) or a build locked to one server. ([details](docs/FEATURES.md#companion-app))
- **Player panels:** Account Info, Creator Self-Service, Dino Storage, Skins, Dead Dinos, Map, Overlays, Skin Shop, Point Shop, Points History, Content Creators, Setup, Graphic Settings.
- **Overlays:** mini-map, prime tracker and mutation tracker (game in Borderless Windowed mode).
- **Admin panels:** Dino Restore, Admin Logs (chat, server, mod, mixed, plugin), Admin Overrides, Kill Feed, RCON, Shop Editor, Dino Creation, Config (offsets), Content Creators, MySQL Transfer.

**Mumble plugin (`plugin_isle_positional.dll`)**
- **Positional audio and channel routing** for proximity voice, with three camera-position modes (`basic`, `boom`, `advanced_boom`) that you can try and compare. ([details](docs/FEATURES.md#mumble-plugin))

## Documentation

- [docs/FEATURES.md](docs/FEATURES.md): what each feature does.
- [docs/STATUS.md](docs/STATUS.md): what is built and tested, and the unbuilt features with enough detail to pick them up.
- [docs/TICK_RATE_CAPTURE.md](docs/TICK_RATE_CAPTURE.md): a guide for anyone who wants to attempt tick-rate capture, which is not built.
- [docs/SETUP_AND_USAGE.md](docs/SETUP_AND_USAGE.md): building, installing, configuring and using the mod.
- [docs/UPDATING_RVAS.md](docs/UPDATING_RVAS.md): refreshing `offsets.ini` after a game update.

## Core principles

1. **Everything is optional.** Every feature can be switched off in `feature_toggle.ini` (for example, if you do not want voice, turn it off).
2. **Server-side first.** The mod is server-side. The exceptions are the Mumble plugin, which needs a client part, and the companion app, which is basic by design.
3. **Admin-controlled configuration.** Anything configurable lives in the config files and is edited by the admin only. Client-side parts either pull their information from the server or are hardcoded.
4. **Offsets are refreshed from UE4SS output.** After a game update, the mod can update `offsets.ini` from UE4SS's log and object dump, so UE4SS is needed only to produce those two files. They must come from the new game build; the mod does not check this. `UpdateOffsets.bat`
does the same by hand. See [docs/UPDATING_RVAS.md](docs/UPDATING_RVAS.md).

## Contributing

Interested in helping? Open an issue. See [CONTRIBUTING.md](CONTRIBUTING.md) for the ground rules before you do.

## License

This project is licensed under the **GNU Affero General Public License v3.0 (AGPL-3.0)**. See the [LICENSE](LICENSE) file for the full text.

### What that means in plain terms

**✅ You CAN:**
- Use this mod for free, on your own server, for any purpose (personal, community, even commercial).
- Modify the code however you like for your own use.
- Share the mod (modified or not) with others.
- Study the code and learn from it.

**⚠️ If you share or run a modified version, you MUST:**
- Make your modified source code available to anyone who uses it — including players connecting to a server running your modified version (this is the "network use" clause that makes AGPL stronger than regular GPL).
- Keep the same AGPL-3.0 license on your modified/derivative version. You can't relicense it under something more restrictive.
- Clearly state what you changed and give credit to the original project.
- Keep the original copyright and license notices intact.

**❌ You CANNOT:**
- Take this code, modify it, and release it (or run it publicly) as closed-source / proprietary.
- Strip out the license and claim the code as fully your own.
- Sell the code itself as a closed product without also providing the source under AGPL.
- Use this project's code in a closed-source project and only distribute compiled/obfuscated versions.

**In short:** improve it, share it, run it — just keep it open for everyone else too. No forking this into a private, closed-source, paywalled version.

### A note on sensitive/security info

Sharing your source doesn't mean exposing things that would put your server at risk. Before publishing or sharing modified source, you should (and are expected to) redact or zero out anything security-sensitive that's specific to your setup, such as:

- Hardcoded IP addresses or domains
- Server passwords, admin credentials, or RCON details
- API keys, tokens, or webhook URLs
- Database connection strings
- Any other secrets that would let someone compromise, DDoS, or unauthorized-access your server

Replace these with placeholders (e.g. `YOUR_SERVER_IP`, `<REDACTED>`) before sharing. The *code and logic* needs to stay open — your personal server's attack surface doesn't. This is standard practice across open source projects and isn't a violation of AGPL; the license covers the software itself, not your private configuration/secrets.

This isn't legal advice — if you need certainty on a specific use case, consult the [full AGPL-3.0 text](https://github.com/deadspidervenom/The-Isle-Evrima-Ultimate-Mod/blob/main/LICENSE) or a legal professional.
