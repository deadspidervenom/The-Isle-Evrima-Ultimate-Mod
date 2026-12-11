using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Text.Json.Nodes;
using Avalonia.Media;
using Avalonia.Media.Immutable;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Utils;

namespace IsleCompanion.App.ViewModels.Panels;

// ============================================================================
// Animated skins — the app side. See the server's mod_skin_animation.h for the model:
// each of a skin's 10 colour fields may carry its OWN animation (a type, a loop length, a phase
// offset and 2+ colours); a field without one stays its static colour.
// ============================================================================

/// <summary>One animation type as shown in the editor's drop-down. Mirrors the server's registry — see SkinAnimationMath.</summary>
public sealed record AnimationTypeOption(string Id, string Label, bool Sharp, string Hint)
{
    public override string ToString() => Label;
}

public static class SkinAnimationTypes
{
    public static readonly AnimationTypeOption[] All =
    {
        new("fade",    "Fade",    false, "Constant-speed crossfade through the colours, then back to the first."),
        new("sway",    "Sway",    false, "Like fade, but eased — it lingers on each colour and drifts between them."),
        new("breathe", "Breathe", false, "Up through the colours and back down again, eased, with a rest at each end."),
        new("pulse",   "Pulse",   false, "A heartbeat: rests on the first colour, flashes to each other colour in turn."),
        new("step",    "Step",    true,  "Hard cuts from colour to colour, equal time on each."),
        new("blink",   "Blink",   true,  "Sits on the first colour, then snaps to the others for a moment."),
        // added later for more variety. Keep in step with the server's registry
        new("heartbeat", "Heartbeat", false, "A lub-dub heartbeat: rests on the first colour, double-flashes to each other colour in turn."),
        new("bounce",    "Bounce",    false, "Ping-pongs through the colours at a constant speed — no easing, no rest."),
        new("flicker",   "Flicker",   false, "Wanders erratically between the colours, like a flame. A shorter loop flickers faster."),
        new("spectrum",  "Spectrum",  false, "Rotates the first colour's hue all the way round the colour wheel. It keeps that colour's strength; the other colours are not used."),
        new("ramp",      "Ramp",      true,  "Climbs steadily through the colours, then snaps back to the first."),
        new("strobe",    "Strobe",    true,  "Rapid hard flashes cycling through the colours, six times per loop."),
        new("twinkle",   "Twinkle",   true,  "Rests on the first colour with brief random sparkles of the others."),
    };

    public static AnimationTypeOption Default => All[2];

    /// <summary>Unknown ids (a newer server) are kept as-is rather than silently replaced, so editing and re-saving doesn't change them.</summary>
    public static AnimationTypeOption Find(string? id) =>
        All.FirstOrDefault(t => t.Id == id) ?? new AnimationTypeOption(id ?? "breathe", id ?? "breathe", false, string.Empty);
}

/// <summary>One field's animation as received from the server (read-only data, used for previews).</summary>
public sealed class FieldAnimData
{
    public string Type { get; init; } = "fade";
    public long DurationMs { get; init; } = 6000;
    public long PhaseMs { get; init; }
    public List<AnimRgb> Colors { get; init; } = new();

    public Color ColorAt(long nowMs)
    {
        var o = SkinAnimationMath.Evaluate(Type, Colors, nowMs, DurationMs, PhaseMs);
        return Color.FromRgb(
            (byte)Math.Clamp(o.R * 255.0, 0, 255),
            (byte)Math.Clamp(o.G * 255.0, 0, 255),
            (byte)Math.Clamp(o.B * 255.0, 0, 255));
    }
}

public static class SkinAnimationJson
{
    /// <summary>Parses a server-sent "animation" object ({"bodyColor":{"type":..,"durationMs":..,"phaseMs":..,"colors":[{r,g,b,a}..]},..}). Fields with fewer than 2 colours are dropped, as the server does.</summary>
    public static Dictionary<string, FieldAnimData> Parse(JsonObject? animation)
    {
        var result = new Dictionary<string, FieldAnimData>();
        if (animation is null) return result;
        foreach (var (key, _) in SkinFieldCatalog.Fields)
        {
            if (animation[key] is not JsonObject f || f["colors"] is not JsonArray arr) continue;
            var colors = new List<AnimRgb>();
            foreach (var node in arr)
            {
                if (node is not JsonObject c) continue;
                colors.Add(new AnimRgb(c["r"]?.GetValue<double>() ?? 0, c["g"]?.GetValue<double>() ?? 0, c["b"]?.GetValue<double>() ?? 0));
            }
            if (colors.Count < 2) continue;
            result[key] = new FieldAnimData
            {
                Type = f["type"]?.GetValue<string>() ?? "fade",
                DurationMs = (long)(f["durationMs"]?.GetValue<double>() ?? 6000),
                PhaseMs = (long)(f["phaseMs"]?.GetValue<double>() ?? 0),
                Colors = colors,
            };
        }
        return result;
    }
}

/// <summary>One colour step in a field's animation, bound to a ColorPicker.</summary>
public sealed partial class AnimationColorViewModel : ObservableObject
{
    private readonly FieldAnimationViewModel _owner;

    [ObservableProperty] private Color _color;

    public AnimationColorViewModel(FieldAnimationViewModel owner, Color color)
    {
        _owner = owner;
        _color = color;
    }

    // The FIRST step is the field's still colour (see SkinColorFieldViewModel.IsAnimated), so editing it moves the
    // still colour too.
    partial void OnColorChanged(Color value) => _owner.StepColorChanged(this);

    private bool CanRemove() => _owner.CanRemoveColor;

    [RelayCommand(CanExecute = nameof(CanRemove))]
    private void Remove() => _owner.RemoveStep(this);

    internal void RefreshCanRemove() => RemoveCommand.NotifyCanExecuteChanged();
}

/// <summary>
/// The animation editor for ONE colour field. Sits next to that field's static colour picker
/// (<see cref="SkinColorFieldViewModel"/>): the static colour is the skin's normal look, the animation
/// layers on top of it. Off = the field is simply static.
/// </summary>
public sealed partial class FieldAnimationViewModel : ObservableObject
{
    public const double MinSeconds = 0.5;
    public const double MaxSeconds = 600;

    private readonly SkinColorFieldViewModel _base;

    public string JsonKey => _base.JsonKey;
    public string Label => _base.Label;
    internal SkinColorFieldViewModel Base => _base;

    /// <summary>Most colours this animation may have: the server's admin bound (32) for the Shop Editor; the player limit (companion.ini animated_skin_max_colors, default 5) once players author their own.</summary>
    private int _maxColors;
    public int MaxColors
    {
        get => _maxColors;
        set { if (SetProperty(ref _maxColors, Math.Max(2, value))) RaiseCounts(); }
    }

    /// <summary>The animation's colours, in order. (Not named "Colors": that would hide Avalonia's Colors inside this class.)</summary>
    public ObservableCollection<AnimationColorViewModel> Steps { get; } = new();

    [ObservableProperty] private bool _enabled;
    [ObservableProperty] private AnimationTypeOption _selectedType = SkinAnimationTypes.Default;
    [ObservableProperty] private double _durationSeconds = 6;
    [ObservableProperty] private double _phaseSeconds;

    /// <summary>A live swatch for this field: shows the static colour when off, the animation when on — always current, no rebuild.</summary>
    public SkinSwatch PreviewSwatch { get; }

    public bool CanAddColor => Steps.Count < MaxColors;
    public bool CanRemoveColor => Steps.Count > 2;
    public string ColorCountLabel => $"{Steps.Count} colours (2–{MaxColors})";
    public string TypeHint => SelectedType.Hint;
    public string SharpWarning => SelectedType.Sharp
        ? "Sharp type — hard cuts. The server updates a few times a second, so very short loops can look jerky."
        : string.Empty;

    public FieldAnimationViewModel(SkinColorFieldViewModel baseField, int maxColors)
    {
        _base = baseField;
        _maxColors = Math.Max(2, maxColors);
        Steps.CollectionChanged += (_, _) => { RaiseCounts(); SyncStillColor(); };

        PreviewSwatch = new SkinSwatch
        {
            Label = _base.Label,
            Brush = new ImmutableSolidColorBrush(_base.Color),
            Evaluate = EvaluateAt,
        };
        SwatchAnimator.Register(PreviewSwatch);
    }

    /// <summary>The still colour of an animated field IS its first animation colour: mirror it onto the base field and lock that field's picker.</summary>
    private void SyncStillColor()
    {
        bool animated = Enabled && Steps.Count >= 2;
        _base.IsAnimated = animated;
        if (animated) _base.Color = Steps[0].Color;
    }

    internal void StepColorChanged(AnimationColorViewModel step)
    {
        if (Enabled && Steps.Count >= 2 && ReferenceEquals(step, Steps[0])) _base.Color = step.Color;
    }

    partial void OnEnabledChanged(bool value)
    {
        // Turning it on with nothing set up yet: start from the field's own colour and a visible contrast,
        // so the preview does something immediately instead of showing two identical steps.
        if (value && Steps.Count < 2)
        {
            Steps.Clear();
            Steps.Add(new AnimationColorViewModel(this, _base.Color));
            Steps.Add(new AnimationColorViewModel(this, Contrast(_base.Color)));
        }
        SyncStillColor();   // off: the picker is editable again, and the colour stays what it last was
    }

    partial void OnSelectedTypeChanged(AnimationTypeOption value)
    {
        OnPropertyChanged(nameof(TypeHint));
        OnPropertyChanged(nameof(SharpWarning));
    }

    private void RaiseCounts()
    {
        OnPropertyChanged(nameof(CanAddColor));
        OnPropertyChanged(nameof(CanRemoveColor));
        OnPropertyChanged(nameof(ColorCountLabel));
        AddColorCommand.NotifyCanExecuteChanged();
        foreach (var s in Steps) s.RefreshCanRemove();
    }

    [RelayCommand(CanExecute = nameof(CanAddColor))]
    private void AddColor()
    {
        var last = Steps.Count > 0 ? Steps[^1].Color : _base.Color;
        Steps.Add(new AnimationColorViewModel(this, Contrast(last)));
    }

    internal void RemoveStep(AnimationColorViewModel step)
    {
        if (Steps.Count > 2) Steps.Remove(step);
    }

    /// <summary>The colour to show at the given clock time — the static colour unless the animation is on and has 2+ steps.</summary>
    public Color EvaluateAt(long nowMs)
    {
        if (!Enabled || Steps.Count < 2) return _base.Color;
        var list = Steps.Select(s => new AnimRgb(s.Color.R / 255.0, s.Color.G / 255.0, s.Color.B / 255.0)).ToList();
        var o = SkinAnimationMath.Evaluate(SelectedType.Id, list, nowMs, DurationMs, PhaseMs);
        return Color.FromRgb(
            (byte)Math.Clamp(o.R * 255.0, 0, 255),
            (byte)Math.Clamp(o.G * 255.0, 0, 255),
            (byte)Math.Clamp(o.B * 255.0, 0, 255));
    }

    private long DurationMs => (long)(Math.Clamp(DurationSeconds, MinSeconds, MaxSeconds) * 1000.0);
    private long PhaseMs => (long)(Math.Max(PhaseSeconds, 0) * 1000.0);

    /// <summary>The server's per-field shape, or null when this field isn't animated.</summary>
    public JsonObject? ToJson()
    {
        if (!Enabled || Steps.Count < 2) return null;
        var colors = new JsonArray();
        foreach (var s in Steps)
            colors.Add(new JsonObject { ["r"] = s.Color.R / 255.0, ["g"] = s.Color.G / 255.0, ["b"] = s.Color.B / 255.0, ["a"] = 1.0 });
        return new JsonObject
        {
            ["type"] = SelectedType.Id,
            ["durationMs"] = DurationMs,
            ["phaseMs"] = PhaseMs,
            ["colors"] = colors,
        };
    }

    /// <summary>Loads a server-sent field animation, or resets to "not animated" for null.</summary>
    public void LoadFrom(JsonObject? field)
    {
        Steps.Clear();
        if (field is null || field["colors"] is not JsonArray arr)
        {
            Enabled = false;
            SelectedType = SkinAnimationTypes.Default;
            DurationSeconds = 6;
            PhaseSeconds = 0;
            return;
        }

        SelectedType = SkinAnimationTypes.Find(field["type"]?.GetValue<string>());
        DurationSeconds = Math.Clamp((field["durationMs"]?.GetValue<double>() ?? 6000) / 1000.0, MinSeconds, MaxSeconds);
        PhaseSeconds = Math.Max((field["phaseMs"]?.GetValue<double>() ?? 0) / 1000.0, 0);
        foreach (var node in arr)
        {
            if (node is not JsonObject c) continue;
            Steps.Add(new AnimationColorViewModel(this, SkinColorFieldViewModel.DoubleRgbToColor(
                c["r"]?.GetValue<double>() ?? 0, c["g"]?.GetValue<double>() ?? 0, c["b"]?.GetValue<double>() ?? 0)));
        }
        Enabled = Steps.Count >= 2;
    }

    /// <summary>Loads one field of a decoded skin code.</summary>
    internal void LoadFromCode(SkinCodeField f)
    {
        Steps.Clear();
        SelectedType = f.TypeIndex >= 0 && f.TypeIndex < SkinAnimationTypes.All.Length ? SkinAnimationTypes.All[f.TypeIndex] : SkinAnimationTypes.Default;
        DurationSeconds = Math.Clamp(f.DurationMs / 1000.0, MinSeconds, MaxSeconds);
        PhaseSeconds = Math.Max(f.PhaseMs / 1000.0, 0);
        foreach (var col in f.Colors) Steps.Add(new AnimationColorViewModel(this, col));
        Enabled = Steps.Count >= 2;
        SyncStillColor();
    }

    /// <summary>This field as a skin-code field, or null when it isn't animated.</summary>
    internal SkinCodeField? ToCodeField()
    {
        if (!Enabled || Steps.Count < 2) return null;
        int typeIndex = Array.FindIndex(SkinAnimationTypes.All, t => t.Id == SelectedType.Id);
        if (typeIndex < 0) return null;   // a type this app doesn't know can't be put in a code (it would decode to the wrong animation)
        return new SkinCodeField
        {
            TypeIndex = typeIndex,
            DurationMs = (int)DurationMs,
            PhaseMs = (int)PhaseMs,
            Colors = Steps.Select(s => s.Color).ToList(),
        };
    }

    private static Color Mix(Color a, Color b, double t) => Color.FromRgb(
        (byte)(a.R + (b.R - a.R) * t), (byte)(a.G + (b.G - a.G) * t), (byte)(a.B + (b.B - a.B) * t));

    /// <summary>A colour that clearly differs from <paramref name="c"/>: lighter if it's dark, darker if it's light.</summary>
    private static Color Contrast(Color c)
    {
        double lum = (0.299 * c.R + 0.587 * c.G + 0.114 * c.B) / 255.0;
        return lum < 0.5 ? Mix(c, Colors.White, 0.55) : Mix(c, Colors.Black, 0.45);
    }
}

/// <summary>
/// The whole animation editor: one <see cref="FieldAnimationViewModel"/> per colour field, built over the
/// editor's existing static colour fields (the Shop Editor's EditorFields), plus a whole-skin live preview.
/// </summary>
public sealed partial class SkinAnimationEditorViewModel : ObservableObject
{
    public ObservableCollection<FieldAnimationViewModel> Fields { get; } = new();

    /// <summary>All 10 fields as live swatches — the preview of the skin as a whole.</summary>
    public List<SkinSwatch> PreviewSwatches { get; } = new();

    public SkinAnimationEditorViewModel(IEnumerable<SkinColorFieldViewModel> baseFields, int maxColors)
    {
        foreach (var f in baseFields)
        {
            var fa = new FieldAnimationViewModel(f, maxColors);
            Fields.Add(fa);
            PreviewSwatches.Add(fa.PreviewSwatch);
        }
    }

    public bool HasAny => Fields.Any(f => f.Enabled);

    /// <summary>The per-animation colour limit for THIS user: the server tells the app (animatedSkinMaxColors) — 5 by default for players, 32 for admins. Lowering it never deletes colours already added; it only stops more being added.</summary>
    public void SetMaxColors(int maxColors)
    {
        foreach (var f in Fields) f.MaxColors = maxColors;
    }

    /// <summary>The "animationJson" string for the server. "" = no animation (on update, that removes any the preset had).</summary>
    public string BuildJson()
    {
        var obj = new JsonObject();
        foreach (var f in Fields)
        {
            var j = f.ToJson();
            if (j is not null) obj[f.JsonKey] = j;
        }
        return obj.Count == 0 ? string.Empty : obj.ToJsonString();
    }

    public void LoadFrom(JsonObject? animation)
    {
        foreach (var f in Fields) f.LoadFrom(animation?[f.JsonKey] as JsonObject);
    }

    public void Clear() => LoadFrom(null);

    // ── Share code ──────────────────────────────────────────────────────────
    // A compact code for the whole skin — still colours plus every field's animation (SkinAnimationCode).
    // Made and read here in the app; the server only ever sees the animation it decodes into.

    [ObservableProperty] private string _codeText = string.Empty;
    [ObservableProperty] private string _codeStatus = string.Empty;

    /// <summary>The whole skin as a code. Includes the still colour of every field (an animated field's is its first animation colour).</summary>
    public string ExportCode()
    {
        var data = new SkinCodeData();
        foreach (var f in Fields)
        {
            data.Still[f.JsonKey] = f.Base.Color;
            var cf = f.ToCodeField();
            if (cf is not null) data.Animated[f.JsonKey] = cf;
        }
        return SkinAnimationCode.Encode(data);
    }

    /// <summary>Replaces the still colours and every animation with the code's. Refuses (touching nothing) a code that is damaged, newer than this app, or needs more colours per animation than this user's limit.</summary>
    public bool TryImportCode(string? code, out string error)
    {
        int max = Fields.Count > 0 ? Fields[0].MaxColors : 2;
        if (!SkinAnimationCode.TryDecode(code, max, out var data, out error) || data is null) return false;
        foreach (var f in Fields)
        {
            if (data.Still.TryGetValue(f.JsonKey, out var still)) f.Base.Color = still;
            if (data.Animated.TryGetValue(f.JsonKey, out var af)) f.LoadFromCode(af);
            else f.LoadFrom(null);
        }
        return true;
    }

    [RelayCommand]
    private void MakeCode()
    {
        CodeText = ExportCode();
        CodeStatus = "Code made — copy it to share this skin.";
    }

    [RelayCommand]
    private void ApplyCode()
    {
        CodeStatus = TryImportCode(CodeText, out var error)
            ? "Code applied — the colours and animations above are now the ones from the code."
            : error;
    }
}
