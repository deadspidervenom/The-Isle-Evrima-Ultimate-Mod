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
/// Player-facing (self-only, NOT admin-gated) Dino Storage panel.
///
/// Two main actions: "Store Current Dino" (kills the player's currently-
/// alive dino and saves it — server-side STORE_DINO) and, per stored
/// entry, "Load" (restores it — LOAD_STORED_DINO, the SAME kill-current-
/// then-restore pipeline ADMIN_RESTORE_DINO uses, just self-only). Both
/// require the player online with a currently-active dino — server is
/// authoritative on this and on the slot cap; this view model surfaces
/// whatever error comes back rather than duplicating that logic.
///
/// Stored dinos can be renamed (cosmetic only, mirrors Dead Dinos' own
/// rename — no favoriting here, stored dinos aren't auto-wiped so there's
/// nothing to protect) and deleted (server-side this just marks the dino
/// dead — see DeleteAsync's own comment — NOT a true erase). Clicking a
/// name swaps the WHOLE panel to a full-page detail view — same layout
/// mechanism as Dead Dinos' own SelectedDetail — but built WITH Vitals
/// (includeVitals: true), the same stat set Account Info's active-dino
/// display uses. An earlier version had content and layout
/// backwards — it's Account Info's STAT SET (Vitals included,
/// since a stored dino's health/stamina/hunger AT THE MOMENT IT WAS STORED
/// is genuinely meaningful, unlike a permanently-dead dino's) shown on
/// Dead Dinos' PAGE LAYOUT (full takeover with a Back button), not the
/// other way around.
/// </summary>
public sealed partial class DinoStorageViewModel : PanelViewModelBase
{
    public override string Title => "Dino Storage";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "DinoStorage" };
    public override string IconKey => "ArchiveOutline";

    private readonly ConnectionService _connection;

    public ObservableCollection<StoredDinoRowViewModel> Dinos { get; } = new();

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private bool _isStoring;
    [ObservableProperty] private string _statusText = string.Empty;

    [ObservableProperty] private int _usedSlots;
    [ObservableProperty] private int _totalSlots;
    public string SlotsLabel => $"Storage: {UsedSlots} / {TotalSlots} slots used";
    public bool IsStorageFull => UsedSlots >= TotalSlots;

    partial void OnUsedSlotsChanged(int value) { OnPropertyChanged(nameof(SlotsLabel)); OnPropertyChanged(nameof(IsStorageFull)); }
    partial void OnTotalSlotsChanged(int value) { OnPropertyChanged(nameof(SlotsLabel)); OnPropertyChanged(nameof(IsStorageFull)); }

    /// <summary>Non-null while the full-page detail view should replace the list — same pattern as DeadDinosViewModel.SelectedDetail.</summary>
    [ObservableProperty] private DinoDetailViewModel? _selectedDetail;
    [ObservableProperty] private bool _isLoadingDetail;

    public DinoStorageViewModel(ConnectionService connection)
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
            var resp = await _connection.ListMyStoredDinosAsync();
            if (!resp.Ok || resp.Data is null)
            {
                StatusText = "Couldn't load your stored dinos.";
                return;
            }

            var dinos = (resp.Data["dinos"]?.AsArray() ?? new JsonArray())
                .Select(n => StoredDinoInfo.FromJson(n!.AsObject()))
                .ToList();

            Dinos.Clear();
            foreach (var d in dinos) Dinos.Add(new StoredDinoRowViewModel(d, this));

            UsedSlots = (int)(resp.Data["usedSlots"]?.GetValue<long>() ?? dinos.Count);
            TotalSlots = (int)(resp.Data["totalSlots"]?.GetValue<long>() ?? 0);

            if (Dinos.Count == 0) StatusText = "No dinos in storage.";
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

    [RelayCommand]
    private async Task StoreCurrentDinoAsync()
    {
        IsStoring = true;
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.StoreDinoAsync();
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "PLAYER_OFFLINE" => "You need to be connected to the game server to store a dino.",
                    "NO_ACTIVE_DINO" => "You don't have a dino alive right now.",
                    "STORAGE_FULL" => "Your storage is full — free up a slot or buy more from the Point Shop.",
                    _ => "Couldn't store your dino.",
                };
                return;
            }

            // Immediate feedback from the response itself, then a full
            // refresh to actually show the new entry (the store response
            // only carries updated slot counts, not the new dino's own
            // row data).
            if (resp.Data is not null)
            {
                UsedSlots = (int)(resp.Data["usedSlots"]?.GetValue<long>() ?? UsedSlots);
                TotalSlots = (int)(resp.Data["totalSlots"]?.GetValue<long>() ?? TotalSlots);
            }
            await RefreshAsync();
        }
        catch
        {
            StatusText = "Connection dropped while storing.";
        }
        finally
        {
            IsStoring = false;
        }
    }

    internal async Task<bool> LoadAsync(StoredDinoInfo dino)
    {
        try
        {
            var resp = await _connection.LoadStoredDinoAsync(dino.BaseName);
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "PLAYER_OFFLINE" => "You need to be connected to the game server to load a stored dino.",
                    "NO_ACTIVE_DINO" => "You need to be on an active dino to load a stored one.",
                    "DINO_NOT_FOUND" => "That stored dino is no longer available.",
                    _ => "Couldn't load that dino.",
                };
                return false;
            }
            SelectedDetail = null; // whatever was selected may no longer exist post-load — clear rather than show stale data
            await RefreshAsync(); // the loaded dino leaves storage — refresh to drop it from the list
            return true;
        }
        catch
        {
            StatusText = "Connection dropped while loading.";
            return false;
        }
    }

    /// <summary>
    /// Store the current dino and load this one in one go. Distinct from
    /// LoadAsync because a plain load DISPLACES whatever you're on — and
    /// above the growth threshold that counts as a death. This keeps it.
    /// </summary>
    internal async Task<bool> StoreAndLoadAsync(StoredDinoInfo dino)
    {
        try
        {
            var resp = await _connection.StoreAndLoadDinoAsync(dino.BaseName);
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "PLAYER_OFFLINE" => "You need to be connected to the game server to do that.",
                    "NO_ACTIVE_DINO" => "You need to be on an active dino to store it.",
                    "DINO_NOT_FOUND" => "That stored dino is no longer available.",
                    "SNAPSHOT_CORRUPT" => "That stored dino's save file couldn't be read.",
                    "SNAPSHOT_MISSING_CLASS" => "That stored dino's save file is missing its species.",
                    // The swap went through but the bookkeeping didn't —
                    // say so plainly rather than reporting a clean failure,
                    // because the player IS now the loaded dino.
                    "LOAD_BOOKKEEPING_FAILED" =>
                        "Swapped, but storage didn't update cleanly — refresh and check your slots.",
                    _ => "Couldn't swap those dinos.",
                };
                return false;
            }
            SelectedDetail = null;
            await RefreshAsync();
            return true;
        }
        catch
        {
            StatusText = "Connection dropped while swapping.";
            return false;
        }
    }

    internal async Task<bool> RenameAsync(StoredDinoInfo dino, string newCustomName)
    {
        try
        {
            var resp = await _connection.RenameStoredDinoAsync(dino.BaseName, newCustomName);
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

    /// <summary>
    /// Person's own spec: "deleting just marks it dead" — server-side this
    /// moves the dino into the dead-dino bucket (DELETE_STORED_DINO →
    /// mod_dino_folders.h's DeleteStoredDino), keeping any custom name,
    /// rather than truly erasing it. Confirmation itself is handled by the
    /// row (IsConfirmingDelete toggle, same "two-state inline toggle"
    /// pattern this app already uses for rename) — by the time this is
    /// called, the player has already confirmed.
    /// </summary>
    internal async Task<bool> DeleteAsync(StoredDinoInfo dino)
    {
        try
        {
            var resp = await _connection.DeleteStoredDinoAsync(dino.BaseName);
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "DINO_NOT_FOUND" => "That dino is no longer available to delete.",
                    _ => "Couldn't delete that dino.",
                };
                return false;
            }
            if (SelectedDetail is not null && Dinos.Any(r => ReferenceEquals(r.Dino, dino)))
                SelectedDetail = null; // the deleted dino's own detail page can't stay open
            await RefreshAsync();
            return true;
        }
        catch
        {
            StatusText = "Connection dropped while deleting.";
            return false;
        }
    }

    [RelayCommand]
    private void CloseDetail() => SelectedDetail = null;

    internal async Task OpenDetailAsync(StoredDinoInfo dino)
    {
        IsLoadingDetail = true;
        try
        {
            var resp = await _connection.GetMyStoredDinoDetailAsync(dino.BaseName);
            if (!resp.Ok || resp.Data?["snapshot"]?.AsObject() is not { } snapshot)
            {
                StatusText = "Couldn't load that dino's details.";
                return;
            }
            // includeVitals: true (see
            // this class's own doc comment): a stored dino's vitals AT THE
            // MOMENT IT WAS STORED are genuinely meaningful (it was alive
            // right up until the store action), unlike a permanently-dead
            // dino's, which is why Dead Dinos' own detail view stays
            // includeVitals: false while this one doesn't.
            SelectedDetail = DinoDetailViewModel.FromSnapshot(snapshot, dino.DisplayName, includeVitals: true);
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

/// <summary>One row (one stored dino) — wraps a StoredDinoInfo with the Load/rename/delete/detail commands the view binds to.</summary>
public sealed partial class StoredDinoRowViewModel : ObservableObject
{
    public StoredDinoInfo Dino { get; }
    private readonly DinoStorageViewModel _owner;

    public string DisplayName => Dino.DisplayName;
    public string BaseName => Dino.BaseName;
    public System.DateTime StoredAtLocal => Dino.StoredAtLocal;

    /// <summary>Admin-placed rather than player-stored — see StoredDinoInfo.AdminGift.</summary>
    public bool IsAdminGift => Dino.AdminGift;

    /// <summary>
    /// Replaces the "Stored {date}" line for a gift. Says outright that it
    /// doesn't count against the cap, because the alternative is a player
    /// seeing three dinos over a "2 of N" counter and reporting it as a
    /// bug.
    /// </summary>
    public string GiftLabel => $"Gift from an admin · {StoredAtLocal:g} · doesn't use a slot";

    [ObservableProperty] private bool _isEditingName;
    [ObservableProperty] private string _editNameText = string.Empty;
    [ObservableProperty] private bool _isConfirmingDelete;
    [ObservableProperty] private bool _isBusy;

    public StoredDinoRowViewModel(StoredDinoInfo dino, DinoStorageViewModel owner)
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
    private async Task LoadAsync()
    {
        IsBusy = true;
        try { await _owner.LoadAsync(Dino); }
        finally { IsBusy = false; }
    }

    /// <summary>Store what you're on and come back as this one, in one step.</summary>
    [RelayCommand]
    private async Task StoreAndLoadAsync()
    {
        IsBusy = true;
        try { await _owner.StoreAndLoadAsync(Dino); }
        finally { IsBusy = false; }
    }

    /// <summary>First click — shows the inline "Delete this dino?" confirmation instead of deleting immediately. See RequestDelete/ConfirmDelete/CancelDelete below.</summary>
    [RelayCommand]
    private void RequestDelete() => IsConfirmingDelete = true;

    [RelayCommand]
    private void CancelDelete() => IsConfirmingDelete = false;

    [RelayCommand]
    private async Task ConfirmDeleteAsync()
    {
        IsBusy = true;
        try { await _owner.DeleteAsync(Dino); }
        finally { IsBusy = false; IsConfirmingDelete = false; }
    }

    /// <summary>Opens the full-page detail view for this dino — see DinoStorageViewModel.OpenDetailAsync.</summary>
    [RelayCommand]
    private async Task OpenDetailAsync()
    {
        IsBusy = true;
        try { await _owner.OpenDetailAsync(Dino); }
        finally { IsBusy = false; }
    }
}
