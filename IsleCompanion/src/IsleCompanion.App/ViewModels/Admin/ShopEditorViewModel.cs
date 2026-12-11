using System.Collections.Generic;
using System;
using System.Collections.ObjectModel;
using System.Linq;
using System.Text.Json.Nodes;
using System.Threading.Tasks;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using Avalonia.Threading;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;
using IsleCompanion.App.ViewModels.Panels;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// the Point Shop's skin presets, editable from the
/// app instead of by hand-authoring .ini files under `skin_presets\`.
///
/// SkinPresetRegistry::AdminCreate/AdminUpdate/AdminDelete have been correct
/// since the Skins feature shipped and had no command surface at all. This
/// panel plus ADMIN_CREATE/UPDATE/DELETE_SKIN_PRESET is that surface; the
/// registry still owns file naming, sanitisation and disk writes, so nothing
/// here re-implements any of it.
///
/// Listing reuses LIST_SKIN_PRESETS rather than adding an admin-only list
/// command. It already returns id/name/price/colors, and it already filters
/// out the seeded "example" template — which is exactly what an editor
/// wants, since that row is reserved and can't be edited into a real preset
/// anyway (the server rejects the status).
///
/// The colour editor is the same SkinColorFieldViewModel/SkinFieldCatalog
/// pair the Skins page and AdminContentCreatorsViewModel both use. Three
/// panels editing ten colours is exactly the case for sharing one widget
/// rather than growing a third.
/// </summary>
public sealed partial class ShopEditorViewModel : PanelViewModelBase
{
    public override string Title => "Shop Editor";
    // This panel edits the skin-preset CATALOG
    // (ADMIN_CREATE/UPDATE/DELETE/LIST_SKIN_PRESET), gated server-side on
    // Skins, not PointShop — an admin should be able to prepare/edit
    // presets even while purchases are temporarily off. PointShop was
    // wrong here; found auditing after the project owner caught the Admin
    // Restore "Save as Gift" gap.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "Skins" };
    public override string IconKey => "CartOutline";
    public override bool AdminOnly => true;

    private readonly ConnectionService _connection;

    public ObservableCollection<ShopPresetRowViewModel> Presets { get; } = new();
    /// <summary>
    /// Retired presets, listed separately with a Restore instead of a
    /// Retire button.
    ///
    /// They arrive through the same LIST_SKIN_PRESETS the shop uses, which
    /// includes a retired preset when the CALLER owns it — so an admin who
    /// had bought one saw it sitting in the editable list looking perfectly
    /// normal. Splitting on the payload's `legacy` flag is what makes
    /// "retired" visible rather than just true.
    /// </summary>
    public ObservableCollection<ShopPresetRowViewModel> RetiredPresets { get; } = new();

    public bool HasRetired => RetiredPresets.Count > 0;

    /// <summary>
    /// Off by default. Content-creator-minted presets
    /// (skins\Content_Creators\ — see AdminCreateContentCreator in
    /// mod_dino_skins.h) aren't shop items and were never meant to clutter
    /// this editor — they're managed from the Content Creators panel
    /// instead. But an admin occasionally does need to fix one directly
    /// (a bad mint, a color that needs a manual nudge), so they're hidden
    /// rather than excluded outright: flip this on to see and edit them
    /// here too. Filters the already-fetched list rather than re-querying
    /// the server, since LIST_SKIN_PRESETS's admin response always
    /// includes them (isContentCreator flag) regardless of this toggle.
    /// </summary>
    [ObservableProperty] private bool _showContentCreatorSkins;

    partial void OnShowContentCreatorSkinsChanged(bool value) => ApplyFilter();

    /// <summary>Every row LIST_SKIN_PRESETS returned, before ShowContentCreatorSkins filters it into Presets/RetiredPresets.</summary>
    private System.Collections.Generic.List<ShopPresetRowViewModel> _allRows = new();

    // ── Form ────────────────────────────────────────────────────────────

    [ObservableProperty] private string _formFileName = string.Empty;
    [ObservableProperty] private string _formName = string.Empty;
    [ObservableProperty] private long _formPrice;
    /// <summary>Upload-or-paste-a-link control for this preset's optional picture (shared with the Content Creators editor).</summary>
    public ScreenshotPickerViewModel Screenshot { get; }

    public ObservableCollection<SkinColorFieldViewModel> EditorFields { get; } = new(
        Array.ConvertAll(SkinFieldCatalog.Fields, f => new SkinColorFieldViewModel(f.JsonKey, f.Label)));

    /// <summary>
    /// Per-field animation, layered over EditorFields' static colours (which stay the
    /// skin's normal look — what shows with animation off or not unlocked). Admin-authored presets have no
    /// colour limit, so this uses the server's safety bound of 32 steps per field.
    /// </summary>
    public SkinAnimationEditorViewModel Animation { get; }

    /// <summary>
    /// Null when creating, the original file name when editing.
    ///
    /// fileName is how the server locates the record to overwrite, so it is
    /// locked while editing — changing it would quietly create a second
    /// preset rather than rename the first. Same rule, and the same reason,
    /// as AdminContentCreatorsViewModel.IsFileNameEditable.
    /// </summary>
    private string? _editingOriginalFileName;
    public bool IsFileNameEditable => _editingOriginalFileName is null;
    public string FormTitle => _editingOriginalFileName is null ? "New preset" : $"Editing {_editingOriginalFileName}";

    [ObservableProperty] private bool _isBusy;
    [ObservableProperty] private string _statusText = string.Empty;

    public ShopEditorViewModel(ConnectionService connection)
    {
        _connection = connection;
        Animation = new SkinAnimationEditorViewModel(EditorFields, maxColors: 32);
        Screenshot = new ScreenshotPickerViewModel(connection);
        _connection.StateChanged += OnConnectionStateChanged;

        // Re-fetch when the server says the skin catalog changed.
        // Retiring a preset (or deleting an affiliate with "keep skin",
        // which mints a legacy one) reloads the registry server-side, but
        // an already-open panel kept showing the old catalog until its
        // client reconnected.
        _connection.Pushed += OnSkinCatalogPushed;
    }

    /// <summary>
    /// SKIN_CATALOG_CHANGED carries no catalog data — each panel
    /// asks its own question, because the answer genuinely differs per
    /// player (retired presets are only listed to those who own them).
    /// </summary>
    private void OnSkinCatalogPushed(CompanionPush push)
    {
        if (!string.Equals(push.Push, "SKIN_CATALOG_CHANGED", StringComparison.Ordinal)) return;

        // Fires off the connection's receive thread, and RefreshAsync
        // touches bound collections.
        Dispatcher.UIThread.Post(() => { _ = RefreshAsync(); });
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state == ConnectionState.Authenticated) _ = RefreshAsync();
    }

    [RelayCommand]
    public async Task RefreshAsync()
    {
        if (_connection.State != ConnectionState.Authenticated) return;

        CompanionResponse resp;
        try { resp = await _connection.AdminListSkinPresetsAsync().ConfigureAwait(false); }
        catch (Exception ex)
        {
            AppLogger.Warn("[ShopEditor] Listing presets failed", ex);
            Dispatcher.UIThread.Post(() => StatusText = "Couldn't load presets — check the log.");
            return;
        }

        var rows = new System.Collections.Generic.List<ShopPresetRowViewModel>();
        if (resp.Ok && resp.Data?["presets"] is JsonArray arr)
        {
            foreach (var node in arr)
            {
                if (node is not JsonObject o) continue;
                rows.Add(new ShopPresetRowViewModel(
                    this,
                    o["id"]?.GetValue<string>() ?? string.Empty,
                    o["name"]?.GetValue<string>() ?? string.Empty,
                    o["price"]?.GetValue<long>() ?? 0,
                    o["colors"] as JsonObject,
                    o["legacy"]?.GetValue<bool>() ?? false,
                    o["isContentCreator"]?.GetValue<bool>() ?? false,
                    o["animation"] as JsonObject,
                    o["screenshot"]?.GetValue<string>()));
            }
        }

        // Bound collection, and this continuation is off the UI thread.
        Dispatcher.UIThread.Post(() =>
        {
            _allRows = rows;
            ApplyFilter();
        });
    }

    /// <summary>
    /// (Re)populates Presets/RetiredPresets from _allRows, applying
    /// ShowContentCreatorSkins. Split out of RefreshAsync so the toggle can
    /// re-filter without a round trip — LIST_SKIN_PRESETS already sent
    /// everything, filtering it again server-side would just be slower.
    /// </summary>
    private void ApplyFilter()
    {
        Presets.Clear();
        RetiredPresets.Clear();
        foreach (var r in _allRows)
        {
            if (r.IsContentCreator && !ShowContentCreatorSkins) continue;
            if (r.IsLegacy) RetiredPresets.Add(r);
            else Presets.Add(r);
        }
        OnPropertyChanged(nameof(HasRetired));
        StatusText = Presets.Count == 0 ? "No presets in the shop." : $"{Presets.Count} preset(s) in the shop.";
    }

    /// <summary>Clears the form back to a new, empty preset.</summary>
    [RelayCommand]
    private void NewPreset()
    {
        _editingOriginalFileName = null;
        FormFileName = string.Empty;
        FormName = string.Empty;
        FormPrice = 0;
        Screenshot.Clear();
        foreach (var f in EditorFields) f.Color = Avalonia.Media.Colors.Black;
        Animation.Clear();
        StatusText = string.Empty;
        OnPropertyChanged(nameof(IsFileNameEditable));
        OnPropertyChanged(nameof(FormTitle));
    }

    internal void LoadIntoForm(ShopPresetRowViewModel row)
    {
        _editingOriginalFileName = row.FileName;
        FormFileName = row.FileName;
        FormName = row.Name;
        FormPrice = row.Price;
        Screenshot.Load(row.ScreenshotUrl);
        foreach (var f in EditorFields) f.LoadFrom(row.Colors?[f.JsonKey]);
        Animation.LoadFrom(row.Animation);
        StatusText = $"Editing {row.FileName}.";
        OnPropertyChanged(nameof(IsFileNameEditable));
        OnPropertyChanged(nameof(FormTitle));
    }

    [RelayCommand]
    private async Task SaveAsync()
    {
        if (string.IsNullOrWhiteSpace(FormFileName))
        {
            StatusText = "A file name is required — it's how the preset is identified on disk.";
            return;
        }

        var fields = new SkinPresetEditFields
        {
            FileName   = FormFileName.Trim(),
            Name       = FormName,
            Price      = FormPrice,
            // Always "" — never "example". That status is reserved for the
            // seeded template and the server rejects it, so there is no
            // reason to offer it as a choice and every reason not to.
            Status     = string.Empty,
            ColorsJson = SkinFieldCatalog.BuildColorsJson(EditorFields),
            // "" when no field is animated — which on an update REMOVES the animation the preset had. Always
            // sent (never null) so what the editor shows is what gets saved.
            AnimationJson = Animation.BuildJson(),
            // Always sent (never null), "" included, so clearing the box removes the screenshot - same rule as AnimationJson.
            ScreenshotUrl = (Screenshot.Url ?? string.Empty).Trim(),
        };

        IsBusy = true;
        try
        {
            var resp = _editingOriginalFileName is null
                ? await _connection.AdminCreateSkinPresetAsync(fields).ConfigureAwait(false)
                : await _connection.AdminUpdateSkinPresetAsync(fields).ConfigureAwait(false);

            if (!resp.Ok)
            {
                var msg = resp.Error switch
                {
                    "NOT_ADMIN"        => "You're not an admin on this server.",
                    "BAD_REQUEST"      => "The server couldn't read that preset — check the file name.",
                    "STATUS_RESERVED"  => "That status is reserved for the seeded template.",
                    "PRESET_NOT_FOUND" => "That preset no longer exists — refresh and try again.",
                    "CREATE_FAILED"    => "The server couldn't write that preset file.",
                    "UPDATE_FAILED"    => "The server couldn't update that preset file.",
                    "BAD_ANIMATION"        => "The server couldn't read that animation — try re-adding it.",
                    "ANIMATION_TYPE"       => "That animation type isn't known to this server.",
                    "ANIMATION_COLORS"     => "An animation needs at least 2 colours (and no more than the server allows).",
                    "ANIMATION_DURATION"   => "An animation's loop must be between 0.5 seconds and 10 minutes.",
                    "ANIMATION_FIELD"      => "That animation names a colour field the server doesn't have.",
                    "BAD_SCREENSHOT_URL"   => "The image link must start with http:// or https://, be under 512 characters, and contain no spaces or ';' characters.",
                    _                  => "Couldn't save that preset.",
                };
                Dispatcher.UIThread.Post(() => StatusText = msg);
                return;
            }

            Dispatcher.UIThread.Post(() => StatusText = $"Saved {fields.FileName}.");
            await RefreshAsync().ConfigureAwait(false);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[ShopEditor] Saving preset failed", ex);
            Dispatcher.UIThread.Post(() => StatusText = "Something went wrong saving — check the log.");
        }
        finally { IsBusy = false; }
    }

    internal async Task RestoreAsync(ShopPresetRowViewModel row)
    {
        IsBusy = true;
        try
        {
            var resp = await _connection.AdminRestoreSkinPresetAsync(row.FileName).ConfigureAwait(false);
            Dispatcher.UIThread.Post(() => StatusText = resp.Ok
                ? $"Restored {row.FileName} to the shop."
                : "Couldn't restore that preset.");
            await RefreshAsync().ConfigureAwait(false);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[ShopEditor] Restoring preset failed", ex);
            Dispatcher.UIThread.Post(() => StatusText = "Something went wrong restoring — check the log.");
        }
        finally { IsBusy = false; }
    }

    internal async Task DeleteAsync(ShopPresetRowViewModel row)
    {
        IsBusy = true;
        try
        {
            var resp = await _connection.AdminDeleteSkinPresetAsync(row.FileName).ConfigureAwait(false);
            var msg = resp.Ok
                // "Retired", not "deleted", because that is now literally
                // what happens — the file moves to skin_presets\legacy\.
                // Saying "deleted" was how this shipped wrong: the wording
                // promised owners kept it while the code unlinked the file.
                ? $"Retired {row.FileName} — removed from the shop. Players who own it keep it."
                : resp.Error == "PRESET_NOT_FOUND"
                    ? "That preset was already gone."
                    : "Couldn't retire that preset.";

            Dispatcher.UIThread.Post(() => StatusText = msg);
            if (resp.Ok && _editingOriginalFileName == row.FileName)
                Dispatcher.UIThread.Post(NewPreset);

            await RefreshAsync().ConfigureAwait(false);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[ShopEditor] Retiring preset failed", ex);
            Dispatcher.UIThread.Post(() => StatusText = "Something went wrong retiring — check the log.");
        }
        finally { IsBusy = false; }
    }
}

/// <summary>One preset row in the Shop Editor's list.</summary>
public sealed partial class ShopPresetRowViewModel : ObservableObject
{
    private readonly ShopEditorViewModel _owner;

    public string FileName { get; }
    public string Name { get; }
    public long Price { get; }
    public JsonObject? Colors { get; }
    public bool IsLegacy { get; }
    public bool IsContentCreator { get; }

    /// <summary>The server's "animation" object for this preset ({} / null = static).</summary>
    public JsonObject? Animation { get; }
    public bool IsAnimated { get; }

    /// <summary>
    /// Built through SkinFieldCatalog.SwatchesFrom, which uses immutable
    /// brushes — this is constructed on the socket thread during a refresh.
    /// </summary>
    public System.Collections.Generic.List<SkinSwatch> Swatches { get; }

    public string PriceLabel => Price == 0 ? "Free" : $"{Price} pts";

    /// <summary>The preset's image link, if it has one.</summary>
    public string? ScreenshotUrl { get; }

    public ShopPresetRowViewModel(ShopEditorViewModel owner, string fileName, string name, long price,
        JsonObject? colors, bool isLegacy = false, bool isContentCreator = false, JsonObject? animation = null,
        string? screenshotUrl = null)
    {
        ScreenshotUrl = string.IsNullOrWhiteSpace(screenshotUrl) ? null : screenshotUrl;
        _owner = owner;
        FileName = fileName;
        Name = string.IsNullOrWhiteSpace(name) ? fileName : name;
        Price = price;
        Colors = colors;
        IsLegacy = isLegacy;
        IsContentCreator = isContentCreator;
        Animation = animation;
        IsAnimated = SkinFieldCatalog.HasAnimation(animation);
        Swatches = SkinFieldCatalog.SwatchesFrom(colors, animation);   // animated swatches animate in the list too
    }

    [RelayCommand]
    private void Edit() => _owner.LoadIntoForm(this);

    [RelayCommand]
    private async Task DeleteAsync() => await _owner.DeleteAsync(this);

    [RelayCommand]
    private async Task RestoreAsync() => await _owner.RestoreAsync(this);
}
