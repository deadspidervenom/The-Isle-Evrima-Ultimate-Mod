using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Text.Json.Nodes;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// Dino Restore. Flow: pick a player (ADMIN_LIST_PLAYERS) -> pick a dead/stored
/// dino-life (ADMIN_LIST_RESTORABLE_DINOS) -> pick a SPECIFIC snapshot
/// within that dino's life (ADMIN_LIST_DINO_SNAPSHOTS — the whole point of
/// the periodic snapshots, not just always the death/store moment) ->
/// fetch it (ADMIN_GET_DINO_SNAPSHOT) -> edit the allow-listed fields ->
/// submit (ADMIN_RESTORE_DINO), sending the edited snapshot back as a JSON
/// string so the server applies exactly what's shown on screen rather than
/// silently re-reading the original file.
///
/// Deliberately does NOT try to auto-normalize captured stats (e.g.
/// clamping health/hunger into "sane" ranges) — per the project's own
/// design note, that normalization problem is punted entirely onto the
/// admin via this editable form instead of being solved in code.
/// </summary>
public sealed partial class AdminDinoRestoreViewModel : PanelViewModelBase
{
    public override string Title => "Dino Restore";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "DinoRestore" };
    public override string IconKey => "ArchiveOutline";
    public override bool AdminOnly => true;

    private readonly ConnectionService _connection;
    private JsonObject? _rawSnapshot; // the full fetched snapshot; Fields read/write into this

    // [Mutation dropdowns] Hardcoded reference list (supplied,
    // mid-2026 community guides — see the mutation_and_prime_info.zip
    // this was sourced from) used as the PRIMARY dropdown source, so the
    // dropdowns are never empty on a freshly-started server. The server's
    // own ADMIN_LIST_KNOWN_MUTATION_NAMES (session-decoded FName cache)
    // remains available as a supplementary signal but is no longer the
    // sole source — see AdminListKnownMutationNamesAsync's own remarks.
    // NOTE: a name selected here that this session has never actually
    // decoded read-side will still log a cache-miss warning server-side
    // and fall back to "None" for that slot —
    // this list can't guarantee writability, only offer the full known
    // vocabulary of valid names to pick from.
    // [Moved] KnownMutationNames and BuildFieldDefinitions now live in
    // Models/SnapshotFieldCatalog.cs. Dino Creation edits the same
    // DinoFullSnapshot and needs the identical field list; two private
    // copies would drift the moment either panel gained a field.

    public ObservableCollection<KnownPlayerInfo> Players { get; } = new();
    [ObservableProperty] private bool _isLoadingPlayers;
    [ObservableProperty] private string? _loadPlayersErrorText;
    public bool HasLoadPlayersError => !string.IsNullOrEmpty(LoadPlayersErrorText);
    partial void OnLoadPlayersErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasLoadPlayersError));

    [ObservableProperty] private KnownPlayerInfo? _selectedPlayer;
    partial void OnSelectedPlayerChanged(KnownPlayerInfo? value) => _ = RefreshDinosAsync();

    public ObservableCollection<RestorableDinoInfo> Dinos { get; } = new();
    [ObservableProperty] private bool _isLoadingDinos;
    [ObservableProperty] private string? _dinosErrorText;
    public bool HasDinosError => !string.IsNullOrEmpty(DinosErrorText);
    partial void OnDinosErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasDinosError));

    [ObservableProperty] private RestorableDinoInfo? _selectedDino;
    partial void OnSelectedDinoChanged(RestorableDinoInfo? value) => _ = RefreshSnapshotsAsync();

    // [Issue: "restore from snapshots, not the folder reference"] A
    // dino-life folder can hold many periodic snapshots — this list lets
    // the admin pick a SPECIFIC one instead of always getting whatever the
    // death/store-moment snapshot happened to be.
    public ObservableCollection<DinoSnapshotInfo> Snapshots { get; } = new();
    [ObservableProperty] private bool _isLoadingSnapshots;
    [ObservableProperty] private string? _snapshotsErrorText;
    public bool HasSnapshotsError => !string.IsNullOrEmpty(SnapshotsErrorText);
    partial void OnSnapshotsErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasSnapshotsError));

    [ObservableProperty] private DinoSnapshotInfo? _selectedSnapshot;
    partial void OnSelectedSnapshotChanged(DinoSnapshotInfo? value) => _ = LoadSnapshotAsync();

    public ObservableCollection<EditableSnapshotField> Fields { get; } = new();
    [ObservableProperty] private bool _isLoadingSnapshot;
    [ObservableProperty] private string? _snapshotErrorText;
    public bool HasSnapshotError => !string.IsNullOrEmpty(SnapshotErrorText);
    partial void OnSnapshotErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasSnapshotError));

    [ObservableProperty] private bool _hasSnapshotLoaded;
    partial void OnHasSnapshotLoadedChanged(bool value)
    {
        SubmitCommand.NotifyCanExecuteChanged();
        SubmitAsGiftCommand.NotifyCanExecuteChanged();
    }

    [ObservableProperty] private bool _isSubmitting;
    partial void OnIsSubmittingChanged(bool value)
    {
        SubmitCommand.NotifyCanExecuteChanged();
        SubmitAsGiftCommand.NotifyCanExecuteChanged();
    }

    [ObservableProperty] private string? _submitErrorText;
    public bool HasSubmitError => !string.IsNullOrEmpty(SubmitErrorText);
    partial void OnSubmitErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasSubmitError));

    // Server's own confirmation text — see mod_dino_apply.h: a
    // successful response means the request was safely queued, not that
    // it's been visually confirmed in-game yet.
    [ObservableProperty] private string? _lastResultText;

    public AdminDinoRestoreViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;
        // "Save as Gift" reuses ADMIN_CREATE_DINO's
        // "assign" destination, which writes into the player's stored-dino
        // folder (dino_folders::CreateStoredDinoFromSnapshot) — that's
        // DinoStorage functionality, not DinoRestore, even though the
        // button lives on this panel. Found by the project owner after the first
        // pass only gated this panel on DinoRestore as a whole; this is
        // the extra per-button gate that pass missed.
        _connection.FeaturesChanged += OnFeaturesChanged;
    }

    private void OnFeaturesChanged()
    {
        OnPropertyChanged(nameof(IsSaveAsGiftVisible));
        SubmitAsGiftCommand.NotifyCanExecuteChanged();
    }

    /// <summary>Hides the whole "Save as Gift" control when DinoStorage is off — greying
    /// out alone isn't enough here since the surrounding label/explanation text would
    /// still be visible and misleading.</summary>
    public bool IsSaveAsGiftVisible => !_connection.Features.TryGetValue("DinoStorage", out var v) || v;

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state == ConnectionState.Authenticated)
            _ = RefreshPlayersAsync();
    }

    [RelayCommand]
    private async Task RefreshPlayersAsync()
    {
        IsLoadingPlayers = true;
        LoadPlayersErrorText = null;
        try
        {
            var resp = await _connection.AdminListPlayersAsync();
            if (!resp.Ok || resp.Data is null)
            {
                LoadPlayersErrorText = resp.Error == "NOT_ADMIN"
                    ? "Server does not currently consider this session an admin."
                    : "Could not load the player list.";
                return;
            }

            var arr = resp.Data["players"]?.AsArray();
            var fetched = new List<KnownPlayerInfo>();
            if (arr is not null)
            {
                foreach (var node in arr)
                    if (node is JsonObject obj)
                        fetched.Add(KnownPlayerInfo.FromJson(obj));
            }

            var previouslySelected = SelectedPlayer?.SteamId;
            Players.Clear();
            foreach (var p in fetched.OrderBy(p => p.DisplayName.Length == 0)
                                      .ThenBy(p => p.DisplayName, StringComparer.OrdinalIgnoreCase))
                Players.Add(p);

            if (previouslySelected is not null)
                SelectedPlayer = Players.FirstOrDefault(p => p.SteamId == previouslySelected);
        }
        catch
        {
            LoadPlayersErrorText = "Connection dropped while loading the player list.";
        }
        finally
        {
            IsLoadingPlayers = false;
        }
    }

    [RelayCommand]
    private async Task RefreshDinosAsync()
    {
        Dinos.Clear();
        SelectedDino = null; // also clears Snapshots/Fields via the change-handler chain

        if (SelectedPlayer is null) return;

        IsLoadingDinos = true;
        DinosErrorText = null;
        try
        {
            var resp = await _connection.AdminListRestorableDinosAsync(SelectedPlayer.SteamId);
            if (!resp.Ok || resp.Data is null)
            {
                DinosErrorText = resp.Error == "NOT_ADMIN"
                    ? "Server does not currently consider this session an admin."
                    : "Could not load dinos for this player.";
                return;
            }

            var arr = resp.Data["dinos"]?.AsArray();
            if (arr is not null)
            {
                foreach (var node in arr)
                    if (node is JsonObject obj)
                        Dinos.Add(RestorableDinoInfo.FromJson(obj));
            }
        }
        catch
        {
            DinosErrorText = "Connection dropped while loading dinos for this player.";
        }
        finally
        {
            IsLoadingDinos = false;
        }
    }

    [RelayCommand]
    private async Task RefreshSnapshotsAsync()
    {
        Snapshots.Clear();
        SelectedSnapshot = null; // also clears Fields via LoadSnapshotAsync
        SnapshotsErrorText = null;

        if (SelectedPlayer is null || SelectedDino is null) return;

        IsLoadingSnapshots = true;
        try
        {
            var resp = await _connection.AdminListDinoSnapshotsAsync(
                SelectedPlayer.SteamId, SelectedDino.Category, SelectedDino.BaseName);
            if (!resp.Ok || resp.Data is null)
            {
                SnapshotsErrorText = resp.Error == "NOT_ADMIN"
                    ? "Server does not currently consider this session an admin."
                    : "Could not load snapshots for this dino.";
                return;
            }

            var arr = resp.Data["timestampsMs"]?.AsArray();
            var fetched = new List<DinoSnapshotInfo>();
            if (arr is not null)
            {
                foreach (var node in arr)
                    if (node is not null)
                        fetched.Add(new DinoSnapshotInfo { TimestampMs = node.GetValue<long>() });
            }
            // Newest first — the death/store moment is usually what an
            // admin wants, but everything else in that life is right there too.
            foreach (var s in fetched.OrderByDescending(s => s.TimestampMs))
                Snapshots.Add(s);

            if (Snapshots.Count > 0) SelectedSnapshot = Snapshots[0];
        }
        catch
        {
            SnapshotsErrorText = "Connection dropped while loading snapshots for this dino.";
        }
        finally
        {
            IsLoadingSnapshots = false;
        }
    }

    private async Task LoadSnapshotAsync()
    {
        Fields.Clear();
        HasSnapshotLoaded = false;
        _rawSnapshot = null;
        SubmitErrorText = null;
        LastResultText = null;
        SnapshotErrorText = null;

        if (SelectedPlayer is null || SelectedDino is null || SelectedSnapshot is null) return;

        IsLoadingSnapshot = true;
        try
        {
            var resp = await _connection.AdminGetDinoSnapshotAsync(
                SelectedPlayer.SteamId, SelectedDino.Category, SelectedDino.BaseName, SelectedSnapshot.TimestampMs);

            if (!resp.Ok || resp.Data?["snapshot"] is not JsonObject snap)
            {
                SnapshotErrorText = resp.Error switch
                {
                    "NOT_ADMIN" => "Server does not currently consider this session an admin.",
                    "SNAPSHOT_NOT_FOUND" => "That snapshot no longer exists on disk.",
                    "SNAPSHOT_CORRUPT" => "That snapshot's file failed to parse — it may be corrupt.",
                    _ => $"Could not load the snapshot ({resp.Error ?? "unknown error"}).",
                };
                return;
            }

            _rawSnapshot = snap.DeepClone().AsObject();
            foreach (var field in SnapshotFieldCatalog.Build())
            {
                field.LoadFrom(_rawSnapshot);
                Fields.Add(field);
            }
            HasSnapshotLoaded = true;
        }
        catch
        {
            SnapshotErrorText = "Connection dropped while loading the snapshot.";
        }
        finally
        {
            IsLoadingSnapshot = false;
        }
    }

    [RelayCommand(CanExecute = nameof(CanSubmit))]
    private async Task SubmitAsync()
    {
        if (SelectedPlayer is null || SelectedDino is null || SelectedSnapshot is null || _rawSnapshot is null) return;

        IsSubmitting = true;
        SubmitErrorText = null;
        LastResultText = null;
        try
        {
            foreach (var field in Fields)
                field.SaveInto(_rawSnapshot);

            var snapshotJson = _rawSnapshot.ToJsonString();
            var resp = await _connection.AdminRestoreDinoAsync(
                SelectedPlayer.SteamId, SelectedDino.Category, SelectedDino.BaseName,
                SelectedSnapshot.TimestampMs, snapshotJson);

            if (!resp.Ok)
            {
                SubmitErrorText = resp.Error switch
                {
                    "NOT_ADMIN" => "Server does not currently consider this session an admin.",
                    "PLAYER_OFFLINE" => "That player isn't currently connected to the server.",
                    "BAD_REQUEST" => "Missing required fields — try reselecting the dino.",
                    "SNAPSHOT_NOT_FOUND" => "That snapshot no longer exists on disk.",
                    "SNAPSHOT_CORRUPT" => "The edited snapshot failed to parse server-side — check the field values.",
                    "SNAPSHOT_MISSING_CLASS" => "This snapshot has no species class recorded — cannot restore it.",
                    _ => $"Restore failed ({resp.Error ?? "unknown error"}).",
                };
                return;
            }

            LastResultText = $"Restore issued for {SelectedPlayer.Label}. This confirms the request was " +
                "accepted and queued server-side — check in-game that it actually landed correctly.";

            // The restored folder just moved dead/stored -> active
            // server-side, so it shouldn't appear in this list anymore.
            await RefreshDinosAsync();
        }
        catch
        {
            SubmitErrorText = "Connection dropped while submitting the restore.";
        }
        finally
        {
            IsSubmitting = false;
        }
    }

    private bool CanSubmit() => !IsSubmitting && HasSnapshotLoaded;
    private bool CanSubmitAsGift() => CanSubmit() && IsSaveAsGiftVisible;

    /// <summary>
    /// Same edited snapshot, but left in the player's storage as an admin
    /// gift instead of applied to their live pawn.
    ///
    /// Worth having here and not only in Dino Creation: restoring requires
    /// the player to be ONLINE, so the common case of "someone lost a dino
    /// overnight, put it back" previously meant waiting for them. A gift
    /// occupies none of their storage slots and is there when they next log
    /// in.
    ///
    /// Reuses ADMIN_CREATE_DINO's assign path rather than teaching
    /// ADMIN_RESTORE_DINO a second destination — the payload is a snapshot
    /// and a target either way, and the server already does exactly this.
    /// </summary>
    [RelayCommand(CanExecute = nameof(CanSubmitAsGift))]
    private async Task SubmitAsGiftAsync()
    {
        if (SelectedPlayer is null || _rawSnapshot is null) return;

        IsSubmitting = true;
        SubmitErrorText = null;
        try
        {
            foreach (var field in Fields)
                field.SaveInto(_rawSnapshot);

            var resp = await _connection.AdminCreateDinoAsync(
                SelectedPlayer.SteamId, _rawSnapshot.ToJsonString(), "assign");

            if (!resp.Ok)
            {
                SubmitErrorText = resp.Error switch
                {
                    "NOT_ADMIN" => "Server does not currently consider this session an admin.",
                    "BAD_TARGET" => "That player's SteamID didn't validate server-side.",
                    "SNAPSHOT_CORRUPT" => "The edited snapshot failed to parse server-side — check the field values.",
                    "SNAPSHOT_MISSING_CLASS" => "This snapshot has no species class recorded.",
                    "CREATE_FAILED" => "The server couldn't write the stored dino.",
                    "TAG_FAILED" => "Created, but it couldn't be marked as a gift — it's using one of their storage slots.",
                    _ => $"Could not leave it as a gift ({resp.Error ?? "unknown error"}).",
                };
                return;
            }

            LastResultText = $"Left in {SelectedPlayer.Label}'s storage as a gift — it doesn't use one " +
                "of their slots, and they can load it whenever they next play.";

            // Deliberately NOT refreshing the dino list: unlike a restore,
            // this doesn't move the source folder. The original dead or
            // stored entry is still there, which is usually what you want —
            // the gift is a copy, not a relocation.
        }
        catch
        {
            SubmitErrorText = "Connection dropped while sending the gift.";
        }
        finally
        {
            IsSubmitting = false;
        }
    }

    /// <summary>
    /// Editable-field set. As specified ("we need ALL
    /// fields that can be edited to be able to be edited... an example of
    /// a field that can't be edited is steamid"), this covers every
    /// gameplay/stat field in the snapshot. Excluded: steamId (server
    /// enforces this regardless of what's sent — see
    /// handleAdminRestoreDino), capturedAtMs/captureReason (metadata, not
    /// gameplay state), key/id (internal save-system identifiers, not
    /// player-facing state), ancestors and mutationRequirements.
    /// unlockRequiredMutations (both TArrays with no natural single-field
    /// editor — a future multi-select UI could add these),
    /// bleedingDamages/bleedingTimers (same TArray issue, and actively
    /// dangerous to hand-edit since their length is meaningful), and the
    /// 10 customizer RGBA colors (40 more number fields needing a
    /// color-picker paradigm not built yet — customizer's
    /// non-color fields ARE included below).
    /// </summary>
}
