using System.Collections.Generic;      // List<GrantablePresetViewModel>
using System.Collections.ObjectModel;
using System.Linq;
using System.Text.Json.Nodes;          // JsonArray/JsonObject in the preset load
using System.Threading.Tasks;
using Avalonia.Threading;              // marshalling the preset list
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// the one "spend/grant points" admin control that exists
/// ahead of any real Point Shop or Shop Editor. Wires up
/// ADMIN_ADJUST_POINTS (mod_companion_server.cpp), which was already
/// fully built server-side, with a client-side stub
/// (ConnectionService.AdminAdjustPointsAsync) that already existed too.
///
/// Target is a real dropdown now (ADMIN_LIST_PLAYERS,
/// PlayerStore::ListAllKnownPlayers — every player who's ever connected,
/// not just currently-online ones), showing "SteamId | DisplayName" and
/// their current point balance on selection — this replaced an earlier
/// revision of this panel that used a free-text SteamID field because no
/// player-enumeration command existed yet at the time.
///
/// TargetMode adds a SECOND way to pick
/// who every action below acts on — "Many" resolves a selector (everyone
/// online, everyone ever seen, or a pasted list) into a previewed group,
/// same server-side ADMIN_MASS_GRANT_PREVIEW/COMMIT as the single-player
/// path's ADMIN_GRANT/ADMIN_ADJUST_POINTS. Deliberately the SAME six
/// actions/buttons rather than a second page or a duplicate set — one
/// button that already means "grant this preset" just resolves its target
/// differently depending on the mode toggle above it. A separate
/// "Mass Grant/Revoke" page existed for one pass and got folded back in
/// here: two pages for "give a player something they didn't pay for" was
/// exactly the mistake already called out once, for
/// the same reason, when points and skin/slot grants merged onto this one
/// page instead of staying split.
///
/// AdminOnly = true — standalone sidebar entry under "Admin", same
/// precedent as AdminContentCreatorsViewModel/PluginLogStreamViewModel.
/// </summary>
public sealed partial class AdminPlayerManagementViewModel : PanelViewModelBase
{
    // this panel IS Admin Overrides now. The points
    // half was already built here; the grants join it rather than living in
    // a second page, since "give a player something they didn't pay for" is
    // one job whether the something is points or a skin.
    //
    // Not renamed as a type: AdminPlayerManagementViewModel is referenced
    // by name in MainWindowViewModel and by the ViewLocator's
    // ViewModel->View convention, and a rename buys nothing the Title
    // doesn't already give.
    public override string Title => "Admin Overrides";
    public override string IconKey => "ShieldAccountOutline";
    public override bool AdminOnly => true;

    private readonly ConnectionService _connection;

    public ObservableCollection<KnownPlayerInfo> Players { get; } = new();

    [ObservableProperty] private bool _isLoadingPlayers;
    [ObservableProperty] private string? _loadErrorText;
    public bool HasLoadError => !string.IsNullOrEmpty(LoadErrorText);
    partial void OnLoadErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasLoadError));

    [ObservableProperty] private KnownPlayerInfo? _selectedPlayer;
    partial void OnSelectedPlayerChanged(KnownPlayerInfo? value) => NotifyGrantCommands();

    // ── Target mode: one player, or many ────────────────────────────────
    //
    // "single" uses SelectedPlayer above, same as
    // always. "many" resolves Selector into PreviewRows (below) and every
    // action targets that whole group instead. One CanX()/target
    // resolution branch per action rather than two full sets of
    // commands — see ResolveTargetIds().

    [ObservableProperty] private string _targetMode = "single";
    public bool IsManyMode => TargetMode == "many";
    public IReadOnlyList<string> TargetModeOptions { get; } = new[] { "single", "many" };
    partial void OnTargetModeChanged(string value)
    {
        OnPropertyChanged(nameof(IsManyMode));
        NotifyGrantCommands();
        AdjustCommand.NotifyCanExecuteChanged();
    }

    /// <summary>"all", "online", or "filtered" — matches the server's own selector values verbatim.</summary>
    [ObservableProperty] private string _selector = "online";

    /// <summary>
    /// Raw protocol values, not friendly labels — bound directly via
    /// ItemsSource/SelectedItem the same way this panel's own
    /// GrantablePresets/Players pickers work, since a friendlier
    /// per-item label would need SelectedValue/SelectedValueBinding,
    /// which nothing in this app uses yet.
    /// </summary>
    public IReadOnlyList<string> SelectorOptions { get; } = new[] { "online", "all", "filtered" };

    public bool IsFilteredSelector => Selector == "filtered";
    partial void OnSelectorChanged(string value) => OnPropertyChanged(nameof(IsFilteredSelector));

    /// <summary>
    /// Free-form paste box for "filtered" — one steamId per line, or
    /// comma-separated, or both mixed. This IS the filter (: "the
    /// panel offers the selector rather than the design picking one") —
    /// no query-builder, just an explicit list the admin already has from
    /// wherever they got it.
    /// </summary>
    [ObservableProperty] private string _filteredIdsText = string.Empty;

    private List<string> ParseFilteredIds() =>
        FilteredIdsText
            .Split(new[] { '\r', '\n', ',' }, System.StringSplitOptions.RemoveEmptyEntries | System.StringSplitOptions.TrimEntries)
            .Where(s => s.Length > 0)
            .Distinct()
            .ToList();

    public ObservableCollection<MassGrantPreviewRow> PreviewRows { get; } = new();
    public bool HasPreviewed { get; private set; }
    [ObservableProperty] private bool _isPreviewBusy;

    [RelayCommand]
    private async Task PreviewAsync()
    {
        if (Selector == "filtered" && ParseFilteredIds().Count == 0)
        {
            ErrorText = "Paste at least one steamId first.";
            return;
        }

        IsPreviewBusy = true;
        ErrorText = null;
        try
        {
            var ids = Selector == "filtered" ? ParseFilteredIds() : null;
            // NOT .ConfigureAwait(false) — the deleted
            // standalone AdminMassGrantViewModel this was merged from
            // crashed the app doing exactly that on its own commit path
            // (IsCommitBusy set in a finally after a ConfigureAwait(false)
            // await, resuming on a thread-pool thread, then
            // NotifyCanExecuteChanged touching a Button off the UI
            // thread — Avalonia's Button.CanExecuteChanged calls
            // VerifyAccess() and throws). ConnectionService.SendAsync uses
            // ConfigureAwait(false) pervasively internally, but that's
            // fine and does NOT itself force this method's own
            // continuation off the UI thread — what matters is whether
            // THIS await captures the UI SynchronizationContext, which it
            // only does without its own .ConfigureAwait(false). Every
            // other await in this class (RunGrantAsync, RunMassGrantAsync,
            // AdjustAsync) already omits it for the same reason — this one
            // slipped through from the merge.
            var resp = await _connection.AdminMassGrantPreviewAsync(Selector, ids);

            Dispatcher.UIThread.Post(() =>
            {
                if (!resp.Ok)
                {
                    ErrorText = resp.Error switch
                    {
                        "NOT_ADMIN"    => "Server does not currently consider this session an admin.",
                        "BAD_SELECTOR" => "Unrecognised selector — this shouldn't happen; report it.",
                        _              => "Couldn't resolve that selection.",
                    };
                    return;
                }

                PreviewRows.Clear();
                if (resp.Data?["players"] is JsonArray players)
                {
                    foreach (var node in players)
                    {
                        if (node is not JsonObject o) continue;
                        var steamId = o["steamId"]?.GetValue<string>() ?? string.Empty;
                        var name = o["displayName"]?.GetValue<string>() ?? string.Empty;
                        PreviewRows.Add(new MassGrantPreviewRow(steamId, string.IsNullOrWhiteSpace(name) ? steamId : name));
                    }
                }

                HasPreviewed = true;
                OnPropertyChanged(nameof(HasPreviewed));
                NotifyGrantCommands();
                AdjustCommand.NotifyCanExecuteChanged();
                LastResultText = PreviewRows.Count == 0
                    ? "That selection matches nobody — nothing would happen if you applied an action below."
                    : $"{PreviewRows.Count} player(s) matched. Review the list, then use any action below.";
            });
        }
        finally
        {
            IsPreviewBusy = false;
        }
    }

    /// <summary>
    /// SelectedPlayer's SteamId for "single", or the previewed group for
    /// "many" — the one thing every action method below needs to resolve
    /// before it can do anything, so it lives in one place rather than an
    /// if/else copied into each of them.
    /// </summary>
    private IReadOnlyList<string>? ResolveTargetIds()
    {
        if (!IsManyMode)
            return SelectedPlayer is null ? null : new[] { SelectedPlayer.SteamId };
        return HasPreviewed && PreviewRows.Count > 0 ? PreviewRows.Select(r => r.SteamId).ToList() : null;
    }

    /// <summary>
    /// Clears the preview after a successful "many" commit — forces a
    /// fresh Preview before the next one, same reasoning as
    /// ADMIN_MASS_GRANT_COMMIT's own server-side comment: a stale preview
    /// must never be silently reusable once players may have connected or
    /// disconnected since it was taken.
    /// </summary>
    private void ClearPreviewAfterCommit()
    {
        if (!IsManyMode) return;
        PreviewRows.Clear();
        HasPreviewed = false;
        OnPropertyChanged(nameof(HasPreviewed));
        NotifyGrantCommands();
        AdjustCommand.NotifyCanExecuteChanged();
    }

    /// <summary>
    /// Re-evaluates every CanGrant-gated command in one place.
    ///
    /// This list used to be written out inline in
    /// OnSelectedPlayerChanged, which meant adding a command silently gave
    /// it a CanExecute that was evaluated once at construction — with no
    /// player selected, so false — and never again. The creator-skin grant
    /// button shipped permanently greyed out for exactly that reason.
    /// Every command that uses CanGrant belongs in here, and nowhere else.
    /// </summary>
    private void NotifyGrantCommands()
    {
        AdjustCommand.NotifyCanExecuteChanged();
        GrantPresetCommand.NotifyCanExecuteChanged();
        GrantCreatorSkinCommand.NotifyCanExecuteChanged();
        GrantCustomUnlockCommand.NotifyCanExecuteChanged();
        GrantCustomSlotCommand.NotifyCanExecuteChanged();
        GrantStorageSlotCommand.NotifyCanExecuteChanged();
    }

    [ObservableProperty] private long _delta;
    [ObservableProperty] private string _reason = string.Empty;

    [ObservableProperty] private bool _isSubmitting;

    // Nothing notified on this before, so CanGrant's !IsSubmitting
    // half never actually did anything — the buttons stayed clickable
    // through a submit and could be double-fired. Now the guard works.
    partial void OnIsSubmittingChanged(bool value) => NotifyGrantCommands();

    [ObservableProperty] private string? _errorText;
    public bool HasError => !string.IsNullOrEmpty(ErrorText);
    partial void OnErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasError));

    // Set after a successful adjustment — the server's own returned
    // newBalance, not a locally-guessed one, so this can never drift from
    // what actually landed (e.g. if a concurrent grant from another
    // source changed the target's balance between request and response).
    [ObservableProperty] private string? _lastResultText;

    public AdminPlayerManagementViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;
        // As specified: this panel's six
        // actions each hide independently based on their OWN related
        // feature ("no points means no point overrides, etc.") rather
        // than the whole panel hiding as one unit — see the six
        // IsXVisible properties below and their own comments.
        _connection.FeaturesChanged += OnFeaturesChanged;
    }

    private void OnFeaturesChanged()
    {
        OnPropertyChanged(nameof(IsAdjustPointsVisible));
        OnPropertyChanged(nameof(IsGrantCreatorSkinVisible));
        OnPropertyChanged(nameof(IsGrantPresetVisible));
        OnPropertyChanged(nameof(IsGrantCustomUnlockVisible));
        OnPropertyChanged(nameof(IsGrantCustomSlotVisible));
        OnPropertyChanged(nameof(IsGrantStorageSlotVisible));
    }

    private bool FeatureOn(string name) => !_connection.Features.TryGetValue(name, out var v) || v; // fail open, same as PanelViewModelBase.ApplyFeatureState

    /// <summary>Points adjustment section — hidden when Points is off.</summary>
    public bool IsAdjustPointsVisible => FeatureOn("Points");
    /// <summary>Grant-a-creator-skin section — needs BOTH ContentCreators and Skins.</summary>
    public bool IsGrantCreatorSkinVisible => FeatureOn("ContentCreators") && FeatureOn("Skins");
    /// <summary>Grant-a-skin-preset section — hidden when Skins is off.</summary>
    public bool IsGrantPresetVisible => FeatureOn("Skins");
    /// <summary>Grant-custom-skin-unlock section — hidden when Skins is off.</summary>
    public bool IsGrantCustomUnlockVisible => FeatureOn("Skins");
    /// <summary>Grant-custom-skin-slot section — hidden when Skins is off.</summary>
    public bool IsGrantCustomSlotVisible => FeatureOn("Skins");
    /// <summary>Grant-storage-slot section — hidden when DinoStorage is off.</summary>
    public bool IsGrantStorageSlotVisible => FeatureOn("DinoStorage");

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state == ConnectionState.Authenticated)
        {
            _ = RefreshPlayersAsync();
            // Same trigger as the player list: both are pick-lists this
            // panel can't work without, and both come from the server.
            _ = LoadGrantablePresetsAsync();
            _ = LoadGrantableCreatorSkinsAsync();
        }
    }

    [RelayCommand]
    private async Task RefreshPlayersAsync()
    {
        IsLoadingPlayers = true;
        LoadErrorText = null;
        try
        {
            var resp = await _connection.AdminListPlayersAsync();
            if (!resp.Ok || resp.Data is null)
            {
                LoadErrorText = resp.Error == "NOT_ADMIN"
                    ? "Server does not currently consider this session an admin."
                    : "Could not load the player list.";
                return;
            }

            var arr = resp.Data["players"]?.AsArray();
            var fetched = new List<KnownPlayerInfo>();
            if (arr is not null)
            {
                foreach (var node in arr)
                {
                    if (node is System.Text.Json.Nodes.JsonObject obj)
                        fetched.Add(KnownPlayerInfo.FromJson(obj));
                }
            }

            var previouslySelectedSteamId = SelectedPlayer?.SteamId;

            Players.Clear();
            foreach (var p in fetched.OrderBy(p => p.DisplayName.Length == 0)
                                      .ThenBy(p => p.DisplayName, StringComparer.OrdinalIgnoreCase))
                Players.Add(p);

            // Re-select the same player by SteamId if they're still in the
            // refreshed list — Points may have changed (e.g. from the
            // adjustment that just triggered this refresh), so the
            // dropdown's shown balance stays current rather than pointing
            // at a now-stale KnownPlayerInfo instance.
            if (previouslySelectedSteamId is not null)
                SelectedPlayer = Players.FirstOrDefault(p => p.SteamId == previouslySelectedSteamId);
        }
        catch
        {
            LoadErrorText = "Connection dropped while loading the player list.";
        }
        finally
        {
            IsLoadingPlayers = false;
        }
    }

    [RelayCommand(CanExecute = nameof(CanAdjust))]
    private async Task AdjustAsync()
    {
        var ids = ResolveTargetIds();
        if (ids is null)
        {
            ErrorText = IsManyMode ? "Preview a group first." : "Select a player first.";
            return;
        }
        if (Delta == 0)
        {
            ErrorText = "Enter a non-zero amount — positive to grant, negative to deduct.";
            return;
        }

        IsSubmitting = true;
        ErrorText = null;
        LastResultText = null;
        try
        {
            if (IsManyMode)
            {
                var resp = await _connection.AdminMassGrantCommitAsync(ids, "points", delta: Delta, reason: Reason.Trim());
                if (!resp.Ok)
                {
                    ErrorText = resp.Error switch
                    {
                        "NOT_ADMIN"        => "Server does not currently consider this session an admin.",
                        "FEATURE_DISABLED" => "Points are currently disabled on this server.",
                        _                  => $"Adjustment failed ({resp.Error ?? "unknown error"}).",
                    };
                    return;
                }
                var succeeded = resp.Data?["succeeded"]?.GetValue<long>() ?? 0;
                var sign = Delta > 0 ? "+" : "";
                LastResultText = $"{sign}{Delta} applied to {succeeded} player(s).";
                Delta = 0;
                Reason = string.Empty;
                ClearPreviewAfterCommit();
                return;
            }

            var target = SelectedPlayer!.SteamId;
            var single = await _connection.AdminAdjustPointsAsync(target, Delta, Reason.Trim());
            if (!single.Ok || single.Data is null)
            {
                ErrorText = single.Error switch
                {
                    "NOT_ADMIN" => "Server does not currently consider this session an admin.",
                    "BAD_TARGET" => "That doesn't look like a valid SteamID64.",
                    _ => $"Adjustment failed ({single.Error ?? "unknown error"}).",
                };
                return;
            }

            var newBalance = single.Data["newBalance"]?.GetValue<long>() ?? 0;
            var signSingle = Delta > 0 ? "+" : ""; // Delta is already negative for a deduct, no second minus needed
            LastResultText = $"{signSingle}{Delta} applied to {SelectedPlayer.Label} — new balance: {newBalance}";

            // Clear the amount/reason so a repeat click can't accidentally
            // resubmit the same adjustment twice — selected player is left
            // as-is, since adjusting the same player again is a common
            // next action (e.g. correcting an amount).
            Delta = 0;
            Reason = string.Empty;

            // Refresh the whole list rather than just patching
            // SelectedPlayer.Points locally — KnownPlayerInfo's properties
            // are init-only (immutable once constructed), and a full
            // refresh is cheap and also picks up anyone newly added to the
            // roster since the panel was opened.
            await RefreshPlayersAsync();
        }
        catch
        {
            ErrorText = "Connection dropped while submitting.";
        }
        finally
        {
            IsSubmitting = false;
        }
    }

    private bool CanAdjust() => !IsSubmitting && ResolveTargetIds() is not null;

    // ── Grants and revokes ──────────────────────────────────────────────
    //
    // Grant and revoke are the same four actions with a direction, so they
    // share one method each and a Revoke toggle rather than eight commands.
    // Eight buttons that differ only in a verb is how you end up clicking
    // the wrong one.

    /// <summary>
    /// Presets to choose from, filled by LIST_SKIN_PRESETS.
    ///
    /// This was a free-text file name. An admin had to know the exact
    /// on-disk name, get its extension right, and had no feedback when they
    /// didn't — the server just answered PRESET_NOT_FOUND. The list is
    /// already available from the same command the Shop Editor uses.
    /// </summary>
    public ObservableCollection<GrantablePresetViewModel> GrantablePresets { get; } = new();

    /// <summary>
    /// Content creators whose skin can actually be handed out. Populated
    /// from LIST_AFFILIATES and filtered on SkinHasColors — a creator with
    /// no named preset and no palette of their own has nothing to grant,
    /// and the server would reject it with CREATOR_HAS_NO_SKIN anyway.
    ///
    /// A separate list from GrantablePresets because they are separate
    /// things: a creator skin lives in the affiliate's ini, not the preset
    /// registry, and the server resolves it to a preset at grant time.
    /// </summary>
    public ObservableCollection<AffiliateInfo> GrantableCreatorSkins { get; } = new();

    [ObservableProperty] private AffiliateInfo? _selectedCreatorSkin;

    public string CreatorSkinActionLabel => RevokeMode ? "Revoke creator skin" : "Grant creator skin";

    [ObservableProperty] private GrantablePresetViewModel? _selectedGrantPreset;

    /// <summary>
    /// When on, every action below takes instead of gives.
    ///
    /// One toggle rather than paired buttons because the four actions are
    /// otherwise identical, and because a revoke sitting next to a grant is
    /// easy to hit by accident — this way taking something away is a
    /// deliberate mode you have to enter.
    /// </summary>
    [ObservableProperty] private bool _revokeMode;

    public string GrantSectionTitle => RevokeMode ? "Revoke" : "Grant (free)";
    public string PresetActionLabel => RevokeMode ? "Revoke preset" : "Grant preset";
    // CreatorSkinActionLabel lives with GrantableCreatorSkins above.
    public string CustomUnlockLabel => RevokeMode ? "Revoke custom skins" : "Unlock custom skins";
    public string CustomSlotLabel => RevokeMode ? "Remove custom-skin slot" : "Add custom-skin slot";
    public string StorageSlotLabel => RevokeMode ? "Remove storage slot" : "Add dino storage slot";

    partial void OnRevokeModeChanged(bool value)
    {
        OnPropertyChanged(nameof(GrantSectionTitle));
        OnPropertyChanged(nameof(PresetActionLabel));
        OnPropertyChanged(nameof(CustomUnlockLabel));
        OnPropertyChanged(nameof(CustomSlotLabel));
        OnPropertyChanged(nameof(StorageSlotLabel));
        OnPropertyChanged(nameof(CreatorSkinActionLabel));
    }

    private async Task LoadGrantablePresetsAsync()
    {
        try
        {
            var resp = await _connection.AdminListSkinPresetsAsync();
            if (!resp.Ok || resp.Data?["presets"] is not JsonArray arr) return;

            var rows = new List<GrantablePresetViewModel>();
            foreach (var node in arr)
            {
                if (node is not JsonObject o) continue;
                var id = o["id"]?.GetValue<string>() ?? string.Empty;
                if (id.Length == 0) continue;
                rows.Add(new GrantablePresetViewModel(
                    id,
                    o["name"]?.GetValue<string>() ?? id,
                    o["legacy"]?.GetValue<bool>() ?? false));
            }

            Dispatcher.UIThread.Post(() =>
            {
                GrantablePresets.Clear();
                foreach (var r in rows) GrantablePresets.Add(r);
                SelectedGrantPreset ??= GrantablePresets.FirstOrDefault();
            });
        }
        catch (System.Exception ex)
        {
            AppLogger.Warn("[AdminOverrides] Loading grantable presets failed", ex);
        }
    }

    private async Task LoadGrantableCreatorSkinsAsync()
    {
        try
        {
            var resp = await _connection.ListAffiliatesAsync();
            if (!resp.Ok || resp.Data?["affiliates"] is not JsonArray arr) return;

            var rows = new List<AffiliateInfo>();
            foreach (var node in arr)
            {
                if (node is not JsonObject o) continue;
                var info = AffiliateInfo.FromJson(o);
                if (info.SkinHasColors) rows.Add(info);
            }

            Dispatcher.UIThread.Post(() =>
            {
                GrantableCreatorSkins.Clear();
                foreach (var r in rows) GrantableCreatorSkins.Add(r);
                SelectedCreatorSkin ??= GrantableCreatorSkins.FirstOrDefault();
            });
        }
        catch (System.Exception ex)
        {
            AppLogger.Warn("[AdminOverrides] Could not load grantable creator skins", ex);
        }
    }

    [RelayCommand(CanExecute = nameof(CanGrantCreatorSkin))]
    private async Task GrantCreatorSkinAsync()
    {
        if (SelectedPlayer is null || SelectedCreatorSkin is null) return;
        var creator = SelectedCreatorSkin;
        await RunGrantAsync(
            // FileName rather than Name: the server matches either, but the
            // file name is the one thing a creator can't change out from
            // under a saved selection.
            () => _connection.AdminGrantCreatorSkinAsync(SelectedPlayer.SteamId, creator.FileName, RevokeMode),
            RevokeMode
                ? $"Took {creator.Name}'s skin from {SelectedPlayer.Label}."
                : $"Granted {creator.Name}'s skin to {SelectedPlayer.Label}.");
    }

    // Single-player only — mass creator-skin grants
    // were never built server-side (ADMIN_MASS_GRANT_COMMIT's `what` set
    // is points/preset/customUnlock/customSlot/storageSlot, not a
    // creator-skin resolution step), so this stays disabled in "many"
    // mode rather than silently doing nothing per target.
    private bool CanGrantCreatorSkin() =>
        !IsSubmitting && !IsManyMode && SelectedPlayer is not null && SelectedCreatorSkin is not null;

    [RelayCommand(CanExecute = nameof(CanGrant))]
    private async Task GrantPresetAsync()
    {
        if (SelectedGrantPreset is null) { ErrorText = "Select a preset first."; return; }
        var preset = SelectedGrantPreset;

        if (IsManyMode)
        {
            var ids = ResolveTargetIds();
            if (ids is null) return;
            await RunMassGrantAsync(ids, "preset", preset.Id, count => RevokeMode
                ? $"Took {preset.Name} from {count} player(s)."
                : $"Granted {preset.Name} to {count} player(s).");
            return;
        }

        if (SelectedPlayer is null) return;
        await RunGrantAsync(
            () => _connection.AdminGrantPresetAsync(SelectedPlayer.SteamId, preset.Id, RevokeMode),
            RevokeMode
                ? $"Took {preset.Name} from {SelectedPlayer.Label}."
                : $"Granted {preset.Name} to {SelectedPlayer.Label}.");
    }

    [RelayCommand(CanExecute = nameof(CanGrant))]
    private async Task GrantCustomUnlockAsync()
    {
        if (IsManyMode)
        {
            var ids = ResolveTargetIds();
            if (ids is null) return;
            await RunMassGrantAsync(ids, "customUnlock", null, count => RevokeMode
                ? $"Locked custom skins for {count} player(s) — their saved skins are kept."
                : $"Unlocked custom skins for {count} player(s).");
            return;
        }

        if (SelectedPlayer is null) return;
        await RunGrantAsync(
            () => _connection.AdminGrantCustomUnlockAsync(SelectedPlayer.SteamId, RevokeMode),
            RevokeMode
                ? $"Locked custom skins for {SelectedPlayer.Label} — their saved skins are kept."
                : $"Unlocked custom skins for {SelectedPlayer.Label}.");
    }

    [RelayCommand(CanExecute = nameof(CanGrant))]
    private async Task GrantCustomSlotAsync()
    {
        if (IsManyMode)
        {
            var ids = ResolveTargetIds();
            if (ids is null) return;
            await RunMassGrantAsync(ids, "customSlot", null, count => RevokeMode
                ? $"Removed a custom-skin slot from {count} player(s)."
                : $"Gave {count} player(s) an extra custom-skin slot.");
            return;
        }

        if (SelectedPlayer is null) return;
        await RunGrantAsync(
            () => _connection.AdminGrantCustomSlotAsync(SelectedPlayer.SteamId, RevokeMode),
            RevokeMode
                ? $"Removed a custom-skin slot from {SelectedPlayer.Label}."
                : $"Gave {SelectedPlayer.Label} an extra custom-skin slot.");
    }

    [RelayCommand(CanExecute = nameof(CanGrant))]
    private async Task GrantStorageSlotAsync()
    {
        if (IsManyMode)
        {
            var ids = ResolveTargetIds();
            if (ids is null) return;
            await RunMassGrantAsync(ids, "storageSlot", null, count => RevokeMode
                ? $"Removed a dino storage slot from {count} player(s)."
                : $"Gave {count} player(s) an extra dino storage slot.");
            return;
        }

        if (SelectedPlayer is null) return;
        await RunGrantAsync(
            () => _connection.AdminGrantStorageSlotAsync(SelectedPlayer.SteamId, RevokeMode),
            RevokeMode
                ? $"Removed a dino storage slot from {SelectedPlayer.Label}."
                : $"Gave {SelectedPlayer.Label} an extra dino storage slot.");
    }

    private bool CanGrant() => !IsSubmitting && ResolveTargetIds() is not null;

    /// <summary>
    /// The "many" counterpart to RunGrantAsync below — same error-code
    /// handling shape, but reports a succeeded/failed COUNT rather than
    /// one success/failure, and clears the preview afterward (see
    /// ClearPreviewAfterCommit's own comment: a stale preview must never
    /// be silently reusable for a second commit).
    /// </summary>
    private async Task RunMassGrantAsync(IReadOnlyList<string> ids, string what, string? presetId,
        System.Func<long, string> successText)
    {
        IsSubmitting = true;
        try
        {
            var resp = await _connection.AdminMassGrantCommitAsync(ids, what, RevokeMode, presetId);
            if (!resp.Ok)
            {
                LastResultText = resp.Error switch
                {
                    "NOT_ADMIN"        => "Server does not currently consider this session an admin.",
                    "NO_TARGETS"       => "Nothing to apply to — preview again.",
                    "FEATURE_DISABLED" => "That feature is currently disabled on this server.",
                    _                  => RevokeMode ? "The revoke failed on the server." : "The grant failed on the server.",
                };
                return;
            }

            var succeeded = resp.Data?["succeeded"]?.GetValue<long>() ?? 0;
            var failed = resp.Data?["failed"]?.GetValue<long>() ?? 0;
            LastResultText = failed == 0
                ? successText(succeeded)
                : $"{successText(succeeded)} {failed} failed (nothing to revoke, or a bad preset id — check and retry those individually in Single mode).";
            ClearPreviewAfterCommit();
        }
        catch (System.Exception ex)
        {
            AppLogger.Warn("[AdminOverrides] Mass grant/revoke failed", ex);
            LastResultText = "Something went wrong — check the log.";
        }
        finally { IsSubmitting = false; }
    }

    private async Task RunGrantAsync(System.Func<Task<CompanionResponse>> send, string successText)
    {
        IsSubmitting = true;
        try
        {
            var resp = await send();
            LastResultText = resp.Ok
                ? successText
                : resp.Error switch
                {
                    "NOT_ADMIN"         => "Server does not currently consider this session an admin.",
                    "BAD_TARGET"        => "That player's SteamID didn't validate server-side.",
                    "PRESET_NOT_FOUND"  => "No preset by that name on the server any more.",
                    // Distinct from a failure: the action was understood and
                    // there was simply nothing there to take.
                    "NOTHING_TO_REVOKE" => "They don't have that to revoke.",
                    "BAD_GRANT"         => "The server didn't recognise that action.",
                    "CREATOR_NOT_FOUND"   => "That content creator isn't in the roster any more.",
                    "CREATOR_HAS_NO_SKIN" => "That creator has no skin to grant — no preset named and no colours of their own.",
                    "MINT_FAILED"         => "The server couldn't write the creator's skin as a preset.",
                    _                   => RevokeMode ? "The revoke failed on the server."
                                                      : "The grant failed on the server.",
                };
        }
        catch (System.Exception ex)
        {
            AppLogger.Warn("[AdminOverrides] Grant/revoke failed", ex);
            LastResultText = "Something went wrong — check the log.";
        }
        finally { IsSubmitting = false; }
    }
}

/// <summary>One selectable preset in the Admin Overrides grant dropdown.</summary>
public sealed class GrantablePresetViewModel
{
    public string Id { get; }
    public string Name { get; }
    public bool IsLegacy { get; }

    /// <summary>Retired presets are marked, since granting one is a deliberate choice.</summary>
    public string Label => IsLegacy ? $"{Name}  (retired)" : Name;

    public GrantablePresetViewModel(string id, string name, bool isLegacy)
    {
        Id = id;
        Name = string.IsNullOrWhiteSpace(name) ? id : name;
        IsLegacy = isLegacy;
    }
}

/// <summary>One row of an ADMIN_MASS_GRANT_PREVIEW result — display-only, no commands of its own.</summary>
public sealed class MassGrantPreviewRow
{
    public string SteamId { get; }
    public string DisplayName { get; }

    public MassGrantPreviewRow(string steamId, string displayName)
    {
        SteamId = steamId;
        DisplayName = displayName;
    }
}
