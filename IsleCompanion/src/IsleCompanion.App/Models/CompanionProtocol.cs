using CommunityToolkit.Mvvm.ComponentModel;
using System.Text.Json.Nodes;

namespace IsleCompanion.App.Models;

/// <summary>
/// One inbound line that carries a "reqId" — a correlated response to an
/// earlier request. Distinct from <see cref="CompanionPush"/>, which
/// has no reqId and instead carries a "push" type.
/// </summary>
public sealed class CompanionResponse
{
    public required string ReqId { get; init; }
    public bool Ok { get; init; }
    public string? Error { get; init; }
    public JsonObject? Data { get; init; }
}

/// <summary>
/// One inbound line with no reqId — a server-initiated push (live log line,
/// live chat line, PONG, etc)..
/// </summary>
public sealed class CompanionPush
{
    public required string Push { get; init; }
    public JsonObject Raw { get; init; } = new();
}

/// <summary>
/// Field set for ADMIN_CREATE_AFFILIATE / ADMIN_UPDATE_AFFILIATE.
/// For a create, every field the caller cares about should be set. For an
/// update, leave any field null to have the server keep whatever is
/// already on disk for that field (mod_companion_affiliates.cpp's
/// AdminUpdate handler treats an absent JSON key as "unchanged", not as
/// "clear it") — FileName is the only field that's always required, since
/// it's how the server locates the record to create/overwrite.
/// </summary>
public sealed class AffiliateEditFields
{
    public required string FileName { get; init; }
    public string? Name { get; init; }
    public string? Link { get; init; }
    public string? Platform { get; init; }
    public string? ContentType { get; init; }
    public string? Skin { get; init; }
    public string? SteamId { get; init; }
    public string? Status { get; init; }
    public double? PointsPerHour { get; init; }
    public double? PointsMultiplier { get; init; }
    public double? SkinUnlockWatchHours { get; init; }
    // same "nested JSON smuggled through one flat
    // string field" convention SAVE_CUSTOM_SKIN's own colorsJson uses.
    // Null = leave whatever colors are already on disk unchanged, same
    // "absent key = unchanged" rule every other field on this class
    // already follows for an update.
    public string? ColorsJson { get; init; }
    // This creator's skin animation as JSON ("" removes it; null = leave it alone). Admin-authored, so it
    // may use far more colours per field than a player's; carried as a string field like ColorsJson.
    public string? AnimationJson { get; init; }
    /// <summary>This creator's skin picture: "etum:..." (hosted on the server) or an http(s) link. "" removes it; null leaves it alone.</summary>
    public string? SkinScreenshot { get; init; }

    public JsonObject ToArgs()
    {
        var o = new JsonObject { ["fileName"] = FileName };
        if (Name is not null) o["name"] = Name;
        if (Link is not null) o["link"] = Link;
        if (Platform is not null) o["platform"] = Platform;
        if (ContentType is not null) o["contentType"] = ContentType;
        if (Skin is not null) o["skin"] = Skin;
        if (SteamId is not null) o["steamId"] = SteamId;
        if (Status is not null) o["status"] = Status;
        if (PointsPerHour is not null) o["pointsPerHour"] = PointsPerHour.Value;
        if (PointsMultiplier is not null) o["pointsMultiplier"] = PointsMultiplier.Value;
        if (SkinUnlockWatchHours is not null) o["skinUnlockWatchHours"] = SkinUnlockWatchHours.Value;
        if (ColorsJson is not null) o["colorsJson"] = ColorsJson;
        if (AnimationJson is not null) o["animationJson"] = AnimationJson;
        if (SkinScreenshot is not null) o["skinScreenshot"] = SkinScreenshot;
        return o;
    }
}

/// <summary>
/// Shop Editor — the create/update payload for an
/// admin-authored skin preset. Same "absent key = leave unchanged" rule
/// AffiliateEditFields uses, for the same reason: a partial edit that omits
/// ColorsJson must not silently reset a preset's palette to black.
/// </summary>
public sealed class SkinPresetEditFields
{
    /// <summary>On-disk file name, e.g. "albino_rex.ini" — the record's identity.</summary>
    public required string FileName { get; init; }
    public string? Name { get; init; }
    public long?   Price { get; init; }
    /// <summary>"" for a normal preset. "example" is rejected server-side — it's reserved for the seeded template.</summary>
    public string? Status { get; init; }
    public string? ColorsJson { get; init; }
    /// <summary>
    /// The preset's per-field animations as JSON, or "" to remove them. null = leave
    /// whatever the preset has untouched, same rule as ColorsJson. Carried as a string field because the
    /// protocol's lines are flat — same trick as ColorsJson.
    /// </summary>
    public string? AnimationJson { get; init; }
    /// <summary>Optional http(s) image link; "" removes it, null leaves whatever the preset has untouched.</summary>
    public string? ScreenshotUrl { get; init; }

    public JsonObject ToArgs()
    {
        var o = new JsonObject { ["fileName"] = FileName };
        if (Name is not null) o["name"] = Name;
        if (Price is not null) o["price"] = Price.Value;
        if (Status is not null) o["status"] = Status;
        if (ColorsJson is not null) o["colorsJson"] = ColorsJson;
        if (AnimationJson is not null) o["animationJson"] = AnimationJson;
        if (ScreenshotUrl is not null) o["screenshot"] = ScreenshotUrl;
        return o;
    }
}

/// <summary>
/// One row from LIST_AFFILIATES's response ( — player-facing fields
/// only; SteamId/PointsPerHour/PointsMultiplier are admin/economy internals
/// the server never sends to this endpoint, see mod_companion_server.cpp's
/// handleListAffiliates).
/// </summary>
public sealed partial class AffiliateInfo : ObservableObject
{
    public required string FileName { get; init; }
    public required string Name { get; init; }
    public required string Link { get; init; }
    public required string Platform { get; init; }
    public required string ContentType { get; init; }
    public string Skin { get; init; } = string.Empty;
    // the actual 10 FLinearColor values behind Skin above,
    // only present when Skin is non-empty. Kept as the raw JsonObject
    // here (Models stays Avalonia/ViewModel-free) rather than converted to
    // swatches/brushes at this layer — see ContentCreatorSkinRowViewModel
    // (ViewModels/Panels/ContentCreatorSkinsViewModel.cs) for where that
    // conversion actually happens, same "raw data in Models, display
    // conversion in the ViewModel" split SkinShopPresetRowViewModel/
    // OwnedPresetRowViewModel already use for a preset's own colors.
    public JsonObject? Colors { get; init; }
    /// <summary>The creator's skin animation (raw, like Colors), when it has one — shown as moving swatches by the view models.</summary>
    public JsonObject? Animation { get; init; }
    /// <summary>Picture of this creator's skin ("etum:..." or http(s)), when it has one.</summary>
    public string? Screenshot { get; init; }

    /// <summary>
    /// The preset display name <see cref="Skin"/> resolves to,
    /// or empty when it resolves to nothing.
    ///
    /// Resolved SERVER-side (handleListAffiliates). Not done here on
    /// purpose: LIST_SKIN_PRESETS hides retired presets from players who
    /// don't own them, so a client resolving this itself would decide a
    /// creator's retired skin didn't exist — for everyone who never bought
    /// it, and only for them.
    /// </summary>
    public string SkinDisplayName { get; init; } = string.Empty;

    /// <summary>
    /// Whether <see cref="Skin"/> named a real preset. False covers both
    /// "no skin configured" and "a name that points at nothing" — the
    /// placeholder "example_id" in three of the seeded affiliate files
    /// being the case that prompted this. Anywhere a creator's skin is
    /// surfaced should show nothing at all rather than a dead reference.
    /// </summary>
    public bool SkinResolved { get; init; }

    /// <summary>
    /// Whether this creator has an actual palette to show — from
    /// their own Skin_* lines, or from the preset their skin name resolves
    /// to. THIS, not <see cref="SkinResolved"/>, is what decides whether a
    /// creator's skin can be displayed.
    ///
    /// The two came apart because Content_Creator_Skin is a Point Shop
    /// item name while the Content Creator Skins page renders the
    /// affiliate's own inline colours. A creator can have colours under a
    /// name that matches no preset (which gating on SkinResolved wrongly
    /// hid), or name a real preset while carrying no colours of their own
    /// (which the old blank-check wrongly showed as an empty tile).
    /// </summary>
    public bool SkinHasColors { get; init; }

    /// <summary>The label for this creator's skin: the resolved preset name where there is one, otherwise the raw name from the ini, which is still what the creator calls it.</summary>
    public string SkinLabel => SkinResolved ? SkinDisplayName : Skin;

    public string Status { get; init; } = "affiliate";

    // per-row stats — this player's OWN numbers for this creator,
    // NOT part of LIST_AFFILIATES/FromJson below. Populated by a separate
    // GET_MY_CREATOR_STATS fetch and merged in afterward (see
    // ContentCreatorsViewModel.RefreshAsync) — start at defaults (0/false)
    // for every row so the directory renders immediately without waiting
    // on that second round trip; rows for creators this player has never
    // watched simply stay at defaults rather than the merge finding
    // nothing to update. Observable (unlike the fields above, which never
    // change post-construction) specifically so the already-rendered tile
    // updates live once the merge happens, rather than needing the whole
    // list rebuilt/re-bound.
    [ObservableProperty] private double _watchHours;
    [ObservableProperty] private long _pointsEarned;
    [ObservableProperty] private bool _skinUnlocked;

    /// <summary>
    /// What the directory row says about this creator's skin.
    ///
    /// Three states rather than the old two, because "unlocked / not
    /// unlocked" had no way to express "this creator has no skin at all" —
    /// which, before <see cref="SkinResolved"/> existed, silently included
    /// every creator whose ini named a preset that doesn't exist.
    /// </summary>
    public string SkinBadgeText => !SkinHasColors
        ? string.Empty
        : SkinUnlocked
            ? $"\u2713 {SkinLabel} unlocked"
            : $"Skin: {SkinLabel}";

    /// <summary>Green "unlocked" state. Mutually exclusive with <see cref="ShowSkinOffer"/> — two TextBlocks rather than one with a conditional brush, since compiled bindings would need a converter for that and this needs none.</summary>
    public bool ShowSkinUnlocked => SkinHasColors && SkinUnlocked;

    /// <summary>Muted "here's what's on offer" state, for a real skin this player hasn't unlocked.</summary>
    public bool ShowSkinOffer => SkinHasColors && !SkinUnlocked;

    partial void OnSkinUnlockedChanged(bool value)
    {
        OnPropertyChanged(nameof(SkinBadgeText));
        OnPropertyChanged(nameof(ShowSkinUnlocked));
        OnPropertyChanged(nameof(ShowSkinOffer));
    }

    public static AffiliateInfo FromJson(JsonObject o) => new()
    {
        FileName = o["fileName"]?.GetValue<string>() ?? string.Empty,
        Name = o["name"]?.GetValue<string>() ?? string.Empty,
        Link = o["link"]?.GetValue<string>() ?? string.Empty,
        Platform = o["platform"]?.GetValue<string>() ?? string.Empty,
        ContentType = o["contentType"]?.GetValue<string>() ?? string.Empty,
        SkinDisplayName = o["skinDisplayName"]?.GetValue<string>() ?? string.Empty,
        SkinResolved = o["skinResolved"]?.GetValue<bool>() ?? false,
        SkinHasColors = o["skinHasColors"]?.GetValue<bool>() ?? false,
        Skin = o["skin"]?.GetValue<string>() ?? string.Empty,
        Colors = o["colors"] as JsonObject,
        Animation = o["animation"] as JsonObject,
        Screenshot = o["screenshot"]?.GetValue<string>(),
        Status = o["status"]?.GetValue<string>() ?? "affiliate",
    };
}

/// <summary>
/// One row from ADMIN_LIST_AFFILIATES's response — the admin-only
/// counterpart to <see cref="AffiliateInfo"/>. That player-facing endpoint
/// deliberately omits SteamId/PointsPerHour/PointsMultiplier and filters
/// out the seeded "example" status row; this one includes all of it, since
/// the admin editor needs to see (and round-trip back through
/// ADMIN_UPDATE_AFFILIATE) a creator's full record to actually edit it —
/// see ConnectionService.AdminListAffiliatesAsync's own remarks for why
/// AffiliateInfo alone isn't enough for this panel.
/// </summary>
public sealed class AdminAffiliateInfo
{
    public required string FileName { get; init; }
    public required string Name { get; init; }
    public required string Link { get; init; }
    public required string Platform { get; init; }
    public required string ContentType { get; init; }
    public string Skin { get; init; } = string.Empty;
    // mirrors AffiliateInfo.Colors below: present
    // only when Skin is non-empty (see handleAdminListAffiliates' own
    // "colors only when there's a skin name to attach them to" comment).
    // Raw JsonObject rather than a parsed SkinColors here too, for the
    // same reason AffiliateInfo.Colors stays raw — SkinColorFieldViewModel
    // (SkinShared.cs) is what actually knows how to read/write it.
    public JsonObject? Colors { get; init; }
    /// <summary>This creator's skin animation ({} / null = a still skin).</summary>
    public JsonObject? Animation { get; init; }
    /// <summary>This creator's skin picture, when set.</summary>
    public string? Screenshot { get; init; }
    public string SteamId { get; init; } = string.Empty;
    public string Status { get; init; } = "affiliate";
    public double PointsPerHour { get; init; }
    public double PointsMultiplier { get; init; } = 1.0;
    // see AffiliateRecord::skinUnlockWatchHours (mod_companion_affiliates.h)
    // for the full explanation. 0 = disabled/no watch-time unlock for this creator's skin.
    public double SkinUnlockWatchHours { get; init; }

    public static AdminAffiliateInfo FromJson(JsonObject o) => new()
    {
        FileName = o["fileName"]?.GetValue<string>() ?? string.Empty,
        Name = o["name"]?.GetValue<string>() ?? string.Empty,
        Link = o["link"]?.GetValue<string>() ?? string.Empty,
        Platform = o["platform"]?.GetValue<string>() ?? string.Empty,
        ContentType = o["contentType"]?.GetValue<string>() ?? string.Empty,
        Skin = o["skin"]?.GetValue<string>() ?? string.Empty,
        Colors = o["colors"] as JsonObject,
        Animation = o["animation"] as JsonObject,
        Screenshot = o["screenshot"]?.GetValue<string>(),
        SteamId = o["steamId"]?.GetValue<string>() ?? string.Empty,
        Status = o["status"]?.GetValue<string>() ?? "affiliate",
        PointsPerHour = o["pointsPerHour"]?.GetValue<double>() ?? 0.0,
        PointsMultiplier = o["pointsMultiplier"]?.GetValue<double>() ?? 1.0,
        SkinUnlockWatchHours = o["skinUnlockWatchHours"]?.GetValue<double>() ?? 0.0,
    };

    /// <summary>Converts this row into an AffiliateEditFields pre-filled for editing (used to seed the form on Edit).</summary>
    public AffiliateEditFields ToEditFields() => new()
    {
        FileName = FileName,
        Name = Name,
        Link = Link,
        Platform = Platform,
        ContentType = ContentType,
        Skin = Skin,
        SteamId = SteamId,
        Status = Status,
        PointsPerHour = PointsPerHour,
        PointsMultiplier = PointsMultiplier,
        SkinUnlockWatchHours = SkinUnlockWatchHours,
    };
}

/// <summary>
/// One entry from GET_LIVE_MAP_POSITIONS' response.
/// Filtering (party/species/show-all) is entirely server-side — every
/// entry that arrives here is already someone MapViewModel is entitled to
/// show a dot for, so this model carries no ownership/visibility logic of
/// its own, just the raw fields needed to draw the dot and its label.
/// </summary>
public sealed class LiveMapPosition
{
    public required string SteamId { get; init; }
    public required string DisplayName { get; init; }
    // Raw UE world units — matches gateway-map.webp's own calibration
    // (see MapViewModel.WorldToScreen), NOT the Mumble-space metres used
    // elsewhere in this app for the voice-proximity link.
    public double WorldX { get; init; }
    public double WorldY { get; init; }
    public double WorldZ { get; init; }

    /// <summary>
    /// True for the requesting player's own entry. Set server-side rather
    /// than compared client-side, because this app never retains its own
    /// SteamID after authenticating — and a comparison that silently
    /// mismatched would break Follow and Trail without any visible error.
    /// </summary>
    public bool IsMine { get; init; }

    /// <summary>
    /// True when this is your own position while in admin free-cam. Only
    /// ever set on your own entry — other players' free-cam positions are
    /// never sent. Used to keep camera movement out of the walked trail.
    /// </summary>
    public bool IsFreecam { get; init; }

    /// <summary>
    /// Camera look direction projected onto the map plane, as a world-space
    /// (X, Y) vector. Only ever populated for your own entry — the server
    /// does not send another player's facing to anyone, including party
    /// members. (0, 0) when unavailable.
    /// </summary>
    public double LookX { get; init; }
    public double LookY { get; init; }

    public static LiveMapPosition FromJson(JsonObject o) => new()
    {
        SteamId = o["steamId"]?.GetValue<string>() ?? string.Empty,
        DisplayName = o["displayName"]?.GetValue<string>() ?? string.Empty,
        WorldX = o["worldX"]?.GetValue<double>() ?? 0.0,
        WorldY = o["worldY"]?.GetValue<double>() ?? 0.0,
        WorldZ = o["worldZ"]?.GetValue<double>() ?? 0.0,
        IsMine = o["mine"]?.GetValue<bool>() ?? false,
        IsFreecam = o["freecam"]?.GetValue<bool>() ?? false,
        LookX = o["lookX"]?.GetValue<double>() ?? 0.0,
        LookY = o["lookY"]?.GetValue<double>() ?? 0.0,
    };
}

/// <summary>
/// One CHAT_LINE push — server-side counterpart
/// is BuildChatLinePush() in mod_chat_hook.cpp, fired from the same call
/// site as (and gated identically to) the existing chat_log.txt write, so
/// every line shown here is guaranteed to also be on disk. Structured
/// fields rather than a pre-rendered string (unlike LOG_LINE) since the
/// server already has them broken out post-decode — DisplayLine is built
/// client-side purely for the monospace list rendering.
/// </summary>
public sealed class ChatLogEntry
{
    public required string SteamId { get; init; }
    public required string DisplayName { get; init; }
    public required string ChatMode { get; init; }
    public required string Text { get; init; }
    public bool IsAdmin { get; init; }

    /// <summary>Local receive-time stamp — the server doesn't send one (see BuildChatLinePush's remarks); this is "when the client saw it", not an authoritative server timestamp.</summary>
    public DateTime ReceivedAt { get; init; } = DateTime.Now;

    public string DisplayLine =>
        $"[{ReceivedAt:HH:mm:ss}] [{ChatMode}]{(IsAdmin ? " [ADMIN]" : "")} {DisplayName}: {Text}";

    public static ChatLogEntry FromJson(JsonObject o) => new()
    {
        SteamId = o["steamId"]?.GetValue<string>() ?? string.Empty,
        DisplayName = o["displayName"]?.GetValue<string>() ?? string.Empty,
        ChatMode = o["chatMode"]?.GetValue<string>() ?? string.Empty,
        Text = o["text"]?.GetValue<string>() ?? string.Empty,
        IsAdmin = o["isAdmin"]?.GetValue<bool>() ?? false,
    };
}

/// <summary>
/// RCON — one row from ADMIN_RCON_GET_PLAYERLIST (relayed RCON 0x40
/// GetPlayerList, cross-referenced server-side against BanRegistry so
/// <see cref="Banned"/> doesn't need a separate ADMIN_RCON_LIST_BANS
/// round-trip just to badge the row).
/// </summary>
public sealed partial class RconPlayerInfo : ObservableObject
{
    public required string SteamId { get; init; }
    public required string DisplayName { get; init; }
    public bool Banned { get; init; }

    [ObservableProperty] private bool _isBusy;

    public static RconPlayerInfo FromJson(JsonObject o) => new()
    {
        SteamId = o["steamId"]?.GetValue<string>() ?? string.Empty,
        DisplayName = o["displayName"]?.GetValue<string>() ?? string.Empty,
        Banned = o["banned"]?.GetValue<bool>() ?? false,
    };
}

/// <summary>
/// RCON — one row from ADMIN_RCON_LIST_BANS. BannedAtMs/ExpiresAtMs are
/// GetTickCount64()-scale server uptime ticks (see mod_companion_bans.cpp's
/// own remark), NOT wall-clock timestamps — ExpiresAtMs == 0 means
/// permanent, and neither field is meaningful to render as an absolute
/// date client-side. <see cref="IsPermanent"/>/<see cref="DurationLabel"/>
/// are the only derived values the view actually needs.
/// </summary>
public sealed class BanRecordInfo
{
    public required string SteamId { get; init; }
    public required string Reason { get; init; }
    public long ExpiresAtMs { get; init; }
    public required string BannedBySteamId { get; init; }

    public bool IsPermanent => ExpiresAtMs == 0;
    public string DurationLabel => IsPermanent ? "Permanent" : "Temporary";

    public static BanRecordInfo FromJson(JsonObject o) => new()
    {
        SteamId = o["steamId"]?.GetValue<string>() ?? string.Empty,
        Reason = o["reason"]?.GetValue<string>() ?? string.Empty,
        ExpiresAtMs = o["expiresAtMs"]?.GetValue<long>() ?? 0,
        BannedBySteamId = o["bannedBySteamId"]?.GetValue<string>() ?? string.Empty,
    };
}

/// <summary>
/// One known player, for the admin Points
/// Management dropdown. DisplayName may be empty (a player who's never
/// connected far enough to have one recorded server-side) — the dropdown
/// falls back to showing just the SteamID in that case.
/// </summary>
public sealed class KnownPlayerInfo
{
    public required string SteamId { get; init; }
    public string DisplayName { get; init; } = string.Empty;
    public long Points { get; init; }

    /// <summary>"SteamId | DisplayName" for the dropdown, or just the SteamId if no name is on file.</summary>
    public string Label => string.IsNullOrEmpty(DisplayName) ? SteamId : $"{SteamId} | {DisplayName}";

    public static KnownPlayerInfo FromJson(JsonObject o) => new()
    {
        SteamId = o["steamId"]?.GetValue<string>() ?? string.Empty,
        DisplayName = o["displayName"]?.GetValue<string>() ?? string.Empty,
        Points = o["points"]?.GetValue<long>() ?? 0L,
    };
}

/// <summary>
/// One row from ADMIN_LIST_RESTORABLE_DINOS — a
/// dead/stored/active dino folder an admin could pick to restore. Category
/// is "dead" | "stored" | "active", round-tripped as-is into the follow-up
/// ADMIN_GET_DINO_SNAPSHOT / ADMIN_RESTORE_DINO calls (mod_companion_server.cpp
/// treats it as an opaque selector, not something this client interprets).
/// "active" is a currently-alive player's OWN periodic snapshot folder
/// (dino_snapshots\&lt;base&gt;_active\) — same timestamped-history shape as
/// dead/stored, not a special case, just a third real value.
/// </summary>
public sealed class RestorableDinoInfo
{
    public required string BaseName { get; init; }
    public required string Category { get; init; } // "dead" | "stored" | "active"
    public long SnapshotCount { get; init; }
    public long NewestSnapshotEpochMs { get; init; }

    public string CategoryLabel => Category switch
    {
        "dead" => "Dead",
        "active" => "Active",
        _ => "Stored",
    };
    public DateTime NewestSnapshotLocal => DateTimeOffset.FromUnixTimeMilliseconds(NewestSnapshotEpochMs).LocalDateTime;
    public string Label => $"[{CategoryLabel}] {BaseName} — {NewestSnapshotLocal:g}";

    public static RestorableDinoInfo FromJson(JsonObject o) => new()
    {
        BaseName = o["baseName"]?.GetValue<string>() ?? string.Empty,
        Category = o["category"]?.GetValue<string>() ?? "dead",
        SnapshotCount = o["snapshotCount"]?.GetValue<long>() ?? 0,
        NewestSnapshotEpochMs = o["newestSnapshotEpochMs"]?.GetValue<long>() ?? 0,
    };
}

/// <summary>One entry from ADMIN_LIST_DINO_SNAPSHOTS — a single point in a dino's life the admin can restore from.</summary>
public sealed class DinoSnapshotInfo
{
    public required long TimestampMs { get; init; }
    public DateTime Local => DateTimeOffset.FromUnixTimeMilliseconds(TimestampMs).LocalDateTime;
    public string Label => Local.ToString("g");
}

/// <summary>
/// One entry from LIST_MY_DEAD_DINOS (player-facing Dead Dinos panel — NOT
/// the admin restore flow's RestorableDinoInfo above, which reads a
/// different, timestamped-history source; this is the flat "one row per
/// death" list — see mod_dino_folders.h's ListMyDeadDinos comment).
/// Server is authoritative for FavoriteCap (max 10) — this client mirrors
/// that limit only to disable the toggle early/give immediate feedback,
/// never as the actual enforcement.
/// </summary>
public sealed class DeadDinoInfo
{
    public const int MaxFavorites = 10; // mirrors mod_dino_folders.h's kMaxFavoriteDeadDinos — server is authoritative

    public required string BaseName { get; init; }
    public required string Species { get; init; }
    public string CustomName { get; set; } = string.Empty;
    public bool Favorited { get; set; }
    public long DiedAtEpochMs { get; init; }

    /// <summary>
    /// The server's own attribution sentence for this death —
    /// e.g. "Killed by Alice (Giganotosaurus)", "Killed by a wild
    /// Deinosuchus", or "Unknown cause". Composed server-side
    /// (mod_killfeed.cpp's FormatHowDied) rather than assembled here from
    /// killer/species fields, so this row and the full detail page's "How
    /// You Died" can never word the same death differently.
    /// Empty for dinos that died before the feature existed — the row
    /// simply omits the line rather than showing "Unknown cause", since
    /// nothing was ever looked for in those cases.
    /// </summary>
    public string HowDied { get; init; } = string.Empty;

    public DateTime DiedAtLocal => DateTimeOffset.FromUnixTimeMilliseconds(DiedAtEpochMs).LocalDateTime;
    /// <summary>What the panel shows as the row's name — the custom name if the player set one, otherwise the raw BaseName.</summary>
    public string DisplayName => string.IsNullOrEmpty(CustomName) ? BaseName : CustomName;

    public static DeadDinoInfo FromJson(JsonObject o) => new()
    {
        BaseName = o["baseName"]?.GetValue<string>() ?? string.Empty,
        Species = o["species"]?.GetValue<string>() ?? string.Empty,
        CustomName = o["customName"]?.GetValue<string>() ?? string.Empty,
        Favorited = o["favorited"]?.GetValue<bool>() ?? false,
        DiedAtEpochMs = o["diedAtEpochMs"]?.GetValue<long>() ?? 0,
        HowDied = o["howDied"]?.GetValue<string>() ?? string.Empty,
    };
}

/// <summary>
/// One entry from the player's own points ledger
/// (GET_MY_POINTS_HISTORY), newest first.
///
/// The server has appended these to points_ledger.ndjson since the point
/// system shipped and nothing ever read them, so a balance has never been
/// explainable — this is what makes "where did my points go" answerable.
/// </summary>
public sealed class PointsLedgerEntry
{
    /// <summary>ISO-8601 UTC exactly as the server wrote it.</summary>
    public string Timestamp { get; init; } = string.Empty;

    /// <summary>What caused the change — "playtime", "shop", "admin", and so on.</summary>
    public string Source { get; init; } = string.Empty;

    /// <summary>Signed change. Negative for a spend.</summary>
    public long Delta { get; init; }

    /// <summary>Balance AFTER this change, so a row is self-contained.</summary>
    public long Balance { get; init; }

    public string Reason { get; init; } = string.Empty;

    /// <summary>Parsed local time, or null when the timestamp is unreadable — the row still renders, it just shows the raw string.</summary>
    public DateTime? AtLocal => DateTime.TryParse(Timestamp,
        System.Globalization.CultureInfo.InvariantCulture,
        System.Globalization.DateTimeStyles.AdjustToUniversal | System.Globalization.DateTimeStyles.AssumeUniversal,
        out var t) ? t.ToLocalTime() : null;

    public string WhenLabel => AtLocal is { } t ? t.ToString("g") : Timestamp;

    /// <summary>"+250" / "-80" — the sign is the whole point of the row, so it's explicit.</summary>
    public string DeltaLabel => Delta >= 0 ? $"+{Delta}" : Delta.ToString();

    public bool IsGain => Delta >= 0;

    /// <summary>Falls back to the source when no reason was recorded, so a row is never blank.</summary>
    public string ReasonLabel => string.IsNullOrWhiteSpace(Reason) ? Source : Reason;

    public static PointsLedgerEntry FromJson(JsonObject o) => new()
    {
        Timestamp = o["ts"]?.GetValue<string>() ?? string.Empty,
        Source = o["source"]?.GetValue<string>() ?? string.Empty,
        Delta = o["delta"]?.GetValue<long>() ?? 0,
        Balance = o["balance"]?.GetValue<long>() ?? 0,
        Reason = o["reason"]?.GetValue<string>() ?? string.Empty,
    };
}

/// <summary>
/// One row from ADMIN_QUERY_KILLFEED — the admin griefer
/// lookup. Reads the server-wide reports\killfeed.ndjson, which is a
/// different source from anything the player-facing Dead Dinos panel
/// touches: that panel answers "how did MY dino die", this answers "what
/// has this steam id been doing to other people".
///
/// Unattributed deaths ARE included (Attributed == false). They are not
/// noise — an admin judging whether a kill pattern is unusual needs to
/// see how often that player's victims died with nobody credited too.
/// </summary>
public sealed class KillfeedEntry
{
    public long AtEpochMs { get; init; }
    public DateTime AtLocal => DateTimeOffset.FromUnixTimeMilliseconds(AtEpochMs).LocalDateTime;

    public string VictimSteamId { get; init; } = string.Empty;
    public string VictimName { get; init; } = string.Empty;
    public string VictimSpecies { get; init; } = string.Empty;
    /// <summary>dino_snapshots base name, so an admin can find this exact dino under the player's dead_dinos folder in the Dino Restore panel.</summary>
    public string VictimBaseName { get; init; } = string.Empty;

    public bool Attributed { get; init; }
    public string KillerSteamId { get; init; } = string.Empty;
    public string KillerName { get; init; } = string.Empty;
    public string KillerSpecies { get; init; } = string.Empty;
    public bool KillerIsPlayer { get; init; }

    /// <summary>The server's own sentence — see DeadDinoInfo.HowDied for why this isn't rebuilt client-side.</summary>
    public string HowDied { get; init; } = string.Empty;

    /// <summary>Row label for the victim — falls back to the steam id so a row is never blank.</summary>
    public string VictimLabel => string.IsNullOrEmpty(VictimName) ? VictimSteamId : VictimName;

    /// <summary>Row label for the killer. "—" when nobody was credited, which reads better in a table than an empty cell.</summary>
    public string KillerLabel => !Attributed
        ? "\u2014"
        : (string.IsNullOrEmpty(KillerName) ? KillerSteamId : KillerName);

    /// <summary>Distinguishes an AI kill from a player kill in the table without needing a second column for it.</summary>
    public string KillerKindLabel => !Attributed ? "unattributed" : (KillerIsPlayer ? "player" : "AI");

    public static KillfeedEntry FromJson(JsonObject o) => new()
    {
        AtEpochMs = o["atEpochMs"]?.GetValue<long>() ?? 0,
        VictimSteamId = o["victimSteamId"]?.GetValue<string>() ?? string.Empty,
        VictimName = o["victimName"]?.GetValue<string>() ?? string.Empty,
        VictimSpecies = o["victimSpecies"]?.GetValue<string>() ?? string.Empty,
        VictimBaseName = o["victimBaseName"]?.GetValue<string>() ?? string.Empty,
        Attributed = o["attributed"]?.GetValue<bool>() ?? false,
        KillerSteamId = o["killerSteamId"]?.GetValue<string>() ?? string.Empty,
        KillerName = o["killerName"]?.GetValue<string>() ?? string.Empty,
        KillerSpecies = o["killerSpecies"]?.GetValue<string>() ?? string.Empty,
        KillerIsPlayer = o["killerIsPlayer"]?.GetValue<bool>() ?? false,
        HowDied = o["howDied"]?.GetValue<string>() ?? string.Empty,
    };
}

/// <summary>
/// One entry from LIST_MY_STORED_DINOS (player-facing Dino Storage panel).
/// Reads the flat stored_dinos\&lt;baseName&gt;.json summary — same "one
/// canonical snapshot, not snapshot-browsing" simplicity as DeadDinoInfo —
/// see mod_dino_folders.h's ListMyStoredDinos comment. No rename/favorite
/// here — not requested for stored dinos, unlike dead ones.
/// </summary>
public sealed class StoredDinoInfo
{
    public required string BaseName { get; init; }
    public required string Species { get; init; }
    public string CustomName { get; set; } = string.Empty;
    public long StoredAtEpochMs { get; init; }

    /// <summary>
    /// This dino was placed in storage by an admin, not stored by the
    /// player. The server has always sent this (LIST_MY_STORED_DINOS'
    /// adminGift) and the client has always ignored it.
    ///
    /// It does NOT consume a storage slot: the server's usedSlots comes
    /// from CountStoredAgainstCap, which excludes gifts, so a player
    /// holding one gift and two of their own reads "2 of N" and can still
    /// store an N-th. That is worth saying on the row — otherwise the list
    /// shows three dinos against a count of two and looks like a bug.
    /// </summary>
    public bool AdminGift { get; init; }

    public DateTime StoredAtLocal => DateTimeOffset.FromUnixTimeMilliseconds(StoredAtEpochMs).LocalDateTime;
    /// <summary>What the panel shows as the row's name — the custom name if the player set one, otherwise the raw BaseName. Same convention as DeadDinoInfo.DisplayName.</summary>
    public string DisplayName => string.IsNullOrEmpty(CustomName) ? BaseName : CustomName;

    public static StoredDinoInfo FromJson(JsonObject o) => new()
    {
        BaseName = o["baseName"]?.GetValue<string>() ?? string.Empty,
        Species = o["species"]?.GetValue<string>() ?? string.Empty,
        CustomName = o["customName"]?.GetValue<string>() ?? string.Empty,
        StoredAtEpochMs = o["storedAtEpochMs"]?.GetValue<long>() ?? 0,
        AdminGift = o["adminGift"]?.GetValue<bool>() ?? false,
    };
}


