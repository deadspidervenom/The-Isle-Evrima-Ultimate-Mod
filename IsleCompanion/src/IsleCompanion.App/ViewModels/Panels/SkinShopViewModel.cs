using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Text.Json.Nodes;
using System.Threading.Tasks;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// One preset in the Skin Shop. Buy-only — see SkinShopViewModel's own
/// doc comment. Already-owned presets show an "Owned" tag instead of a
/// Buy button (still listed, not hidden, so the shop stays a full
/// catalog) but there is deliberately no Apply button here at all —
/// applying only happens from the separate Skins page once owned.
/// </summary>
public sealed partial class SkinShopPresetRowViewModel : ObservableObject
{
    private readonly SkinShopViewModel _owner;

    public string Id { get; }
    public string Name { get; }
    public long Price { get; }
    public System.Collections.Generic.List<SkinSwatch> Swatches { get; }

    /// <summary>Has an animation on at least one colour field. Its swatches animate here as a preview of what's being bought, whether or not the player has the unlock.</summary>
    public bool IsAnimated { get; }

    [ObservableProperty] private bool _owned;
    [ObservableProperty] private bool _isBusy;

    /// <summary>Optional picture of the skin on a dino. Shown IN ADDITION to the swatches (an animated preset keeps its animated colour preview), never instead of them.</summary>
    public SkinScreenshotHolder Screenshot { get; }

    /// <summary>
    /// This preset has been retired to skin_presets_legacy\. The server only
    /// sends retired presets to players who already OWN them, so seeing one
    /// here means it's yours — it just isn't for sale any more.
    /// </summary>
    public bool IsLegacy { get; }

    /// <summary>
    /// A retired preset can never be bought: the server rejects it with
    /// PRESET_RETIRED. Gating the button too means the refusal isn't
    /// something a player has to discover by clicking.
    /// </summary>
    public bool CanBuy => !Owned && !IsLegacy;

    public string BuyButtonLabel => Price == 0 ? "Buy — Free" : $"Buy — {Price} pts";
    public string StatusLabel => IsLegacy ? "Owned — no longer available" : "Owned";

    public SkinShopPresetRowViewModel(string id, string name, long price, bool owned,
        System.Collections.Generic.List<SkinSwatch> swatches, SkinShopViewModel owner,
        bool isLegacy = false, bool isAnimated = false, string? screenshotUrl = null)
    {
        IsAnimated = isAnimated;
        Screenshot = new SkinScreenshotHolder(screenshotUrl);
        Id = id;
        Name = name;
        Price = price;
        Owned = owned;
        Swatches = swatches;
        IsLegacy = isLegacy;
        _owner = owner;
    }

    partial void OnOwnedChanged(bool value) => OnPropertyChanged(nameof(CanBuy));

    [RelayCommand]
    private async Task Buy()
    {
        IsBusy = true;
        try { await _owner.BuyPresetAsync(this); }
        finally { IsBusy = false; }
    }
}

/// <summary>
/// Point Shop's Skin Shop page — reached only via the Point Shop's "Skins"
/// card (PointShopViewModel's OpenSkinsRequested), no sidebar entry of its
/// own, same pattern Content Creator Skins already used. Strictly BUY-ONLY,
/// as specified: "The skin shop should be only for buying and
/// not for selecting" — no Apply button anywhere on this page, for either
/// presets or the custom-skin unlock. Once bought, everything here becomes
/// usable from the separate Skins page instead.
///
/// Two purchasable things: preset skins (each with its own price) and the
/// custom-skin unlock (UNLOCK_CUSTOM_SKINS, a one-time purchase — back to
/// this shape per the project's own words: "should be a unlock like
/// before"). Unlocking grants companion.ini's customSkinSlotCount save
/// slots up front; once unlocked, more slots are buyable individually
/// (BUY_CUSTOM_SKIN_SLOT) up to a configured cap (default 6) — the
/// project owner's own follow-up: "players should be able to buy more slots with
/// a cap."
/// </summary>
public sealed partial class SkinShopViewModel : PanelViewModelBase
{
    public override string Title => "Skin Shop";
    // Skins is the one thing genuinely common to
    // everything on this panel — the two purchase types below need their
    // OWN, DIFFERENT PointShop sub-toggles (found auditing after the
    // project owner caught Admin Restore's "Save as Gift" gap), so listing the
    // generic PointShop here would either over- or under-hide depending
    // on which sub-toggle is actually off. See IsPresetSectionVisible/
    // IsCustomSkinSectionVisible below for the per-section split.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "Skins" };

    private bool FeatureOn(string name) => !_connection.Features.TryGetValue(name, out var v) || v; // fail open, same as PanelViewModelBase.ApplyFeatureState
    /// <summary>Preset browsing/buying section — needs PointShopSkinPreset.</summary>
    public bool IsPresetSectionVisible => FeatureOn("PointShopSkinPreset");
    /// <summary>Custom-skin unlock + extra-slot section — needs PointShopCustomSkinSlot.</summary>
    public bool IsCustomSkinSectionVisible => FeatureOn("PointShopCustomSkinSlot");
    public override string IconKey => "CartOutline";

    private readonly ConnectionService _connection;

    /// <summary>
    /// What the view renders — the DISPLAYED presets, after search and the
    /// availability filter. Kept as the bound collection (rather than
    /// adding a second "filtered" one) so the view's binding is unchanged
    /// and there is exactly one collection that can ever be on screen.
    /// </summary>
    public ObservableCollection<SkinShopPresetRowViewModel> Presets { get; } = new();

    /// <summary>
    /// Everything the server sent, unfiltered. Not bound to anything —
    /// this is the source ApplyFilter rebuilds Presets from, so filtering
    /// never costs a round trip and clearing the search box restores the
    /// full list instantly.
    /// </summary>
    private readonly List<SkinShopPresetRowViewModel> _allPresets = new();

    /// <summary>Matched against the preset's display name AND its id — an admin who knows a preset by its file id shouldn't have to remember what it was titled.</summary>
    [ObservableProperty] private string _searchText = string.Empty;

    /// <summary>
    /// Index into <see cref="AvailabilityOptions"/>. Three-way rather than
    /// a plain legacy on/off toggle: "everything", "only what I can still
    /// buy" and "only the retired ones" are three genuinely different
    /// questions, and a bool can only answer two of them.
    /// </summary>
    [ObservableProperty] private int _availabilityIndex;

    public string[] AvailabilityOptions { get; } =
    {
        "All presets",
        "Available only",
        "Legacy only",
    };

    partial void OnSearchTextChanged(string value) => ApplyFilter();
    partial void OnAvailabilityIndexChanged(int value) => ApplyFilter();

    /// <summary>Tells the player whether an empty list means "no presets" or "no MATCHES" — those look identical on screen and mean opposite things.</summary>
    public bool IsFiltered => !string.IsNullOrWhiteSpace(SearchText) || AvailabilityIndex != 0;

    public string FilterSummary => _allPresets.Count == Presets.Count
        ? $"{Presets.Count} preset{(Presets.Count == 1 ? "" : "s")}"
        : $"{Presets.Count} of {_allPresets.Count} presets";

    /// <summary>
    /// Rebuilds the displayed list from <see cref="_allPresets"/>. Cheap
    /// enough to run on every keystroke — this is a preset roster, tens of
    /// entries, not a paged data set.
    /// </summary>
    private void ApplyFilter()
    {
        var needle = SearchText?.Trim() ?? string.Empty;

        IEnumerable<SkinShopPresetRowViewModel> q = _allPresets;

        q = AvailabilityIndex switch
        {
            1 => q.Where(p => !p.IsLegacy),
            2 => q.Where(p => p.IsLegacy),
            _ => q,
        };

        if (needle.Length > 0)
        {
            q = q.Where(p =>
                p.Name.Contains(needle, StringComparison.OrdinalIgnoreCase) ||
                p.Id.Contains(needle, StringComparison.OrdinalIgnoreCase));
        }

        Presets.Clear();
        foreach (var p in q) Presets.Add(p);

        OnPropertyChanged(nameof(HasNoPresets));
        OnPropertyChanged(nameof(HasNoMatches));
        OnPropertyChanged(nameof(IsFiltered));
        OnPropertyChanged(nameof(FilterSummary));
    }

    [RelayCommand]
    private void ClearFilters()
    {
        // Set the backing fields' properties rather than calling
        // ApplyFilter twice — each setter triggers it, and the second run
        // is on already-correct state, which is harmless at this size.
        SearchText = string.Empty;
        AvailabilityIndex = 0;
    }

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private string _statusText = string.Empty;

    [ObservableProperty] private bool _customSkinsEnabled = true;
    [ObservableProperty] private bool _customSkinsUnlocked;
    [ObservableProperty] private long _unlockCost;
    [ObservableProperty] private int _slotCount;
    [ObservableProperty] private bool _isUnlocking;

    // A separate one-time unlock, bought here (this page is buy-only). Shown only when
    // the server reports the feature available AND the Point Shop it's sold through is on.
    [ObservableProperty] private bool _animatedSkinsAvailable;
    [ObservableProperty] private bool _animatedSkinsUnlocked;
    [ObservableProperty] private long _animatedUnlockCost;
    [ObservableProperty] private bool _isUnlockingAnimated;
    public bool ShowAnimatedUnlock => AnimatedSkinsAvailable && FeatureOn("PointShop");
    public string AnimatedUnlockButtonLabel => AnimatedUnlockCost == 0 ? "Unlock — Free" : $"Unlock — {AnimatedUnlockCost} pts";
    partial void OnAnimatedSkinsAvailableChanged(bool value) => OnPropertyChanged(nameof(ShowAnimatedUnlock));
    partial void OnAnimatedUnlockCostChanged(long value) => OnPropertyChanged(nameof(AnimatedUnlockButtonLabel));

    [ObservableProperty] private long _extraSlotCost;
    [ObservableProperty] private int _totalCustomSlots;
    [ObservableProperty] private int _maxCustomSlots;
    [ObservableProperty] private bool _isBuyingExtraSlot;

    /// <summary>The server has no presets at all. Distinct from HasNoMatches — those look identical on screen and mean opposite things.</summary>
    public bool HasNoPresets => !IsLoading && _allPresets.Count == 0;

    /// <summary>Presets exist, but the current search/filter excluded every one of them.</summary>
    public bool HasNoMatches => !IsLoading && _allPresets.Count > 0 && Presets.Count == 0;
    public string UnlockButtonLabel => UnlockCost == 0 ? "Unlock — Free" : $"Unlock — {UnlockCost} pts";
    public bool CanBuyExtraSlot => TotalCustomSlots < MaxCustomSlots;
    public string BuyExtraSlotButtonLabel => CanBuyExtraSlot ? (ExtraSlotCost == 0 ? "Buy Slot — Free" : $"Buy Slot — {ExtraSlotCost} pts") : "Max Slots Owned";

    /// <summary>Raised after a successful unlock — MainWindowViewModel wires this to refresh the separate Skins page, same "plain event, wired at the composition root" shape PointShopViewModel's own StorageSlotPurchased uses. Named distinctly from the CustomSkinsUnlocked *property* above (a bool) to avoid a name collision.</summary>
    public event System.Action? UnlockCompleted;

    /// <summary>Raised after a successful extra-slot purchase — same reasoning/shape as UnlockCompleted, kept as a separate event since the two are triggered independently (a player can already be unlocked when this fires).</summary>
    public event System.Action? ExtraSlotPurchased;

    /// <summary>Raised when the Back button is pressed — MainWindowViewModel wires this to return to the Point Shop, the only page this one is ever reached from. — moved here from SkinsViewModel, which has its own permanent sidebar entry and never needed a Back button.</summary>
    public event System.Action? BackRequested;

    [RelayCommand]
    private void Back() => BackRequested?.Invoke();

    partial void OnIsLoadingChanged(bool value)
    {
        OnPropertyChanged(nameof(HasNoPresets));
        OnPropertyChanged(nameof(HasNoMatches));
    }
    partial void OnUnlockCostChanged(long value) => OnPropertyChanged(nameof(UnlockButtonLabel));
    partial void OnExtraSlotCostChanged(long value) => OnPropertyChanged(nameof(BuyExtraSlotButtonLabel));
    partial void OnTotalCustomSlotsChanged(int value)
    {
        OnPropertyChanged(nameof(CanBuyExtraSlot));
        OnPropertyChanged(nameof(BuyExtraSlotButtonLabel));
    }
    partial void OnMaxCustomSlotsChanged(int value)
    {
        OnPropertyChanged(nameof(CanBuyExtraSlot));
        OnPropertyChanged(nameof(BuyExtraSlotButtonLabel));
    }

    public SkinShopViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;
        _connection.FeaturesChanged += OnFeaturesChanged;

        // Re-fetch when the server says the skin catalog changed.
        // Retiring a preset (or deleting an affiliate with "keep skin",
        // which mints a legacy one) reloads the registry server-side, but
        // an already-open panel kept showing the old catalog until its
        // client reconnected.
        _connection.Pushed += OnSkinCatalogPushed;
    }

    private void OnFeaturesChanged()
    {
        OnPropertyChanged(nameof(ShowAnimatedUnlock));
        OnPropertyChanged(nameof(IsPresetSectionVisible));
        OnPropertyChanged(nameof(IsCustomSkinSectionVisible));
        UnlockCommand.NotifyCanExecuteChanged();
        BuyExtraSlotCommand.NotifyCanExecuteChanged();
    }

    /// <summary>
    /// SKIN_CATALOG_CHANGED carries no catalog data — each panel
    /// asks its own question, because the answer genuinely differs per
    /// player (retired presets are only listed to those who own them).
    /// </summary>
    private void OnSkinCatalogPushed(CompanionPush push)
    {
        // MY_SKINS_CHANGED too: an admin granting or revoking a preset
        // changes what this player owns, and the shop shows ownership.
        if (!string.Equals(push.Push, "SKIN_CATALOG_CHANGED", StringComparison.Ordinal) &&
            !string.Equals(push.Push, "MY_SKINS_CHANGED", StringComparison.Ordinal)) return;

        // Fires off the connection's receive thread, and RefreshAsync
        // touches bound collections.
        Dispatcher.UIThread.Post(() => { _ = RefreshAsync(); });
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state != ConnectionState.Authenticated) return;
        // Same off-thread hazard SkinsViewModel's own OnConnectionStateChanged
        // documents — ConnectionService.StateChanged fires from its
        // background connection-loop thread, and this page creates Brush
        // objects (swatch previews) reactively, which crashes if built off
        // the UI thread. Posting just the start of RefreshAsync fixes it.
        Dispatcher.UIThread.Post(() => _ = RefreshAsync());
    }

    [RelayCommand]
    private async Task RefreshAsync()
    {
        IsLoading = true;
        StatusText = string.Empty;
        try
        {
            var presetsResp = await _connection.ListSkinPresetsAsync();
            var mineResp = await _connection.GetMySkinsAsync();

            await Dispatcher.UIThread.InvokeAsync(() =>
            {
                _allPresets.Clear();
                Presets.Clear();
                if (presetsResp.Ok && presetsResp.Data?["presets"] is JsonArray presetArr)
                {
                    foreach (var node in presetArr)
                    {
                        if (node is not JsonObject obj) continue;
                        var id = obj["id"]?.GetValue<string>() ?? string.Empty;
                        var name = obj["name"]?.GetValue<string>() ?? id;
                        var price = obj["price"]?.GetValue<long>() ?? 0;
                        var owned = obj["owned"]?.GetValue<bool>() ?? false;
                        // animate the swatches — a preview of what the player would be buying
                        var anim = obj["animation"] as JsonObject;
                        var swatches = SkinFieldCatalog.SwatchesFrom(obj["colors"] as JsonObject, anim);
                        var legacy = obj["legacy"]?.GetValue<bool>() ?? false;
                        // Content-creator presets are never for sale — see
                        // AdminCreateContentCreator/handleAdminGrantCreatorSkin
                        // (mod_companion_server.cpp). They reach this
                        // response only when owned (same reasoning as
                        // legacy), but unlike legacy they must not be
                        // LISTED here at all, "Owned" tag or not — this
                        // page is buy-only, and there was never anything
                        // to buy. They're visible read-only on the
                        // separate Content Creator Skins page, and
                        // equippable from the Skins page once owned.
                        var isContentCreator = obj["isContentCreator"]?.GetValue<bool>() ?? false;
                        if (isContentCreator) continue;
                        _allPresets.Add(new SkinShopPresetRowViewModel(id, name, price, owned, swatches, this, legacy,
                            SkinFieldCatalog.HasAnimation(anim), obj["screenshot"]?.GetValue<string>()));
                    }
                }
                // Populates Presets from _allPresets, honouring whatever
                // search/filter the player already had set — a refresh
                // must not silently widen the list back out under them.
                ApplyFilter();

                if (mineResp.Ok && mineResp.Data is not null)
                {
                    CustomSkinsEnabled = mineResp.Data["customSkinsEnabled"]?.GetValue<bool>() ?? true;
                    CustomSkinsUnlocked = mineResp.Data["customSkinsUnlocked"]?.GetValue<bool>() ?? false;
                    UnlockCost = mineResp.Data["customSkinUnlockPointsCost"]?.GetValue<long>() ?? 0;
                    SlotCount = (int)(mineResp.Data["customSkinSlotCount"]?.GetValue<long>() ?? 0);
                    ExtraSlotCost = mineResp.Data["customSkinExtraSlotPointsCost"]?.GetValue<long>() ?? 0;
                    TotalCustomSlots = (int)(mineResp.Data["totalCustomSlots"]?.GetValue<long>() ?? 0);
                    MaxCustomSlots = (int)(mineResp.Data["maxCustomSlots"]?.GetValue<long>() ?? 0);

                    //
                    AnimatedSkinsAvailable = (mineResp.Data["animatedSkinsAvailable"]?.GetValue<bool>() ?? false) && FeatureOn("AnimatedSkins");
                    AnimatedSkinsUnlocked  = mineResp.Data["animatedSkinsUnlocked"]?.GetValue<bool>() ?? false;
                    AnimatedUnlockCost     = mineResp.Data["animatedSkinsUnlockPointsCost"]?.GetValue<long>() ?? 0;
                }
            });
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

    [RelayCommand(CanExecute = nameof(IsCustomSkinSectionVisible))]
    private async Task UnlockAsync()
    {
        IsUnlocking = true;
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.UnlockCustomSkinsAsync();
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "ALREADY_UNLOCKED" => "You've already unlocked custom skins.",
                    "CUSTOM_SKINS_DISABLED" => "Custom skins are currently disabled by an admin.",
                    "INSUFFICIENT_POINTS" => $"You need {UnlockCost} points to unlock custom skins.",
                    _ => "Couldn't unlock custom skins.",
                };
                return;
            }

            CustomSkinsUnlocked = true;
            TotalCustomSlots = SlotCount;
            StatusText = $"Unlocked! You have {SlotCount} custom skin slot(s) — edit them from the Skins page.";
            UnlockCompleted?.Invoke();
        }
        catch
        {
            StatusText = "Connection dropped while unlocking.";
        }
        finally
        {
            IsUnlocking = false;
        }
    }

    [RelayCommand(CanExecute = nameof(IsCustomSkinSectionVisible))]
    private async Task BuyExtraSlotAsync()
    {
        IsBuyingExtraSlot = true;
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.BuyCustomSkinSlotAsync();
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "CUSTOM_SKINS_NOT_UNLOCKED" => "Unlock custom skins first.",
                    "CUSTOM_SKINS_DISABLED" => "Custom skins are currently disabled by an admin.",
                    "MAX_SLOTS_REACHED" => "You already have the maximum number of custom skin slots.",
                    "INSUFFICIENT_POINTS" => $"You need {ExtraSlotCost} points for another slot.",
                    _ => "Couldn't buy a custom skin slot.",
                };
                return;
            }

            TotalCustomSlots = (int)(resp.Data?["totalCustomSlots"]?.GetValue<long>() ?? TotalCustomSlots);
            StatusText = "Bought a custom skin slot!";
            ExtraSlotPurchased?.Invoke();
        }
        catch
        {
            StatusText = "Connection dropped while buying.";
        }
        finally
        {
            IsBuyingExtraSlot = false;
        }
    }

    /// <summary>The one-time unlock. Admins never see it as locked (the server reports them unlocked).</summary>
    [RelayCommand]
    private async Task UnlockAnimatedAsync()
    {
        IsUnlockingAnimated = true;
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.UnlockAnimatedSkinsAsync();
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "ALREADY_UNLOCKED"    => "You've already unlocked animated skins.",
                    "INSUFFICIENT_POINTS" => $"You need {AnimatedUnlockCost} points to unlock animated skins.",
                    _                     => "Couldn't unlock animated skins.",
                };
                return;
            }

            AnimatedSkinsUnlocked = true;
            StatusText = "Unlocked! Animated presets will now move on your dino — switch it on or off from the Skins page.";
            UnlockCompleted?.Invoke();   // the Skins page refreshes on this, same as the custom-skin unlock
        }
        catch
        {
            StatusText = "Connection dropped while unlocking.";
        }
        finally
        {
            IsUnlockingAnimated = false;
        }
    }

    internal async Task BuyPresetAsync(SkinShopPresetRowViewModel row)
    {
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.BuySkinPresetAsync(row.Id);
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "ALREADY_OWNED" => "You already own this skin.",
                    "INSUFFICIENT_POINTS" => $"You need {row.Price} points for \"{row.Name}\".",
                    "PRESET_NOT_FOUND" => "That skin no longer exists — try refreshing.",
                    _ => "Couldn't buy that skin.",
                };
                return;
            }
            row.Owned = true;
            StatusText = $"Bought \"{row.Name}\"! Apply it from the Skins page.";
        }
        catch
        {
            StatusText = "Connection dropped while buying.";
        }
    }
}
