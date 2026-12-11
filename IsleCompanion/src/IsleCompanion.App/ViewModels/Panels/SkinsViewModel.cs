using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Text.Json.Nodes;
using System.Threading.Tasks;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// One preset the player already owns. Apply-only — see SkinsViewModel's
/// own doc comment for why buying happens on a separate page entirely.
/// </summary>
public sealed partial class OwnedPresetRowViewModel : ObservableObject
{
    private readonly SkinsViewModel _owner;

    public string Id { get; }
    public string Name { get; }
    public List<SkinSwatch> Swatches { get; }

    /// <summary>This preset has an animation on at least one colour field.</summary>
    public bool IsAnimated { get; }

    /// <summary>Optional picture of the skin on a dino, shown in addition to the swatches.</summary>
    public SkinScreenshotHolder Screenshot { get; }

    /// <summary>An animated preset the player can't animate yet — it applies, but shows its still colours. Re-evaluated by the owner after each refresh.</summary>
    public bool ShowLockedHint => IsAnimated && _owner.AnimatedSkinsAvailable && !_owner.AnimatedSkinsUnlocked;

    [ObservableProperty] private bool _isBusy;

    public OwnedPresetRowViewModel(string id, string name, List<SkinSwatch> swatches, SkinsViewModel owner, bool isAnimated = false, string? screenshotUrl = null)
    {
        Screenshot = new SkinScreenshotHolder(screenshotUrl);
        Id = id;
        Name = name;
        Swatches = swatches;
        IsAnimated = isAnimated;
        _owner = owner;
    }

    internal void RefreshLockedHint() => OnPropertyChanged(nameof(ShowLockedHint));

    [RelayCommand]
    private async Task Apply()
    {
        IsBusy = true;
        try { await _owner.ApplyPresetAsync(this); }
        finally { IsBusy = false; }
    }
}

/// <summary>
/// One custom-skin save slot — NOT its own editor (see SkinsViewModel's
/// own doc comment: there is exactly ONE shared color editor on this
/// page). A slot is just a named save target: "Load" copies this slot's
/// saved colors INTO the shared editor for editing; "Save Here" copies
/// the shared editor's CURRENT colors into this slot (overwriting
/// whatever was there); "Apply" writes this slot's saved colors straight
/// onto the player's live dino without touching the editor at all. An
/// unsaved slot shows an empty swatch row and has Load/Apply disabled —
/// there's nothing in it to load or apply yet.
/// </summary>
public sealed partial class CustomSkinSlotViewModel : ObservableObject
{
    private readonly SkinsViewModel _owner;

    public int Index { get; }
    public string SlotTitle => $"Slot {Index + 1}";

    [ObservableProperty] private bool _saved;
    [ObservableProperty] private string _shareCode = string.Empty;
    [ObservableProperty] private List<SkinSwatch> _swatches = new();
    [ObservableProperty] private bool _isSaving;
    [ObservableProperty] private bool _isApplying;

    // Colors kept here (not just swatches) so LoadIntoEditor has something
    // to actually copy into the shared editor's fields.
    private SkinColors _colors = new();

    // This slot's player-made animation, as the server sent it (null / empty = a plain static skin).
    // Kept so "Load into Editor" can bring it into the animation editor, and so a save that doesn't send an
    // animation (animated skins not unlocked) leaves what the slot has alone.
    private JsonObject? _animation;
    public JsonObject? Animation => _animation;
    [ObservableProperty] private bool _isAnimated;

    public bool HasShareCode => !string.IsNullOrEmpty(ShareCode);

    partial void OnShareCodeChanged(string value) => OnPropertyChanged(nameof(HasShareCode));
    partial void OnSavedChanged(bool value)
    {
        LoadCommand.NotifyCanExecuteChanged();
        ApplyCommand.NotifyCanExecuteChanged();
        ClearCommand.NotifyCanExecuteChanged();
    }

    public CustomSkinSlotViewModel(int index, SkinsViewModel owner)
    {
        Index = index;
        _owner = owner;
    }

    public void LoadFrom(bool saved, JsonObject? colorsObj, string shareCode, JsonObject? animation = null)
    {
        Saved = saved;
        ShareCode = shareCode;
        _colors = saved ? SkinColors.FromJson(colorsObj) : new SkinColors();
        _animation = saved && SkinFieldCatalog.HasAnimation(animation) ? animation : null;
        IsAnimated = _animation is not null;
        // animated swatches move only while this player actually has animation unlocked and on
        Swatches = saved ? SkinFieldCatalog.SwatchesFrom(colorsObj, _animation, () => _owner.AnimationPlays) : new List<SkinSwatch>();
    }

    /// <summary>Called by SaveHere after a successful save — updates this slot's own display state to match what was just written, without a full page refresh.</summary>
    public void UpdateAfterSave(SkinColors colors, string shareCode, JsonObject? animation)
    {
        Saved = true;
        _colors = colors;
        ShareCode = shareCode;
        _animation = SkinFieldCatalog.HasAnimation(animation) ? animation : null;
        IsAnimated = _animation is not null;
        Swatches = SkinFieldCatalog.SwatchesFrom(colors.ToJsonObject(), _animation, () => _owner.AnimationPlays);
    }

    /// <summary>Called by Clear after a successful clear — resets this slot's own display state back to empty, without a full page refresh. Deliberately does NOT touch the shared editor's current contents — clearing a slot is not the same as clearing the editor.</summary>
    public void UpdateAfterClear()
    {
        Saved = false;
        ShareCode = string.Empty;
        _colors = new SkinColors();
        _animation = null;
        IsAnimated = false;
        Swatches = new List<SkinSwatch>();
    }

    private bool CanLoad() => Saved;

    [RelayCommand(CanExecute = nameof(CanLoad))]
    private void Load() => _owner.LoadSlotIntoEditor(_colors, _animation);

    [RelayCommand]
    private async Task SaveHere()
    {
        IsSaving = true;
        try { await _owner.SaveEditorToSlotAsync(this); }
        finally { IsSaving = false; }
    }

    private bool CanApply() => Saved;

    [RelayCommand(CanExecute = nameof(CanApply))]
    private async Task Apply()
    {
        IsApplying = true;
        try { await _owner.ApplySlotAsync(this); }
        finally { IsApplying = false; }
    }

    [ObservableProperty] private bool _isClearing;

    private bool CanClear() => Saved;

    [RelayCommand(CanExecute = nameof(CanClear))]
    private async Task Clear()
    {
        IsClearing = true;
        try { await _owner.ClearSlotAsync(this); }
        finally { IsClearing = false; }
    }
}

/// <summary>
/// The Skins page — APPLY-ONLY (owned presets + the custom skin slots),
/// while buying/unlocking anything skin-related lives entirely on the
/// separate SkinShopViewModel/SkinShopView, reached from the Point Shop's
/// "Skins" card. As specified: "The skin shop should be only
/// for buying and not for selecting" — this page is the mirror image,
/// selecting/applying only, never buying.
///
/// Custom skins: back to a one-time UNLOCK (SkinShopViewModel's
/// UnlockAsync) that grants a fixed number of save slots — this page
/// shows an unlock prompt instead of the editor/slots if
/// CustomSkinsUnlocked is false. There is exactly ONE shared color editor
/// (EditorFields, 10 Avalonia.Controls.ColorPicker-bound fields) — NOT one
/// per slot. A slot is a save target you Load from or Save to; the editor
/// itself has no "owning" slot and keeps whatever was last loaded/edited
/// even after switching which slot you're about to save into.
///
/// Still applies onto the player's CURRENTLY LIVE dino, no respawn. Two
/// per-player toggles (ReapplyOnLogin/ReapplyOnRespawn) can bring the
/// active skin back automatically instead — see mod_dino_skins.h
/// for the mechanism (piggybacks on the server's existing heartbeat poll,
/// not a new loop). Saved to the server the moment either toggle changes
/// (SET_SKIN_REAPPLY_PREFS), same "fire on property change" shape as a
/// settings checkbox anywhere else in this app.
/// </summary>
public sealed partial class SkinsViewModel : PanelViewModelBase
{
    public override string Title => "Skins";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "Skins" };
    public override string IconKey => "TshirtCrew";

    private readonly ConnectionService _connection;

    public ObservableCollection<OwnedPresetRowViewModel> OwnedPresets { get; } = new();
    public ObservableCollection<CustomSkinSlotViewModel> CustomSlots { get; } = new();

    // The ONE shared editor — see this class's own doc comment.
    public ObservableCollection<SkinColorFieldViewModel> EditorFields { get; } = new(
        Array.ConvertAll(SkinFieldCatalog.Fields, f => new SkinColorFieldViewModel(f.JsonKey, f.Label)));

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private string _statusText = string.Empty;
    [ObservableProperty] private bool _customSkinsEnabled = true;
    [ObservableProperty] private bool _customSkinsUnlocked;
    [ObservableProperty] private string _importCode = string.Empty;

    // auto-reapply toggles — see mod_dino_skins.h for the
    // underlying mechanism. Guarded by _suppressReapplyPrefsSave while
    // RefreshAsync populates these FROM the server, so loading the page
    // doesn't immediately fire a redundant SET_SKIN_REAPPLY_PREFS back at
    // it — only an actual user toggle should send an update.
    private bool _suppressReapplyPrefsSave;
    [ObservableProperty] private bool _reapplyOnLogin;
    [ObservableProperty] private bool _reapplyOnRespawn;

    // A separate one-time unlock (bought in the Skin Shop) plus the player's own on/off.
    // AnimatedSkinsAvailable = the server has the feature on AND this app's feature state agrees; when false
    // none of this is shown. Same "don't echo server values back" guard as the reapply toggles.
    private bool _suppressAnimationSave;
    [ObservableProperty] private bool _animatedSkinsAvailable;
    [ObservableProperty] private bool _animatedSkinsUnlocked;
    [ObservableProperty] private bool _animationEnabled = true;
    [ObservableProperty] private long _animatedSkinsUnlockCost;

    /// <summary>Whether animated presets actually move for this player right now. Read lazily by every animated swatch on each preview tick, so flipping the switch takes effect at once.</summary>
    public bool AnimationPlays => AnimatedSkinsAvailable && AnimatedSkinsUnlocked && AnimationEnabled;

    private bool FeatureOn(string name) => !_connection.Features.TryGetValue(name, out var v) || v; // fail open, same as PanelViewModelBase.ApplyFeatureState

    /// <summary>
    /// The animation editor for the shared custom-skin editor — one per-field animation layered
    /// over EditorFields' still colours, saved into the slot together with them. Player-made animations are held to
    /// the colour limit the server reports (default 5 per field; admins get far more), applied in RefreshAsync.
    /// </summary>
    public SkinAnimationEditorViewModel Animation { get; private set; } = null!;

    /// <summary>Player-made animations need the separate animated-skins unlock (admins are reported unlocked). Without it the editor shows a pointer to the Skin Shop instead.</summary>
    public bool CanAuthorAnimation => AnimatedSkinsAvailable && AnimatedSkinsUnlocked;
    public bool ShowAnimationLockedHint => AnimatedSkinsAvailable && !AnimatedSkinsUnlocked;

    partial void OnAnimatedSkinsAvailableChanged(bool value)
    {
        OnPropertyChanged(nameof(AnimationPlays));
        OnPropertyChanged(nameof(CanAuthorAnimation));
        OnPropertyChanged(nameof(ShowAnimationLockedHint));
    }
    partial void OnAnimatedSkinsUnlockedChanged(bool value)
    {
        OnPropertyChanged(nameof(AnimationPlays));
        OnPropertyChanged(nameof(CanAuthorAnimation));
        OnPropertyChanged(nameof(ShowAnimationLockedHint));
    }
    partial void OnAnimationEnabledChanged(bool value)
    {
        OnPropertyChanged(nameof(AnimationPlays));
        _ = SaveAnimationEnabledAsync();
    }

    private async Task SaveAnimationEnabledAsync()
    {
        if (_suppressAnimationSave) return;
        try
        {
            var resp = await _connection.SetAnimationEnabledAsync(AnimationEnabled);
            if (!resp.Ok)
                StatusText = resp.Error == "ANIMATED_SKINS_NOT_UNLOCKED"
                    ? "Unlock animated skins in the Skin Shop first."
                    : "Couldn't change that setting.";
        }
        catch { StatusText = "Connection dropped while saving your preference."; }
    }

    public bool HasNoOwnedPresets => !IsLoading && OwnedPresets.Count == 0;

    // no Back button here: Skins has its own
    // permanent sidebar entry under "Dino Stuff" (unlike Skin Shop /
    // Content Creator Skins, which are reached only via the Point Shop and
    // have no sidebar entry of their own), so it doesn't need one. That was
    // wired here by mistake; moved to SkinShopViewModel instead.

    partial void OnIsLoadingChanged(bool value) => OnPropertyChanged(nameof(HasNoOwnedPresets));
    partial void OnReapplyOnLoginChanged(bool value) => _ = SaveReapplyPrefsAsync();
    partial void OnReapplyOnRespawnChanged(bool value) => _ = SaveReapplyPrefsAsync();

    private async Task SaveReapplyPrefsAsync()
    {
        if (_suppressReapplyPrefsSave) return;
        try { await _connection.SetSkinReapplyPrefsAsync(ReapplyOnLogin, ReapplyOnRespawn); }
        catch { StatusText = "Connection dropped while saving your preference."; }
    }

    public SkinsViewModel(ConnectionService connection)
    {
        _connection = connection;
        // 5 until the server says otherwise (RefreshAsync sets the real per-user limit).
        Animation = new SkinAnimationEditorViewModel(EditorFields, maxColors: 5);
        _connection.StateChanged += OnConnectionStateChanged;

        // An admin granting or revoking a preset, or the custom-skin
        // unlock, changed nothing visible here until the app was
        // restarted — nothing told this panel its own entitlements had
        // moved. SKIN_CATALOG_CHANGED covers the catalog itself (a preset
        // retired or restored), MY_SKINS_CHANGED covers this player's
        // ownership of it.
        _connection.Pushed += OnSkinsPushed;
    }

    private void OnSkinsPushed(CompanionPush push)
    {
        if (!string.Equals(push.Push, "MY_SKINS_CHANGED", StringComparison.Ordinal) &&
            !string.Equals(push.Push, "SKIN_CATALOG_CHANGED", StringComparison.Ordinal)) return;

        // Off the connection's receive thread; RefreshAsync touches bound
        // collections.
        Dispatcher.UIThread.Post(() => { _ = RefreshAsync(); });
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state != ConnectionState.Authenticated) return;
        // Same off-thread hazard documented on every other Point Shop
        // panel — ConnectionService.StateChanged fires
        // from its background connection-loop thread; this page creates
        // Brush objects (swatch previews) reactively, which crashes if
        // built off the UI thread. Posting just the start of RefreshAsync
        // fixes it — see SkinShopViewModel's identical comment.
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
                OwnedPresets.Clear();
                if (presetsResp.Ok && presetsResp.Data?["presets"] is JsonArray presetArr)
                {
                    foreach (var node in presetArr)
                    {
                        if (node is not JsonObject obj) continue;
                        // Owned-only filter — see this class's own doc comment.
                        if (obj["owned"]?.GetValue<bool>() != true) continue;

                        var id = obj["id"]?.GetValue<string>() ?? string.Empty;
                        var name = obj["name"]?.GetValue<string>() ?? id;
                        // animate only while this player actually has it unlocked and switched on
                        var anim = obj["animation"] as JsonObject;
                        var swatches = SkinFieldCatalog.SwatchesFrom(obj["colors"] as JsonObject, anim, () => AnimationPlays);
                        OwnedPresets.Add(new OwnedPresetRowViewModel(id, name, swatches, this, SkinFieldCatalog.HasAnimation(anim), obj["screenshot"]?.GetValue<string>()));
                    }
                }
                OnPropertyChanged(nameof(HasNoOwnedPresets));

                CustomSlots.Clear();
                if (mineResp.Ok && mineResp.Data is not null)
                {
                    CustomSkinsEnabled = mineResp.Data["customSkinsEnabled"]?.GetValue<bool>() ?? true;
                    CustomSkinsUnlocked = mineResp.Data["customSkinsUnlocked"]?.GetValue<bool>() ?? false;

                    // Suppress the toggle-changed handlers while setting
                    // these FROM the server — otherwise populating them
                    // here would immediately fire a redundant
                    // SET_SKIN_REAPPLY_PREFS write-back for values that
                    // just came from the server in the first place.
                    _suppressReapplyPrefsSave = true;
                    ReapplyOnLogin = mineResp.Data["reapplyOnLogin"]?.GetValue<bool>() ?? false;
                    ReapplyOnRespawn = mineResp.Data["reapplyOnRespawn"]?.GetValue<bool>() ?? false;
                    _suppressReapplyPrefsSave = false;

                    //
                    AnimatedSkinsAvailable = (mineResp.Data["animatedSkinsAvailable"]?.GetValue<bool>() ?? false) && FeatureOn("AnimatedSkins");
                    AnimatedSkinsUnlocked  = mineResp.Data["animatedSkinsUnlocked"]?.GetValue<bool>() ?? false;
                    AnimatedSkinsUnlockCost = mineResp.Data["animatedSkinsUnlockPointsCost"]?.GetValue<long>() ?? 0;
                    Animation.SetMaxColors((int)(mineResp.Data["animatedSkinMaxColors"]?.GetValue<long>() ?? 5));
                    _suppressAnimationSave = true;
                    AnimationEnabled = mineResp.Data["animationEnabled"]?.GetValue<bool>() ?? true;
                    _suppressAnimationSave = false;
                    foreach (var row in OwnedPresets) row.RefreshLockedHint();

                    if (mineResp.Data["customSlots"] is JsonArray slotArr)
                    {
                        foreach (var node in slotArr)
                        {
                            if (node is not JsonObject obj) continue;
                            int index = (int)(obj["index"]?.GetValue<long>() ?? CustomSlots.Count);
                            bool saved = obj["saved"]?.GetValue<bool>() ?? false;
                            var slot = new CustomSkinSlotViewModel(index, this);
                            slot.LoadFrom(saved, obj["colors"] as JsonObject, obj["shareCode"]?.GetValue<string>() ?? string.Empty,
                                obj["animation"] as JsonObject);
                            CustomSlots.Add(slot);
                        }
                    }
                }
            });
        }
        catch (Exception ex)
        {
            // This was a bare catch reporting every failure as a
            // dropped connection. A client-side exception after a
            // SUCCESSFUL server call therefore looked like a network
            // problem — which is exactly what happened with the swatch
            // brushes: the skin saved, the UI update threw, and the
            // message sent the investigation to the server.
            //
            // Still caught, because a panel should not take the app
            // down. But logged, and no longer claiming to know the
            // cause.
            AppLogger.Warn("[Skins] Unexpected failure while loading skins", ex);
            StatusText = "Something went wrong while loading skins — check the log.";
        }
        finally
        {
            IsLoading = false;
        }
    }

    internal async Task ApplyPresetAsync(OwnedPresetRowViewModel row)
    {
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.ApplySkinAsync("preset", presetId: row.Id);
            StatusText = DescribeApplyResult(resp, row.Name);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[Skins] Unexpected failure while applying", ex);
            StatusText = "Something went wrong while applying — check the log.";
        }
    }

    /// <summary>Copies a saved slot's colors into the shared editor — called by CustomSkinSlotViewModel.Load.</summary>
    internal void LoadSlotIntoEditor(SkinColors colors, JsonObject? animation = null)
    {
        colors.CopyInto(EditorFields);
        Animation.LoadFrom(animation);   // null = a static slot: clears the animation editor
        StatusText = "Loaded into the editor below.";
    }

    /// <summary>Builds the exact 10-key {"maleDisplayColor":{"r":..,"g":..,"b":..,"a":1},...} shape mod_dino_skins.cpp's ParseSkinColorsJson expects, from the SHARED editor's current colors (not from any particular slot).</summary>
    private string BuildEditorColorsJson()
    {
        var obj = new JsonObject();
        foreach (var field in EditorFields)
        {
            var (r, g, b) = SkinColorFieldViewModel.ColorToDoubleRgb(field.Color);
            obj[field.JsonKey] = new JsonObject { ["r"] = r, ["g"] = g, ["b"] = b, ["a"] = 1.0 };
        }
        return obj.ToJsonString();
    }

    internal async Task SaveEditorToSlotAsync(CustomSkinSlotViewModel slot)
    {
        StatusText = string.Empty;
        try
        {
            var json = BuildEditorColorsJson();

            // Sent only when this player can author one (unlocked, or admin): "" removes the slot's
            // animation, otherwise the editor's JSON. Not sent at all otherwise, so a slot that already has an animation
            // keeps it instead of tripping ANIMATED_SKINS_NOT_UNLOCKED.
            string? animationJson = CanAuthorAnimation ? Animation.BuildJson() : null;

            // Every stage of this, because two rounds of reasoning about
            // where it breaks have now been wrong. This says whether the
            // editor had fields at all, what was sent, what came back, and
            // whether the local update threw — so one attempt settles it
            // instead of another round of inference.
            AppLogger.Info($"[Skins] Save slot {slot.Index}: {EditorFields.Count} editor field(s), " +
                           $"payload {json.Length} chars: {json}");

            var resp = await _connection.SaveCustomSkinAsync(slot.Index, json, animationJson);

            AppLogger.Info($"[Skins] Save slot {slot.Index} response: ok={resp.Ok} " +
                           $"error='{resp.Error ?? "(none)"}' data={resp.Data?.ToJsonString() ?? "(null)"}");

            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "CUSTOM_SKINS_DISABLED" => "Custom skins are currently disabled by an admin.",
                    "CUSTOM_SKINS_NOT_UNLOCKED" => "Unlock custom skins from the Skin Shop first.",
                    "SLOT_OUT_OF_RANGE" => "That slot isn't available — try refreshing.",
                    "BAD_REQUEST" => "Something went wrong building your skin — try again.",
                    "TOO_SIMILAR_TO_PRESET" => "That color combination is too close to an existing shop preset — try adjusting it.",
                    "TOO_SIMILAR_TO_AFFILIATE_SKIN" => "That color combination is too close to a content creator's skin — try adjusting it.",
                    "ANIMATED_SKINS_NOT_UNLOCKED" => "Unlock animated skins in the Skin Shop to save an animation.",
                    "ANIMATED_SKINS_DISABLED" => "Animated skins are currently turned off on this server.",
                    "ANIMATION_COLORS" => $"Each animation needs between 2 and {Animation.Fields[0].MaxColors} colours.",
                    "ANIMATION_TYPE" => "That animation type isn't known to this server.",
                    "ANIMATION_DURATION" => "An animation's loop must be between 0.5 seconds and 10 minutes.",
                    "ANIMATION_FIELD" or "BAD_ANIMATION" => "The server couldn't read that animation — try re-adding it.",
                    _ => "Couldn't save that slot.",
                };
                return;
            }

            var shareCode = resp.Data?["shareCode"]?.GetValue<string>() ?? string.Empty;

            // Marshalled: UpdateAfterSave rebuilds the swatch list, and this
            // continuation is on the socket thread. The brushes themselves
            // are immutable now, but the ObservableCollection it assigns to
            // is bound, and mutating bound state off the UI thread is the
            // same class of bug wearing a different hat.
            await Dispatcher.UIThread.InvokeAsync(() =>
            {
                // The animation as just saved: the editor's, if one was sent; otherwise whatever the slot already had.
                JsonObject? savedAnimation = animationJson is null ? slot.Animation
                    : (animationJson.Length == 0 ? null : JsonNode.Parse(animationJson) as JsonObject);
                slot.UpdateAfterSave(SkinColors.FromEditorJson(json), shareCode, savedAnimation);
                StatusText = $"Saved {slot.SlotTitle}!";
            });

            AppLogger.Info($"[Skins] Save slot {slot.Index} applied locally (shareCode='{shareCode}').");
        }
        catch (Exception ex)
        {
            // This was a bare catch reporting every failure as a
            // dropped connection. A client-side exception after a
            // SUCCESSFUL server call therefore looked like a network
            // problem — which is exactly what happened with the swatch
            // brushes: the skin saved, the UI update threw, and the
            // message sent the investigation to the server.
            //
            // Still caught, because a panel should not take the app
            // down. But logged, and no longer claiming to know the
            // cause.
            AppLogger.Warn("[Skins] Unexpected failure while saving", ex);
            StatusText = "Something went wrong while saving — check the log.";
        }
    }

    internal async Task ClearSlotAsync(CustomSkinSlotViewModel slot)
    {
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.ClearCustomSkinAsync(slot.Index);
            if (!resp.Ok)
            {
                StatusText = resp.Error switch
                {
                    "SLOT_OUT_OF_RANGE" => "That slot isn't available — try refreshing.",
                    _ => "Couldn't clear that slot.",
                };
                return;
            }

            slot.UpdateAfterClear();
            StatusText = $"Cleared {slot.SlotTitle}.";
        }
        catch (Exception ex)
        {
            // This was a bare catch reporting every failure as a
            // dropped connection. A client-side exception after a
            // SUCCESSFUL server call therefore looked like a network
            // problem — which is exactly what happened with the swatch
            // brushes: the skin saved, the UI update threw, and the
            // message sent the investigation to the server.
            //
            // Still caught, because a panel should not take the app
            // down. But logged, and no longer claiming to know the
            // cause.
            AppLogger.Warn("[Skins] Unexpected failure while clearing", ex);
            StatusText = "Something went wrong while clearing — check the log.";
        }
    }

    internal async Task ApplySlotAsync(CustomSkinSlotViewModel slot)
    {
        StatusText = string.Empty;
        try
        {
            var resp = await _connection.ApplySkinAsync("custom", slotIndex: slot.Index);
            StatusText = DescribeApplyResult(resp, slot.SlotTitle);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[Skins] Unexpected failure while applying", ex);
            StatusText = "Something went wrong while applying — check the log.";
        }
    }

    [RelayCommand]
    private void ImportFromCode()
    {
        if (!ShareCodeDecoder.TryDecode(ImportCode, out var colors))
        {
            StatusText = "That code doesn't look right — check it and try again.";
            return;
        }
        for (int i = 0; i < EditorFields.Count && i < colors.Length; i++)
            EditorFields[i].Color = colors[i];
        StatusText = "Imported into the editor below — Save it to a slot to keep it.";
    }

    private static string DescribeApplyResult(CompanionResponse resp, string? name)
    {
        if (resp.Ok)
            return name is null ? "Applied to your current dino!" : $"Applied \"{name}\" to your current dino!";

        return resp.Error switch
        {
            "PLAYER_OFFLINE" or "NO_ACTIVE_DINO" => "You need a live dino in-game to apply a skin.",
            "NOT_OWNED" => "You don't own that skin.",
            "CUSTOM_SKINS_DISABLED" => "Custom skins are currently disabled by an admin.",
            "CUSTOM_SKINS_NOT_UNLOCKED" => "Unlock custom skins from the Skin Shop first.",
            "PRESET_NOT_FOUND" => "That skin no longer exists — try refreshing.",
            "TOO_SIMILAR_TO_PRESET" => "That color combination is too close to an existing shop preset.",
            "TOO_SIMILAR_TO_AFFILIATE_SKIN" => "That color combination is too close to a content creator's skin.",
            "NOT_CONFIGURED" => "The server isn't set up to apply skins yet — let an admin know.",
            _ => "Couldn't apply that skin.",
        };
    }
}
