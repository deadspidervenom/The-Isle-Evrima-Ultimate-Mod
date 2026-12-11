# Updating `offsets.ini` After a Game Update

Every game update changes the numbers in `offsets.ini`. All of them. This page shows how to get the two files the update needs, how to apply them, and how to check the result. You do not need to calculate anything: `UpdateOffsets.bat` does it. Sections 7 to 10 explain where every value comes from, for anyone who wants to check the results by hand.

## The short version

1. Install UE4SS once (section 2).
2. After each game update, take this mod out for one start, run the server with UE4SS alone, and click the dump button in UE4SS's window to make `UE4SS_ObjectDump.txt` (section 3).
3. Put the mod back and double-click `UpdateOffsets.bat` (section 4).
4. Start the server and check the log (section 6). Section 5 is only needed if the log says `RemoteAddr` is wrong.

Both files **must come from the new game build.** The mod and the script cannot tell which build a file came from, so using the right files is your job.

## 1. Words you will see

- **RVA** (relative virtual address) is the position of something inside the server's `.exe`, counted from where Windows loaded it. Windows loads the exe at a different place every launch (the **image base**), but an RVA stays the same for a given game build. The mod works out the real address as `image base + RVA`.
- **Member offset** is the position of a field inside a game object. For example, a controller's `Pawn` field might sit `0x2F0` bytes after the start of the controller. These also change when the game updates.
- All numbers are hexadecimal. In `offsets.ini` they keep a `0x` prefix. The UE4SS dump writes them **without** the prefix.


## 2. Install UE4SS (once)

UE4SS is a free tool that can read a running Unreal Engine game and write down where things are in memory. This mod does not use UE4SS while it runs. It only needs the two files UE4SS writes. You can leave UE4SS installed, or remove it after you have the files.

The server's program folder is `...\TheIsle\Binaries\Win64\`. It contains `TheIsleServer-Win64-Shipping.exe`.

1. Stop the server.
2. Open the UE4SS releases page: <https://github.com/UE4SS-RE/RE-UE4SS/releases>.
3. Open the release called **experimental-latest** and download the zip whose name starts with `UE4SS_v`. (Use the newest experimental build. Its layout puts everything but one file in a `ue4ss` folder, which is the layout this guide uses. If the page's own install instructions differ from what is written here, follow the page.)
4. Open the zip and copy its contents into `...\TheIsle\Binaries\Win64\`. Afterwards that folder must contain **`dwmapi.dll`** and a folder named **`ue4ss`**. Inside `ue4ss` you should see `UE4SS.dll`, `UE4SS-settings.ini` and a `Mods` folder.
5. Open `ue4ss\UE4SS-settings.ini` in Notepad. Check these settings (the line may be a few lines down; do not add a second copy of a line):
   - `GuiConsoleEnabled = 1` turns on UE4SS's own window. It has a **Dumpers** tab with the button that dumps objects, and that is how this guide makes the dump. If the server crashes at startup, see below.
   - `LoadAllAssetsBeforeDumpingObjects = 1` makes UE4SS load everything before it dumps, so the dump has as many values as possible. This is the setting the offsets were last checked with. It needs **several gigabytes of extra memory**, makes the dump slower, and UE4SS warns it can make the game unstable, so stop the server as soon as the dump is written (section 3).
   - `ConsoleEnabled = 1` is optional. It opens a text console next to the server. The `UE4SS.log` file is written either way.
6. Start the server once. When `ue4ss\UE4SS.log` appears, UE4SS is working. Open it. Near the top it prints the folder it uses (`object dumper directory:`), and that is where the dump will be written.

**If the server crashes at startup** with UE4SS installed: in `UE4SS-settings.ini` set `bUseUObjectArrayCache = false` and `GuiConsoleEnabled = 0`, then try again.

**If the UE4SS window is blank or white:** set `GraphicsAPI = dx11`.

## 3. Get a fresh log and dump

You want UE4SS's files to describe the game and nothing else, so do this run **without this mod**. Both are loaded by a DLL placed next to the server exe (UE4SS by `dwmapi.dll`, this mod by `version.dll`), so you can switch the mod off by renaming its file.

1. Stop the server.
2. In `...\Win64\`, rename `version.dll` to `version.dll.off`. This takes the mod out for this run.
3. In `...\Win64\ue4ss\`, delete the old `UE4SS.log` and `UE4SS_ObjectDump.txt` if they exist. This makes sure the files you end up with are new.
4. Start the server the way you normally do. Wait until it has finished loading the map and is ready for players.
5. Open UE4SS's own window (the one `GuiConsoleEnabled = 1` turns on), go to the **Dumpers** tab and click the button that dumps objects. It writes `UE4SS_ObjectDump.txt` into the `ue4ss` folder. The dump is large, so give it a minute. It is finished when the file stops growing. With `LoadAllAssetsBeforeDumpingObjects = 1` it takes longer and the file is bigger, around 100 MB or more.
6. Stop the server straight away. Do not carry on playing on it after this kind of dump.
7. Check the two files in `...\Win64\ue4ss\`:
   - `UE4SS.log` must contain a line starting `MainExe @`, a line `ProcessEvent address`, a line `[PS] Found GUObjectArray:` and a line `[PS] Found FName::ToString:`. Use Notepad's Find. The `MainExe` line can be far down the file.
   - `UE4SS_ObjectDump.txt` must exist and be large. Search it for `TIPlayerController`. If that finds nothing, the dump was taken before the game finished loading. Repeat step 4 and wait longer.
8. Rename `version.dll.off` back to `version.dll`.

**If the UE4SS window does not appear:** check that `GuiConsoleEnabled = 1` is set and that the server did not crash at startup (section 2). Pressing **Ctrl+J** while the server window is active is UE4SS's keyboard shortcut for the same dump. It needs the `Keybinds` mod, which is on in the downloaded zip. That route has not been tried on this server.

**About `LoadAllAssetsBeforeDumpingObjects`.** The offsets in this project were checked against a dump taken with it set to `1`. A dump taken with it left at `0` has not been tried, so it may be missing some values. If you try it and the update reports `not found in the dump`, set the line to `1`, take the dump again, and stop the server as soon as it is written.

## 4. Update `offsets.ini`

Have the new `UE4SS.log` and `UE4SS_ObjectDump.txt` in `...\Win64\ue4ss\`, and `version.dll` back in place. Then use **one** of these two ways. The result is the same.

### The easy way: `UpdateOffsets.bat`

1. Check that `UpdateOffsets.bat` and `UpdateOffsets.ps1` are next to `offsets.ini`, inside `...\Win64\TheIsleETUM\`. (The package already puts them there.)
2. Double-click `UpdateOffsets.bat`.

It saves a backup of `offsets.ini`, reads the three RVAs from the log and the member offsets from the dump, reads `pe_timestamp` from `TheIsleServer-Win64-Shipping.exe` (one folder above), prints every value that changed (`old -> new`), and writes the file. The script uses the same table as the mod.

To see what it would change without writing anything, run the script by hand with `-DryRun`:

```
powershell -ExecutionPolicy Bypass -File UpdateOffsets.ps1 -OffsetsPath offsets.ini -LogPath ..\ue4ss\UE4SS.log -DumpPath ..\ue4ss\UE4SS_ObjectDump.txt -DryRun
```

### The automatic way: let the mod do it

At startup the mod compares the server exe's PE timestamp (a number stamped into the exe when the game was built) with `pe_timestamp` in `offsets.ini`. When they differ, the game was updated. If `auto_update` is on (`config.ini`, section `[offsets]`, on by default), the mod then:

1. Looks for `UE4SS.log` and `UE4SS_ObjectDump.txt` in `...\Win64\ue4ss`. If either is missing it logs that and carries on with the old offsets.
2. Reads the three RVAs from the log, and from the dump every class member offset, struct layout, function parameter block and derived size that is listed in `offsets.ini`. The log does **not** have to come from the same run as the mod. It must come from the same game build as the running server, and that is your responsibility.
3. Saves a backup (`offsets.ini.bak_<date>_<time>`), then replaces `offsets.ini` in one step. Only the values change; comments, spacing and line endings stay.
4. Writes the new `pe_timestamp`, re-reads `offsets.ini` and carries on starting up.

So the simplest routine is: do section 3, put the mod back, start the server, check the log. If you already used `UpdateOffsets.bat`, the timestamps match and the mod has nothing to do.

To switch the automatic update off, set `auto_update = false` in `config.ini`.

Neither way changes `[UNetConnection] RemoteAddr` or `[UObject] ClassPrivate`, because neither is in the dump.

**Tip:** once the update has worked, delete the old `UE4SS.log` and `UE4SS_ObjectDump.txt`. Then, after the next game update, the mod can never apply an old pair by mistake.

### What the mod's log says

Look in `TheIsleETUM.log`.

| Line | Meaning |
|---|---|
| `Automatic offsets update: offsets.ini rewritten from UE4SS.log and ... (N value(s) changed). Backup: ...` | It worked. The changed values are listed on the lines after it, as `[section] key: old -> new`. |
| `The RVAs came from the log last written <date> and the class member offsets from the dump last written <date>` | Check that **both** dates are after the game update. |
| `...skipped: UE4SS.log and UE4SS_ObjectDump.txt must both be in ...` | One of the two files is missing. |
| `...skipped: UE4SS.log does not contain the image base and all three scanned addresses` | The log is incomplete (see section 3, step 7). |
| `...skipped: no class member offsets found in ...` | The dump has none of the expected entries (see section 3, step 7). |
| `Automatic offsets update: not found in the dump: [section] key` | That value was left as it was. Take the dump again with `LoadAllAssetsBeforeDumpingObjects = 1` (end of section 3). |
| `Automatic offsets update: [section] key is not in offsets.ini, so the built-in default is still used` | The key is missing from your `offsets.ini`. Add it, or use the shipped file. |

## 5. `RemoteAddr` (this mod's log)

`[UNetConnection] RemoteAddr` is the one value the dump does not contain. The mod's `NetConnScan` diagnostic finds it:

1. In `config.ini`, set `debug_level = 4` for this one test.
2. Start the server with the mod and **join it as a player**. The scan runs when a player connects.
3. Open `TheIsleETUM.log` and search for `NetConnScan`.
4. Find the line tagged `<-- IP-SHAPED CANDIDATE`. It shows the position and the text found there:
   ```
   [NetConnScan]   netConn+0x0B8: Num=.. Max=.. "<ip address>"   <-- IP-SHAPED CANDIDATE (report this offset)
   ```
   The number after `netConn+` is the `RemoteAddr` value.
5. Put it in `offsets.ini`, set `debug_level` back to `1`, restart, and join again.

If nothing is tagged, the log says `no IP-shaped FString found` for the scanned range.

You only need this when `RemoteAddr` has changed. The log shows `NetConnection::RemoteAddr read back implausible value` as a warning when the value is wrong. At `debug_level` 2 the line `IP from NetConnection:` shows the address that was read.

## 6. After the update

1. **`data\misc\spawn_capture.json` needs no action.** It stores one address (`customizerVtableRva`) that the mod learns from the game's spawn hook. Whenever the hook sees a value different from the stored one, the mod saves the new one by itself. After a game update the old value stays in use until the first player spawns or respawns. **Do not delete the file:** without it, that value is unavailable until a player spawns.
2. Restart the server if you have not already.
3. Check `TheIsleETUM.log` (set `debug_level = 2` for this start):

| Look for | Meaning |
|---|---|
| `PE timestamp OK: 0x...` | The build matches `offsets.ini`. |
| `WaitForObjectArrayReady: GUObjectArray ready` | `GObjects` is correct. If you see `GUObjectArray never became populated` instead, `GObjects` is wrong. |
| `data\reports\offset_health.txt` | Lists every scan target the mod looked for and whether it was resolved. Written at startup, before any hook is installed. |
| The companion app | Players, positions and dino data fill in. |

Set `debug_level` back to `1` afterwards.

## 7. Reference: the file, value by value

| Section | Keys | Where the value comes from |
|---|---|---|
| `[build]` | `pe_timestamp` | The running server exe. Written by the automatic update and by `UpdateOffsets.ps1`. |
| `[rva]` | `GObjects`, `FNameToString`, `ProcessEvent` (all **required**) | UE4SS log |
| `[AController]` through `[TIGameModeBase]` | every field listed | UE4SS dump |
| `[TIPlayerData]` through `[GetChatMessage]` (game struct layouts and function parameter blocks) | every field listed | UE4SS dump |
| `[UNetConnection]` | `RemoteAddr` | This mod's log (section 5) |
| `[UObject]` | `ClassPrivate` | An Unreal Engine layout. It does not change with game updates, and the update leaves it alone |

The mod uses the values in `offsets.ini` even where its built-in defaults differ. The built-in defaults are from older builds, so **do not delete keys from the file** expecting them to fall back to something current.

## 8. Reference: where each value comes from

### The three required RVAs (UE4SS log)

Find these lines in `UE4SS.log`. The `MainExe` line can appear later in the log than the others, so search the whole file.

```
[PS] Found GUObjectArray: 0x7ff692c01930
[PS] Found FName::ToString: 0x7ff68972a070
ProcessEvent address 0x7ff68995c9b0
MainExe @ 0x7ff6883a0000 size=0xb511000
```

For each one: **RVA = address − MainExe base.**

| Key | Calculation (numbers from the example above) | Result |
|---|---|---|
| `GObjects` | `0x7ff692c01930 − 0x7ff6883a0000` | `0xA861930` |
| `FNameToString` | `0x7ff68972a070 − 0x7ff6883a0000` | `0x138A070` |
| `ProcessEvent` | `0x7ff68995c9b0 − 0x7ff6883a0000` | `0x15BC9B0` |

Each result must be smaller than the `size=` value on the `MainExe` line.

### Member offsets (UE4SS dump)

Dump lines for fields look like this. The offset is the hex number after `[o:`.

```
StructProperty /Script/Engine.Controller:ControlRotation [o: 328]
```

Search for `<Class>:<Property> [o:`, take the number, and add `0x` in front. Some keys are a piece of a bigger field, so add a small amount:

| Key in `offsets.ini` | Dump entry | Add |
|---|---|---|
| `[AController]` `PlayerState`, `Pawn` | `Engine.Controller` `PlayerState`, `Pawn` | 0 |
| `ControlRotPitch` / `Yaw` / `Roll` | `Engine.Controller:ControlRotation` | `0x0` / `0x8` / `0x10` |
| `[ATIPlayerController]` `CheatManager`, `NetConnection` | `Engine.PlayerController` (same names) | 0 |
| `SteamId`, `bIsAdminCred`, `bIsDevCred`, `bIsSpectating`, `bPreparingToEntumb` | `TheIsle.TIPlayerController` (same names) | 0 |
| `[APlayerState]` `UniqueId` | `Engine.PlayerState:UniqueID` (capital **D** in the dump) | 0 |
| `PawnPrivate` | `Engine.PlayerState:PawnPrivate` | 0 |
| `PlayerNameData` / `PlayerNameNum` | `Engine.PlayerState:PlayerNamePrivate` | `0x0` / `0x8` |
| `[AActor]` `RootComponent` | `Engine.Actor:RootComponent` | 0 |
| `[USceneComponent]` `TranslationX` / `Y` / `Z` | `Engine.SceneComponent:RelativeLocation` | `0x0` / `0x8` / `0x10` |
| `[ATICharacterBase]` `ID`, `SteamId`, `bIsDead`, `bIsAIControlled`, `PlayerName`, `GroupId`, `FoodType`, `CustomizerData` | `TheIsle.TICharacterBase` (same names) | 0 |
| `[ATIDinosaurBase]` `Growth` and the eight `...CameraYawOffset...` keys | `TheIsle.TIDinosaurBase` (same names) | 0 |
| `[TIGameModeBase]` `AllPlayerControllers` | `TheIsle.TIGameModeBase:AllPlayerControllers` | 0 |

Lines for a struct's fields look like `Class:Field`. Lines for a function's parameters have a second `:`, as in `TheIsle.TIGameModeBase:AddSpawnRequest:bAddHud [o: 450]`. The table above is for class members; the struct and function sections work the same way.

### Struct layouts and function parameter blocks

From `[TIPlayerData]` down to `[GetChatMessage]`, each section in `offsets.ini` is one game struct or one function's parameter block, and each key is a field in the dump. The key name is the field name, and the dump entry is `TheIsle.<Section>:<Key>`. For the function sections the dump entry is `TheIsle.<Class>:<Function>:<Parameter>`:

| Section | Dump entries |
|---|---|
| `[GetCharacterData]`, `[PlayerDataToString]`, `[StringToPlayerData]` | `TheIsle.TISaveManager:<Function>:<Parameter>` |
| `[AddSpawnRequest]`, `[TryToRespawn]` | `TheIsle.TIGameModeBase:<Function>:<Parameter>` |
| `[RequestRespawn]`, `[UpdateChat]`, `[GetChatMessage]` | `TheIsle.TIPlayerController:<Function>:<Parameter>` |
| `[SetHealth]` | `TheIsle.TICharacterBase:SetHealth:NewHealth` |

**Derived values.** These sizes are not in the dump, so each is a field plus a fixed amount:

| Key | Calculation |
|---|---|
| `[TIPlayerData]` `StructSize` | `PersistentInventoryData` + `0x10` |
| `[TIPlayerData]` `ReturnBufferSize` | `PersistentInventoryData` + `0x20` |
| `[CustomizerDataBase]` `Size` | `SkinCode` + `0x10` |
| `[TIEgg]` `Stride` | `CarbContent` + `0x4` |
| `[TISpawnData]` `Size` | `PersistenceLoadRequestId` + `0x8` |
| `[AddSpawnRequest]` `ParamsSize` | `bLoadSaved` + `0x1` |
| `[TryToRespawn]` `ParamsSize` | `PlayerSteamID` + `0x10` |
| `[RequestRespawn]` `ParamsSize` | `ZoneName` + `0x10` |

**Edit by hand.** Two values are not in the dump, so the update leaves them alone: `[UNetConnection] RemoteAddr` (see section 5) and `[UObject] ClassPrivate`. Check both against `offset_health.txt` after an update. The map-zone keys in `[TIEdibleSpawner]` and `[TIMigrationManager]` used to be on this list. They are in the dump under longer names (for example `bBecameMassMig` is `bBecameMassMigration` there), and the update now refreshes them too.

## 9. Reference: `pe_timestamp`

This is a number stamped into the server exe when the game was built. At startup the mod compares it with the value in `[build]` and logs `PE timestamp mismatch: got 0x..., config has 0x...` when they differ. The automatic update and `UpdateOffsets.ps1` both write the exe's value into `offsets.ini`, so it is not normally edited by hand. If you do set it yourself, use the `got` value from that warning.

## 10. Reference: what stays in the code

These are Unreal Engine layouts, not game layouts. They are written into the code because they describe the engine itself, and would only change if the game moved to a different engine version:

- `GUObjectArray`: the object pointer at `+0x10` and the count at `+0x24`. The size of each object item is not typed in: the mod measures it at startup by checking which size makes each object's own index match its slot. It is `0x20` on the current build.
- `UObject`: the class pointer at `+0x10` (also `[UObject] ClassPrivate`), the name index at `+0x18` and the outer pointer at `+0x20`.
- `UFunction`: the function flags at `+0xB0` and the native function pointer at `+0xD8`.
- `FFrame`: the locals pointer at `+0x28`.
- Engine types: `FString` (data pointer, then count at `+0x8` and capacity at `+0xC`), `FText` (16 bytes), `TArray` (data pointer, then count at `+0x8`), `FVector` (three doubles), `FLinearColor` (four floats).
- The parameter blocks of the engine's own functions (`Conv_StringToText`, `Conv_TextToString`, `GetFloatValue`).

They are in `mod_offset_scanner.cpp`, `mod_camerapositionmath.cpp`, `mod_killfeed.cpp`, `mod_hooks.cpp`, `mod_memory.h` and `mod_chat_hook.cpp`.

The field labels inside the game's log lines (`Dino: `, `at: `, `X= Y= Z=`) are also in the code, in `mod_logwatcher.cpp`. The text that marks those lines is in `config.ini` under `[log_patterns]`.
