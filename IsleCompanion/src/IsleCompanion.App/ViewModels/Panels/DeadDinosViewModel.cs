using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Text.Json.Nodes;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;
using IsleCompanion.App.ViewModels.Shared;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// Player-facing (self-only, NOT admin-gated) Dead Dinos panel. Lists every dino the LOGGED
/// -IN player has ever had die (LIST_MY_DEAD_DINOS — one row per death,
/// the flat dead_dinos\ summary, NOT the admin restore flow's per-life
/// timestamped snapshot history — see mod_dino_folders.h's ListMyDeadDinos
/// comment for why those are deliberately different data sources).
///
/// Layout: a "Favorites" group first (always expanded by default — small,
/// max <see cref="DeadDinoInfo.MaxFavorites"/>, and the whole point of
/// favoriting is quick access), then one group per species, COLLAPSED by
/// default (person's explicit request — a long-lived player's list could
/// otherwise be a wall of rows). A favorited dino appears ONLY in
/// Favorites, not also under its species group ("move to their own field
/// Favorites" — person's own wording).
///
/// Players can rename a dino (cosmetic only — never touches the actual
/// baseName/folder on disk, see SetDeadDinoCustomName's own server-side
/// comment) and favorite up to <see cref="DeadDinoInfo.MaxFavorites"/> of
/// them, which protects that dino from the server's dead-dino auto-wipe
/// (EnforceDeadCapShared). Clicking a row swaps the WHOLE panel to a
/// full-page read-only stat-detail view (<see cref="DinoDetailViewModel"/>
/// — the same component Account Info's active-dino display uses inline,
/// just without the Vitals group) — NOT a small popup dialog (an earlier
/// version of this used one; text overlapped badly once values got long,
/// since a centered dialog has to be narrow — a full page has real room
/// to lay out label/value pairs and just scroll for length instead).
/// </summary>
public sealed partial class DeadDinosViewModel : PanelViewModelBase
{
    public override string Title => "Dead Dinos";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "SnapshotCapture" };
    public override string IconKey => "SkullOutline";

    private readonly ConnectionService _connection;

    /// <summary>Favorites first, then one group per species. A single ObservableCollection so the view's outer ItemsControl doesn't need two separate lists.</summary>
    public ObservableCollection<DeadDinoGroupViewModel> Groups { get; } = new();

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private string _statusText = string.Empty;

    /// <summary>Live count across all groups — bind this instead of re-counting Groups.Sum in the view.</summary>
    [ObservableProperty] private int _favoriteCount;

    /// <summary>Single computed label for the view — avoids a XAML MultiBinding just to combine FavoriteCount with the fixed MaxFavorites constant.</summary>
    public string FavoritesLabel => $"Favorites: {FavoriteCount} / {DeadDinoInfo.MaxFavorites} — favorited dinos are protected from auto-wipe";

    partial void OnFavoriteCountChanged(int value) => OnPropertyChanged(nameof(FavoritesLabel));

    /// <summary>Non-null while the full-page detail view should replace the group list — the view swaps its whole content based on this being non-null. Set back to null by CloseDetailCommand ("Back to Dead Dinos").</summary>
    [ObservableProperty] private DinoDetailViewModel? _selectedDetail;
    [ObservableProperty] private bool _isLoadingDetail;

    public DeadDinosViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state == ConnectionState.Authenticated) _ = RefreshAsync();
    }

    [RelayCommand]
    private async Task RefreshAsync()
    {
        IsLoading = true;
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.ListMyDeadDinosAsync();
            if (!resp.Ok || resp.Data is null)
            {
                StatusText = "Couldn't load your dead dinos.";
                return;
            }

            var dinos = (resp.Data["dinos"]?.AsArray() ?? new JsonArray())
                .Select(n => DeadDinoInfo.FromJson(n!.AsObject()))
                .ToList();

            BuildGroups(dinos);
            FavoriteCount = dinos.Count(d => d.Favorited);
            if (Groups.Count == 0) StatusText = "No dead dinos yet.";
        }
        catch
        {
            StatusText = "Connection dropped while loading.";
        }
        finally
        {
            IsLoading = false;
        }
    }

    /// <summary>
    /// Favorites first (all favorited dinos, any species, in the same
    /// species-then-date order the server already returned everything in —
    /// LINQ's Where/GroupBy are stable, so this doesn't need its own
    /// re-sort), then one collapsed-by-default group per species containing
    /// only its NON-favorited dinos. Existing group VMs' expand state is
    /// preserved across refreshes by species key, so a manually-expanded
    /// group doesn't snap back to collapsed — only brand-new groups start
    /// at their default.
    /// </summary>
    private void BuildGroups(List<DeadDinoInfo> dinos)
    {
        var previousExpanded = Groups.ToDictionary(g => g.Species, g => g.IsExpanded);
        Groups.Clear();

        var favorites = dinos.Where(d => d.Favorited).ToList();
        if (favorites.Count > 0)
        {
            Groups.Add(new DeadDinoGroupViewModel("Favorites", favorites, this,
                defaultExpanded: previousExpanded.GetValueOrDefault("Favorites", true)));
        }

        foreach (var group in dinos.Where(d => !d.Favorited).GroupBy(d => d.Species))
        {
            Groups.Add(new DeadDinoGroupViewModel(group.Key, group.ToList(), this,
                defaultExpanded: previousExpanded.GetValueOrDefault(group.Key, false)));
        }
    }

    /// <summary>
    /// Called by DeadDinoRowViewModel's own commands (via the group's
    /// back-reference) rather than each row talking to ConnectionService
    /// directly — keeps the network/error-handling/FavoriteCount bookkeeping
    /// in one place instead of duplicated per row.
    /// </summary>
    internal async Task<bool> RenameAsync(DeadDinoInfo dino, string newCustomName)
    {
        try
        {
            var resp = await _connection.RenameDeadDinoAsync(dino.BaseName, newCustomName);
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "DINO_NOT_FOUND" => "That dino is no longer available to rename.",
                    _ => "Couldn't rename that dino.",
                };
                return false;
            }
            dino.CustomName = newCustomName;
            return true;
        }
        catch
        {
            StatusText = "Connection dropped while renaming.";
            return false;
        }
    }

    internal async Task<bool> SetFavoriteAsync(DeadDinoInfo dino, bool favorited)
    {
        // Client-side pre-check purely for immediate feedback — the server
        // re-checks this authoritatively regardless (SetDeadDinoFavorite,
        // mod_dino_folders.cpp), so a race with another session/device
        // favoriting at the same time still can't exceed the real cap.
        if (favorited && FavoriteCount >= DeadDinoInfo.MaxFavorites)
        {
            StatusText = $"You can only favorite up to {DeadDinoInfo.MaxFavorites} dinos.";
            return false;
        }
        try
        {
            var resp = await _connection.SetDeadDinoFavoriteAsync(dino.BaseName, favorited);
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "DINO_NOT_FOUND" => "That dino is no longer available to favorite.",
                    "FAVORITE_CAP_REACHED" => $"You can only favorite up to {DeadDinoInfo.MaxFavorites} dinos.",
                    _ => "Couldn't update that favorite.",
                };
                return false;
            }
            dino.Favorited = favorited;
            FavoriteCount += favorited ? 1 : -1;
            // Favoriting/unfavoriting moves the dino between the Favorites
            // group and its species group ("move to their own field" —
            // person's own wording) — a full rebuild is the simplest
            // correct way to reflect that, rather than hand-patching
            // whichever two group collections are affected.
            _ = RefreshAsync();
            return true;
        }
        catch
        {
            StatusText = "Connection dropped while updating favorite.";
            return false;
        }
    }

    [RelayCommand]
    private void CloseDetail() => SelectedDetail = null;

    internal async Task OpenDetailAsync(DeadDinoInfo dino)
    {
        IsLoadingDetail = true;
        try
        {
            var resp = await _connection.GetMyDeadDinoDetailAsync(dino.BaseName);
            if (!resp.Ok || resp.Data?["snapshot"]?.AsObject() is not { } snapshot)
            {
                StatusText = "Couldn't load that dino's details.";
                return;
            }
            SelectedDetail = DinoDetailViewModel.FromSnapshot(snapshot, dino.DisplayName,
                includeVitals: false);
        }
        catch
        {
            StatusText = "Connection dropped while loading details.";
        }
        finally
        {
            IsLoadingDetail = false;
        }
    }
}

/// <summary>One grouping in the Dead Dinos list — either "Favorites" or a species name. Expand/collapse state persists across refreshes (see DeadDinosViewModel.BuildGroups).</summary>
public sealed partial class DeadDinoGroupViewModel : ObservableObject
{
    public string Species { get; }
    public ObservableCollection<DeadDinoRowViewModel> Rows { get; }

    [ObservableProperty] private bool _isExpanded;

    public DeadDinoGroupViewModel(string species, IEnumerable<DeadDinoInfo> dinos, DeadDinosViewModel owner,
        bool defaultExpanded)
    {
        Species = species;
        Rows = new ObservableCollection<DeadDinoRowViewModel>(dinos.Select(d => new DeadDinoRowViewModel(d, owner)));
        IsExpanded = defaultExpanded;
    }

    [RelayCommand]
    private void ToggleExpanded() => IsExpanded = !IsExpanded;
}

/// <summary>One row (one dead dino) — wraps a DeadDinoInfo with the rename/favorite/detail commands the view binds to.</summary>
public sealed partial class DeadDinoRowViewModel : ObservableObject
{
    public DeadDinoInfo Dino { get; }
    private readonly DeadDinosViewModel _owner;

    public string DisplayName => Dino.DisplayName;
    public string BaseName => Dino.BaseName;
    public System.DateTime DiedAtLocal => Dino.DiedAtLocal;
    public bool Favorited => Dino.Favorited;

    /// <summary>
    /// The server's attribution sentence, shown under the
    /// death date. Empty (and the line hidden, see HasHowDied) for dinos
    /// that died before the kill feed existed — showing "Unknown cause"
    /// for those would claim the server looked and found nothing, when in
    /// fact it never looked at all.
    /// </summary>
    public string HowDied => Dino.HowDied;
    public bool HasHowDied => !string.IsNullOrEmpty(Dino.HowDied);

    [ObservableProperty] private bool _isEditingName;
    [ObservableProperty] private string _editNameText = string.Empty;
    [ObservableProperty] private bool _isBusy;

    public DeadDinoRowViewModel(DeadDinoInfo dino, DeadDinosViewModel owner)
    {
        Dino = dino;
        _owner = owner;
    }

    [RelayCommand]
    private void BeginEditName()
    {
        EditNameText = Dino.CustomName;
        IsEditingName = true;
    }

    [RelayCommand]
    private void CancelEditName() => IsEditingName = false;

    [RelayCommand]
    private async Task ConfirmEditNameAsync()
    {
        IsBusy = true;
        try
        {
            bool ok = await _owner.RenameAsync(Dino, EditNameText.Trim());
            if (ok)
            {
                IsEditingName = false;
                OnPropertyChanged(nameof(DisplayName));
            }
        }
        finally
        {
            IsBusy = false;
        }
    }

    [RelayCommand]
    private async Task ToggleFavoriteAsync()
    {
        IsBusy = true;
        try
        {
            await _owner.SetFavoriteAsync(Dino, !Dino.Favorited);
            // No OnPropertyChanged(Favorited) here — SetFavoriteAsync
            // triggers a full RefreshAsync on success, which rebuilds
            // Groups (and thus this very row instance may no longer even
            // be in the collection, having moved to/from Favorites).
        }
        finally
        {
            IsBusy = false;
        }
    }

    /// <summary>Opens the read-only full-page stat-detail view for this dino — see DeadDinosViewModel.OpenDetailAsync.</summary>
    [RelayCommand]
    private async Task OpenDetailAsync()
    {
        IsBusy = true;
        try { await _owner.OpenDetailAsync(Dino); }
        finally { IsBusy = false; }
    }
}
