using System.Collections.Generic;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// Player-facing (self-only, NOT admin-gated) Point Shop panel.
///
/// Purchasable inline here: an extra Dino Storage slot (BUY_STORAGE_SLOT).
/// Skins and Content Creator Skins are each real, fully-backed pages of
/// their own now (SkinsView / ContentCreatorSkinsView) — this panel just
/// navigates to them (see OpenSkinsRequested/OpenContentCreatorSkinsRequested)
/// rather than duplicating buy/apply UI inline, since a preset browser and
/// a 10-field color editor don't fit a shop-card layout. This is
/// intentionally NOT a generic "shop item" list/dispatcher: each item type
/// (a slot purchase, a preset catalog, a color editor) has different
/// enough UI needs that forcing them into one shape would cost more than
/// it'd save.
///
/// Points balance is shown here too (not just Account Info) so a player
/// can see whether they can afford something without tab-switching —
/// kept in sync the same way Account Info's own balance is: an immediate
/// value from whichever call just completed (GET_ACCOUNT_INFO on load,
/// or BUY_STORAGE_SLOT's own response on purchase), PLUS a live
/// POINTS_UPDATE push subscription so a grant/spend happening from
/// elsewhere (e.g. playtime accrual firing while this panel is open)
/// updates the number here too, not just on Account Info.
/// </summary>
public sealed partial class PointShopViewModel : PanelViewModelBase
{
    public override string Title => "Point Shop";
    // This panel is specifically the storage-slot
    // purchase UI — OpenSkins/OpenContentCreatorSkins are just navigation
    // shortcuts to other panels, not purchases of their own. Needs
    // DinoStorage (buying a slot is meaningless without it — found missing
    // entirely in the first pass, same class of gap as Admin Restore's
    // "Save as Gift") AND the specific PointShopStorageSlot sub-toggle
    // (which itself already requires PointShop via its own dependency
    // edge) rather than the generic PointShop this used to list.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "DinoStorage", "PointShopStorageSlot" };
    public override string IconKey => "CartOutline";

    private readonly ConnectionService _connection;

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private bool _isBuyingStorageSlot;
    [ObservableProperty] private string _statusText = string.Empty;

    [ObservableProperty] private long _points;
    [ObservableProperty] private long _storageSlotCost;
    [ObservableProperty] private int _totalStorageSlots;
    [ObservableProperty] private int _maxStorageSlots;

    /// <summary>
    /// Raised right after a successful BUY_STORAGE_SLOT — lets the
    /// composition root (MainWindowViewModel) tell DinoStorageViewModel to
    /// refresh its own slot counter without this class needing a direct
    /// reference to that view model. Same "cross-panel notification via a
    /// plain event, wired up where the panels are actually constructed"
    /// shape as AccountInfoViewModel's PropertyChanged subscription in
    /// MainWindowViewModel — kept decoupled rather than passing panel
    /// instances into each other's constructors.
    /// </summary>
    public event Action? StorageSlotPurchased;

    /// <summary>Raised when the "Skins" shop card is clicked — MainWindowViewModel subscribes to switch SelectedPanel.</summary>
    public event Action? OpenSkinsRequested;

    /// <summary>Raised when the "Content Creator Skins" shop card is clicked — same navigation shape as OpenSkinsRequested.</summary>
    public event Action? OpenContentCreatorSkinsRequested;

    public bool CanAffordStorageSlot => Points >= StorageSlotCost;
    public bool StorageSlotsMaxed => MaxStorageSlots > 0 && TotalStorageSlots >= MaxStorageSlots;
    public string StorageSlotButtonLabel => StorageSlotsMaxed
        ? "Max Slots Owned"
        : StorageSlotCost == 0 ? "Buy Slot — Free" : $"Buy Slot — {StorageSlotCost} pts";

    partial void OnPointsChanged(long value) { OnPropertyChanged(nameof(CanAffordStorageSlot)); }
    partial void OnStorageSlotCostChanged(long value)
    {
        OnPropertyChanged(nameof(CanAffordStorageSlot));
        OnPropertyChanged(nameof(StorageSlotButtonLabel));
    }
    partial void OnTotalStorageSlotsChanged(int value)
    {
        OnPropertyChanged(nameof(StorageSlotsMaxed));
        OnPropertyChanged(nameof(StorageSlotButtonLabel));
    }
    partial void OnMaxStorageSlotsChanged(int value)
    {
        OnPropertyChanged(nameof(StorageSlotsMaxed));
        OnPropertyChanged(nameof(StorageSlotButtonLabel));
    }

    public PointShopViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;
        _connection.Pushed += OnPushed;
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state != ConnectionState.Authenticated) return;

        // Same off-thread hazard as SkinsViewModel's own
        // OnConnectionStateChanged — see that class's doc comment for the
        // confirmed root cause. This panel doesn't create Brush objects,
        // but fixed here too for consistency with the other two Point
        // Shop panels rather than leaving one of three inconsistent.
        // OnPushed below is deliberately left as-is — it only sets a
        // plain long property, the same already-accepted off-thread
        // looseness AccountInfoViewModel's own OnPushed has (see that
        // comment in LogTailViewModelBase.cs), not implicated in this crash.
        Dispatcher.UIThread.Post(() => _ = RefreshAsync());
    }

    /// <summary>
    /// One round trip (GET_ACCOUNT_INFO — same call Account Info's own
    /// poll uses) covers everything this panel needs: balance, the Dino
    /// Storage slot item's price/ceiling, and the player's current total
    /// slot count — see mod_companion_server.cpp's handleGetAccountInfo
    /// for why those three piggyback on this endpoint instead of a new one.
    /// </summary>
    [RelayCommand]
    private async Task RefreshAsync()
    {
        IsLoading = true;
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.GetAccountInfoAsync();
            if (!resp.Ok || resp.Data is null)
            {
                StatusText = "Couldn't load the shop.";
                return;
            }

            Points = resp.Data["points"]?.GetValue<long>() ?? Points;
            StorageSlotCost = resp.Data["dinoStorageSlotCost"]?.GetValue<long>() ?? StorageSlotCost;
            MaxStorageSlots = (int)(resp.Data["dinoStorageMaxSlots"]?.GetValue<long>() ?? MaxStorageSlots);
            TotalStorageSlots = (int)(resp.Data["totalStorageSlots"]?.GetValue<long>() ?? TotalStorageSlots);
        }
        catch
        {
            StatusText = "Connection dropped while loading the shop.";
        }
        finally
        {
            IsLoading = false;
        }
    }

    [RelayCommand]
    private async Task BuyStorageSlotAsync()
    {
        IsBuyingStorageSlot = true;
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.BuyStorageSlotAsync();
            if (!resp.Ok)
            {
                if (resp.Data is not null)
                {
                    Points = resp.Data["points"]?.GetValue<long>() ?? Points;
                    StorageSlotCost = resp.Data["cost"]?.GetValue<long>() ?? StorageSlotCost;
                }
                StatusText = resp.Error switch
                {
                    "INSUFFICIENT_POINTS" => $"You need {StorageSlotCost} points for another slot.",
                    "MAX_SLOTS_REACHED" => "You already have the maximum number of storage slots.",
                    _ => "Couldn't buy a storage slot.",
                };
                return;
            }

            if (resp.Data is not null)
            {
                Points = resp.Data["points"]?.GetValue<long>() ?? Points;
                TotalStorageSlots = (int)(resp.Data["totalSlots"]?.GetValue<long>() ?? TotalStorageSlots);
            }
            StatusText = "Purchased! Your Dino Storage now has an extra slot.";
            StorageSlotPurchased?.Invoke(); // let Dino Storage's own panel pick up the new total without a manual refresh
        }
        catch
        {
            StatusText = "Connection dropped while buying.";
        }
        finally
        {
            IsBuyingStorageSlot = false;
        }
    }

    [RelayCommand]
    private void OpenSkins() => OpenSkinsRequested?.Invoke();

    [RelayCommand]
    private void OpenContentCreatorSkins() => OpenContentCreatorSkinsRequested?.Invoke();

    /// <summary>Same live-update contract as AccountInfoViewModel's own OnPushed — keeps this panel's balance current even when the grant/spend that caused it didn't originate here.</summary>
    private void OnPushed(CompanionPush push)
    {
        if (push.Push != "POINTS_UPDATE") return;
        var newBalance = push.Raw["points"]?.GetValue<long>();
        if (newBalance is not null) Points = newBalance.Value;
    }
}
