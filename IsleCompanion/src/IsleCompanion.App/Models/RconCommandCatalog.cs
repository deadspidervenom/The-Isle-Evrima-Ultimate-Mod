using System.Collections.Generic;

namespace IsleCompanion.App.Models;

/// <summary>
/// Describes what input a given RCON opcode needs, so RconViewModel's
/// generic command runner can show the right fields and build the
/// correct comma-joined args string without a bespoke form per opcode.
/// Every shape maps to ExecRaw's positional, comma-joined convention
/// (mod_rcon_client.h) — none of these are key=value, order matters.
/// </summary>
public enum RconArgShape
{
    /// <summary>No arguments, no player needed. E.g. ServerDetails, WipeCorpses.</summary>
    None,
    /// <summary>One required free-text field, no player. Args = text. E.g. Announce.</summary>
    Text,
    /// <summary>One optional free-text field, no player. Args = text (may be empty). E.g. Save's backup name.</summary>
    OptionalText,
    /// <summary>One numeric field, no player. Args = number. E.g. SetGrowthMultiplier, AIDensity.</summary>
    Number,
    /// <summary>Player selection required, no extra fields. Args = steamId. E.g. per-player AddWhitelist.</summary>
    PlayerOnly,
    /// <summary>Player selection OPTIONAL (blank = "all players"). Args = steamId or "". E.g. GetPlayerData.</summary>
    PlayerOptional,
    /// <summary>Player required + a reason text field. Args = steamId,reason. E.g. Kick.</summary>
    PlayerReason,
    /// <summary>Player required + reason text + duration number (seconds, 0 = permanent per the project's own testing/assumption). Args = steamId,reason,duration. Ban only.</summary>
    PlayerReasonDuration,
    /// <summary>Player required + a message text field. Args = steamId,message. DirectMessage only.</summary>
    PlayerMessage,
}

/// <summary>
/// One catalog row = one RCON opcode. Opcode/arg-shape values are per
/// EVRIMA_RCON_opcode_table_v2.txt (person-confirmed
/// authoritative) — see mod_rcon_client.h for the
/// cross-source verification history behind each entry.
/// </summary>
public sealed class RconCommandDef
{
    public required byte Opcode { get; init; }
    public required string Name { get; init; }
    public required RconArgShape Shape { get; init; }
    public string? FieldWatermark { get; init; }
    /// <summary>Shown as a persistent warning near the field area whenever this command is selected — used for the native Ban entry's reversibility caveat.</summary>
    public string? Warning { get; init; }

    /// <summary>True for any shape that shows/uses a player selector at all (required or optional).</summary>
    public bool UsesPlayer => Shape is RconArgShape.PlayerOnly or RconArgShape.PlayerOptional
        or RconArgShape.PlayerReason or RconArgShape.PlayerReasonDuration or RconArgShape.PlayerMessage;

    public bool PlayerRequired => Shape is RconArgShape.PlayerOnly
        or RconArgShape.PlayerReason or RconArgShape.PlayerReasonDuration or RconArgShape.PlayerMessage;

    public bool ShowsTextField => Shape is RconArgShape.Text or RconArgShape.OptionalText
        or RconArgShape.PlayerReason or RconArgShape.PlayerReasonDuration or RconArgShape.PlayerMessage;

    public bool ShowsNumberField => Shape is RconArgShape.Number or RconArgShape.PlayerReasonDuration;

    public bool IsBan => Shape == RconArgShape.PlayerReasonDuration;
}

/// <summary>
/// The full known opcode set. 0x01 (Auth) and 0x02 (ExecCommand prefix)
/// are frame-structure bytes, not commands, and aren't listed. 0x60
/// (Pause) is excluded on purpose — confirmed broken/stub
/// and blocked server-side anyway
/// (handleAdminRconExec rejects it with OPCODE_BLOCKED before even
/// trying), so listing it here would just be a button that always fails.
/// 0x94 (ToggleAILearning) is also excluded — the project owner confirmed it's
/// an official-servers-only command, not applicable to a private/
/// self-hosted server. Unlike 0x60 it isn't blocked server-side (nothing
/// stops an admin from reaching it via a raw opcode elsewhere), just left
/// out of this catalog since it wouldn't do anything useful here.
/// Announce/Kick/(mod-owned)Ban/GetPlayerList/GetQueueStatus already have
/// first-class dedicated UI elsewhere in RconView — they're included here
/// too anyway so this catalog is genuinely complete, per the project's own
/// "all of the rcon commands" ask; duplication is intentional, not an
/// oversight.
/// </summary>
public static class RconCommandCatalog
{
    public static IReadOnlyList<RconCommandDef> All { get; } = new List<RconCommandDef>
    {
        new() { Opcode = 0x10, Name = "Announce", Shape = RconArgShape.Text, FieldWatermark = "Message broadcast to every connected player" },
        new() { Opcode = 0x11, Name = "Direct Message", Shape = RconArgShape.PlayerMessage, FieldWatermark = "Private message to the selected player" },
        new() { Opcode = 0x12, Name = "Server Details", Shape = RconArgShape.None },
        new() { Opcode = 0x13, Name = "Wipe Corpses", Shape = RconArgShape.None },
        new() { Opcode = 0x14, Name = "Get Playables", Shape = RconArgShape.None },
        new() { Opcode = 0x15, Name = "Update Playables", Shape = RconArgShape.Text, FieldWatermark = "Dino1:enabled,Dino2:disabled,..." },
        new() { Opcode = 0x19, Name = "Toggle Migrations", Shape = RconArgShape.None },
        new()
        {
            Opcode = 0x20, Name = "Ban (native RCON)", Shape = RconArgShape.PlayerReasonDuration,
            FieldWatermark = "Reason",
            Warning = "Calls the server's native ban directly. Duration is in seconds, 0 = permanent (an assumption, not independently confirmed). There is no known way to undo this via RCON — use the Bans card above instead if you might need to reverse it.",
        },
        new() { Opcode = 0x21, Name = "Toggle Growth Multiplier", Shape = RconArgShape.None },
        new() { Opcode = 0x22, Name = "Set Growth Multiplier", Shape = RconArgShape.Number, FieldWatermark = "e.g. 2.0" },
        new() { Opcode = 0x23, Name = "Toggle Net Update Distance Checks", Shape = RconArgShape.None },
        new() { Opcode = 0x30, Name = "Kick", Shape = RconArgShape.PlayerReason, FieldWatermark = "Reason" },
        new() { Opcode = 0x40, Name = "Get Player List", Shape = RconArgShape.None },
        new() { Opcode = 0x50, Name = "Save", Shape = RconArgShape.OptionalText, FieldWatermark = "Backup name (optional)" },
        new() { Opcode = 0x70, Name = "Custom Command", Shape = RconArgShape.Text, FieldWatermark = "Free-form Unreal-style console command" },
        new() { Opcode = 0x77, Name = "Get Player Data", Shape = RconArgShape.PlayerOptional },
        new() { Opcode = 0x81, Name = "Toggle Whitelist", Shape = RconArgShape.None },
        new() { Opcode = 0x82, Name = "Add To Whitelist", Shape = RconArgShape.Text, FieldWatermark = "SteamID64 (comma-separated for multiple)" },
        new() { Opcode = 0x83, Name = "Remove From Whitelist", Shape = RconArgShape.Text, FieldWatermark = "SteamID64 (comma-separated for multiple)" },
        new() { Opcode = 0x84, Name = "Toggle Global Chat", Shape = RconArgShape.None },
        new() { Opcode = 0x86, Name = "Toggle Humans", Shape = RconArgShape.None },
        new() { Opcode = 0x90, Name = "Toggle AI", Shape = RconArgShape.None },
        new() { Opcode = 0x91, Name = "Disable AI Classes", Shape = RconArgShape.Text, FieldWatermark = "Class1,Class2,..." },
        new() { Opcode = 0x92, Name = "AI Density", Shape = RconArgShape.Number, FieldWatermark = "0.0 - 1.0" },
        new() { Opcode = 0x93, Name = "Get Queue Status", Shape = RconArgShape.None },
        // 0x94 ToggleAILearning intentionally omitted — the project owner
        // confirmed it's an official-servers-only command, not usable on
        // a private/self-hosted server like this project targets.
    };
}
