# The Ultimate Mod

> A server-side, standalone mod project — independent from UE4SS.

**Status:** In development since ~May 2026 (started 7/5/2026 write-up).

This repository currently serves as a **project shell**. There's no source code here yet. Once the project reaches an acceptable state — or if it's abandoned — the full source will be uploaded here.

[Discord](https://discord.gg/dAUp9E6CdD)

## Why a shell repo?

The goal is to let the community shape this mod before the code is set in stone. Open an issue with a feature you'd like to see, and it'll be reviewed to determine:

- Whether it's technically possible
- How it could be implemented
- An explanation of the approach

## Core Principles

1. **Everything is optional.** Every feature can be toggled off (e.g. don't want VOIP? Disable it).
2. **"Working on" means proven.** A feature isn't marked as "working on" until at least a basic version of it has been built and proven functional. Anything not yet at that stage is simply a possibility under consideration.
3. **Server-side only.** All code is server-side, with the sole exception of the Mumble plugin (which requires a client component). A companion app may be developed alongside this project, but expect it to be basic — GUI design isn't a strength here.
4. **Admin-controlled configuration.** Anything configurable lives in the config file and is admin-edit only. Client-side elements either pull info from the server or are hardcoded. Nothing is left casually accessible to regular users.
5. **Manual updates for now.** Full auto-updating is outside current scope/expertise. When the game updates, you'll need UE4SS installed to generate offset dumps (from the UE4SS log and object dump) in order to update this mod. The project will be maintained, but if you don't want to wait on updates, this is the workaround.

## Feature Roadmap

### ✅ Implemented (Fully)
### Server Mod ~ Edits focused more on the server mod
- Detailed chat logger
- Mumble Channel Auto Generation ~ Outside of 1 channel this mod generates all the Channels it needs Automatically, you can customize the channels of course. Just less setup needed for admins.

### Companion APP ~ Edits focused more on the companion app
- Content Creators tab with watch time tracker, points earned tracker, and such.
- Admin tools for moderation ~ Currently added; log viewers, Points player management, remote mod config and affiliate manager.
- Companion app + mumble firewall exceptions install if needed
- Mumble Plugin easy install
- Companion app dark/light mod + minimize to tray
- Content Creator self service for stream link updates
- Twitch and Google oauth (secrets handled server side) for chatting with streamers
- Admin tools for moderation
- Dead dino tracker ~ Lets players keep track of their deaths, get various info on their dead dino, and save favorite dinos. What is shown is in account info list besides 'Vitals'.
- Account info ~ While it has been there in part since the companion app was built, it now is feature complete with the addition of an active dino tracker. Below items are what is tracked. All of it is viewable while not in game if you are linked. So you can check the state of you dino while offline.
  - Prime tracker 
  - Mutation tracker ~ for special requirement mutations
  - Active mutations ~ Mutations you have unlocked and are in use.
  - Vitals ~ various stats directly about your dino
  - Summary ~ misc content such as mate name, ancestors, a copy ready skin code, and growth
  - Nutrients
  - Negative Effects ~ Tracker for if you have fractures or what not.
  - How you Died ~ currently not setup but on account info it will just show "Alive" and on dead dinos it will let you know how you died (if trackable).
- Point shop
- Skin color system ~ Have affiliate skins, skin presets, and a custom skin tool. It also auto-applies on login and respawn.
- Map auto-update with dynamic info, including heatmaps ~ Fully implemented, though some features need live server testing
- Point Ledger ~ Simple GUI to show you where and how you earn and lose points.
  
### Both ~ Edits that were equal parts server and companion app
- Point system based on gameplay ~ Playtime section added and watching affiliates added
- Admin dino restore function (for rule-breaking / dino griefing) ~ Able to fully restore and edit dino data on said restore. This lets you revert damage from rule breaking.
- Dino storage and loading ~ Its good to go; full store, load, rename, and delete pipeline. You can also view i dino's stats.
- Auto-linking between Mumble and the game server ~ Full auto-linking built in and is server agnostic(mumble). This means this one (mumble) plugin can be used with any server that uses this mod.
- Group based Mumble Channels ~ If a player is in a group in game they get a group mumble channel they can join via the app.
- Notification system for various events / Points based on in game events ~ Get notifications for achieving prime conditions, unlocking mutations, or getting low hunger, thirst, oxygen, or nutrients. For any positive notification outside of prime conditions you get a point reward.
  
### 🔧 Working On
- Polishing the companion app as is
- Advanced Mumble-based VOIP (positional audio) ~ Needs live audio testing for "Ready for release" state

### 📋 Planned

- Dino meal time — auto-spawning food sources during high-traffic hours to prevent scarce food from killing baby dinos
- Admin tools for events
- QOL and utility features across various aspects
### 🚫 Currently Unplanned

- **Independent offset auto-updater** — Attempted and shelved after too much time spent. Not currently worth the R&D required to make it foolproof.
- **Re-enabling or circumventing developer mode lock** — Out of respect for the original developers' choices, this won't be pursued without explicit permission. If a dev gives the go-ahead (even limited to personal/test server use), it may be reconsidered — but only with full confidence the devs are okay with it.

## Contributing

Interested in helping? Open an issue. See [CONTRIBUTING.md](CONTRIBUTING.md) for the ground rules before you do.

## Testers Needed

Several features need testing help — if you're interested, open an issue or reach out.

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
