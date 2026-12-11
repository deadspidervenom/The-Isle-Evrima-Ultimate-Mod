using System;
using System.Collections.Generic;
using System.Linq;
using System.Text.Json.Nodes;
using Avalonia.Media;
using Avalonia.Media.Immutable;   // ImmutableSolidColorBrush — built off the UI thread
using CommunityToolkit.Mvvm.ComponentModel;
using IsleCompanion.App.Utils;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// One of the 10 fixed color fields a skin consists of (see
/// mod_dino_skins.h's own doc comment — MaleDisplayColor, MarkingsColor,
/// BodyColor, FlankColor, UnderbellyColor, TeethColor, MouthColor,
/// ClawsColor, Detail1Color, EyesColor). JsonKey/order here MUST match
/// mod_dino_skins.cpp's kFields table server-side exactly — matching is by
/// key name, not position, but keeping order identical avoids confusion
/// when reading both side by side.
///
/// Bound to an Avalonia.Controls.ColorPicker's Color property (replaced
/// three raw NumericUpDowns, at the project's own request,
/// having used ColorPicker elsewhere and found it more user-friendly).
/// Alpha is not editable — every skin field's alpha is always 1.0 (see
/// BuildColorsJson in the slot view model) since nothing in this feature
/// ever wants transparency on a dino's skin. ColorPicker/ColorView's own
/// IsAlphaEnabled property (confirmed to exist on Avalonia.Controls.ColorView
/// — see IsleCompanion.App.csproj's own comment on the ColorPicker package)
/// is set False in the view to hide the alpha slider outright, rather than
/// just discarding whatever alpha the player picks.
/// </summary>
public sealed partial class SkinColorFieldViewModel : ObservableObject
{
    public string JsonKey { get; }
    public string Label { get; }

    [ObservableProperty] private Color _color = Colors.Black;

    /// <summary>
    /// True while this field has an animation switched on. A field's STILL colour (what shows with
    /// animation off, not unlocked, or the feature off) is then its animation's FIRST colour — the project's rule —
    /// so the editor keeps Color in step with that first colour and disables the picker; the animation's own
    /// first step is where it is changed.
    /// </summary>
    [ObservableProperty] private bool _isAnimated;

    public SkinColorFieldViewModel(string jsonKey, string label)
    {
        JsonKey = jsonKey;
        Label = label;
    }

    public void LoadFrom(JsonNode? node)
    {
        Color = node is JsonObject obj
            ? DoubleRgbToColor(obj["r"]?.GetValue<double>() ?? 0, obj["g"]?.GetValue<double>() ?? 0, obj["b"]?.GetValue<double>() ?? 0)
            : Colors.Black;
    }

    public static Color DoubleRgbToColor(double r, double g, double b) => Color.FromRgb(
        (byte)Math.Clamp(r * 255.0, 0, 255),
        (byte)Math.Clamp(g * 255.0, 0, 255),
        (byte)Math.Clamp(b * 255.0, 0, 255));

    public static (double R, double G, double B) ColorToDoubleRgb(Color c) => (c.R / 255.0, c.G / 255.0, c.B / 255.0);
}

/// <summary>
/// One read-only color swatch for a preview grid (a preset's or an
/// affiliate's skin) — NOT editable, just a label + brush. Separate from
/// SkinColorFieldViewModel (which is ColorPicker-bound and mutable)
/// because nothing here should ever accidentally become editable; a
/// preset/affiliate palette is browse-only everywhere in this app (see
/// SkinShopViewModel's own doc comment on "buy-only, never a starting
/// point for the custom editor").
/// </summary>
public sealed class SkinSwatch : ObservableObject
{
    public required string Label { get; init; }

    private IBrush _brush = Brushes.Transparent;
    /// <summary>
    /// Settable since animated skins: an animated swatch's brush changes over time (see SwatchAnimator).
    /// Always an ImmutableSolidColorBrush when set by the animator, so it can be built off the UI thread.
    /// </summary>
    public required IBrush Brush { get => _brush; set => SetProperty(ref _brush, value); }

    /// <summary>
    /// Non-null = this swatch is driven by SwatchAnimator: given the clock (ms) it returns the colour to show
    /// right now. Null = a plain static swatch, exactly as before.
    /// </summary>
    internal Func<long, Color>? Evaluate { get; init; }
    internal Color? LastColor { get; set; }
    public bool IsAnimated => Evaluate is not null;
}

/// <summary>
/// The 10 (jsonKey, label) pairs, in the one canonical order every skin
/// display in this app uses — factored out here so SkinShopViewModel,
/// SkinsViewModel (owned-preset previews), and ContentCreatorSkinsViewModel
/// all build their swatch grids identically rather than three separate
/// hand-copies of the same 10-row list drifting apart over time.
/// </summary>
public static class SkinFieldCatalog
{
    public static readonly (string JsonKey, string Label)[] Fields =
    {
        ("maleDisplayColor", "Male Display"),
        ("markingsColor",    "Markings"),
        ("bodyColor",         "Body"),
        ("flankColor",        "Flank"),
        ("underbellyColor",   "Underbelly"),
        ("teethColor",        "Teeth"),
        ("mouthColor",        "Mouth"),
        ("clawsColor",        "Claws"),
        ("detail1Color",      "Detail"),
        ("eyesColor",         "Eyes"),
    };

    /// <summary>Builds the exact 10-key {"maleDisplayColor":{"r":..,"g":..,"b":..,"a":1},...} shape mod_dino_skins.cpp's ParseSkinColorsJson expects, from a set of editor fields — factored out here so AdminContentCreatorsViewModel's new color editor can build the same shape SkinsViewModel's own BuildEditorColorsJson already did, without a second hand-copy of this loop.</summary>
    public static string BuildColorsJson(IEnumerable<SkinColorFieldViewModel> fields)
    {
        var obj = new JsonObject();
        foreach (var field in fields)
        {
            var (r, g, b) = SkinColorFieldViewModel.ColorToDoubleRgb(field.Color);
            obj[field.JsonKey] = new JsonObject { ["r"] = r, ["g"] = g, ["b"] = b, ["a"] = 1.0 };
        }
        return obj.ToJsonString();
    }

    /// <summary>
    /// Builds a full 10-swatch preview list from a server-sent "colors" object (a preset's or affiliate's).
    /// Returns an empty list if colors is null (e.g. an affiliate with no configured skin).
    ///
    /// <paramref name="animation"/> is the preset's optional "animation" object. Each field
    /// that has one becomes an animated swatch that cycles through its colours the way the dino will (the
    /// maths is SkinAnimationMath, ported from the server). <paramref name="animateWhen"/> lets a page say
    /// "only while the player actually has animation unlocked and switched on" — evaluated on every tick, so
    /// flipping the toggle takes effect immediately without rebuilding the list; null = always animate.
    /// </summary>
    public static List<SkinSwatch> SwatchesFrom(JsonObject? colors, JsonObject? animation = null, Func<bool>? animateWhen = null)
    {
        var list = new List<SkinSwatch>(10);
        if (colors is null) return list;
        var anims = SkinAnimationJson.Parse(animation);
        foreach (var (key, label) in Fields)
        {
            if (colors[key] is not JsonObject c) continue;
            double r = c["r"]?.GetValue<double>() ?? 0;
            double g = c["g"]?.GetValue<double>() ?? 0;
            double b = c["b"]?.GetValue<double>() ?? 0;
            var staticColor = SkinColorFieldViewModel.DoubleRgbToColor(r, g, b);

            // Was `new SolidColorBrush(...)`. SolidColorBrush is a
            // mutable AvaloniaObject and carries UI-thread affinity, but
            // this is called from UpdateAfterSave, which runs on the socket
            // continuation after `await SaveCustomSkinAsync` — not the UI
            // thread. Constructing it there threw, and because
            // SaveEditorToSlotAsync wrapped the whole block in a bare
            // catch, the throw surfaced as "Connection dropped while
            // saving": the server had saved fine, the client just never
            // updated, and the failure pointed at the network.
            //
            // ImmutableSolidColorBrush has no dispatcher affinity, so it is
            // safe to build from any thread. Same fix as the heatmap's
            // gradient brush, same underlying trap.
            Func<long, Color>? evaluate = null;
            if (anims.TryGetValue(key, out var anim))
            {
                evaluate = now => (animateWhen is null || animateWhen())
                    ? anim.ColorAt(now)
                    : staticColor;
            }
            var swatch = new SkinSwatch
            {
                Label = label,
                Brush = new ImmutableSolidColorBrush(staticColor),
                Evaluate = evaluate,
            };
            if (evaluate is not null) SwatchAnimator.Register(swatch);
            list.Add(swatch);
        }
        return list;
    }

    /// <summary>True if this server-sent "animation" object has at least one animated field.</summary>
    public static bool HasAnimation(JsonObject? animation) => SkinAnimationJson.Parse(animation).Count > 0;
}

/// <summary>
/// A plain 10-color snapshot — used as the "carrier" for a slot's saved
/// colors between the shared editor and a CustomSkinSlotViewModel (Load
/// copies FROM this into EditorFields, Save Here builds this FROM
/// EditorFields' current state). Deliberately NOT the same type as
/// SkinColorFieldViewModel (which is ColorPicker-bound and belongs to the
/// editor) or SkinSwatch (display-only) — this one is just data, with no
/// UI concerns at all, matching the same "raw values vs. bound view model
/// vs. read-only display" three-way split those two types already
/// established.
/// </summary>
public sealed class SkinColors
{
    // Parallel to SkinFieldCatalog.Fields — index i here is field i there.
    public (double R, double G, double B)[] Values { get; } = new (double, double, double)[SkinFieldCatalog.Fields.Length];

    public static SkinColors FromJson(JsonObject? colors)
    {
        var result = new SkinColors();
        if (colors is null) return result;
        for (int i = 0; i < SkinFieldCatalog.Fields.Length; i++)
        {
            if (colors[SkinFieldCatalog.Fields[i].JsonKey] is not JsonObject c) continue;
            result.Values[i] = (c["r"]?.GetValue<double>() ?? 0, c["g"]?.GetValue<double>() ?? 0, c["b"]?.GetValue<double>() ?? 0);
        }
        return result;
    }

    /// <summary>Parses the same colorsJson string BuildEditorColorsJson/mod_dino_skins.cpp's ParseSkinColorsJson use, rather than re-deriving field values from live UI state a second time after a save already succeeded.</summary>
    public static SkinColors FromEditorJson(string json) =>
        FromJson(JsonNode.Parse(json) as JsonObject);

    public JsonObject ToJsonObject()
    {
        var obj = new JsonObject();
        for (int i = 0; i < SkinFieldCatalog.Fields.Length; i++)
        {
            var (r, g, b) = Values[i];
            obj[SkinFieldCatalog.Fields[i].JsonKey] = new JsonObject { ["r"] = r, ["g"] = g, ["b"] = b, ["a"] = 1.0 };
        }
        return obj;
    }

    /// <summary>Pushes these colors into the shared editor's fields (Load) — index-aligned with SkinFieldCatalog.Fields, same order EditorFields was constructed in.</summary>
    public void CopyInto(System.Collections.ObjectModel.ObservableCollection<SkinColorFieldViewModel> fields)
    {
        for (int i = 0; i < fields.Count && i < Values.Length; i++)
        {
            var (r, g, b) = Values[i];
            fields[i].Color = SkinColorFieldViewModel.DoubleRgbToColor(r, g, b);
        }
    }
}
