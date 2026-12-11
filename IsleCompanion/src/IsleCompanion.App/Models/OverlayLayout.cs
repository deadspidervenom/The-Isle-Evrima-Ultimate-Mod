using System;
using System.Collections.Generic;
using System.IO;
using System.Text.Json;

namespace IsleCompanion.App.Models;

/// <summary>The three overlay windows. Each is its own, visually distinct window.</summary>
public static class OverlayIds
{
    public const string MiniMap = "minimap";
    public const string Prime = "prime";
    public const string Mutations = "mutations";

    public static readonly string[] All = { MiniMap, Prime, Mutations };
}

/// <summary>One overlay's saved layout: on/off, where it sits on screen, and how big/opaque it is.</summary>
public sealed class OverlayLayout
{
    public bool Enabled { get; set; }

    /// <summary>False until the user has placed the window; the manager then picks a default corner for it.</summary>
    public bool HasPosition { get; set; }
    public int X { get; set; }
    public int Y { get; set; }

    public double Scale { get; set; } = 1.0;
    public double Opacity { get; set; } = 0.9;

    /// <summary>Mini-map only: view pixels per map-image pixel.</summary>
    public double Zoom { get; set; } = 0.12;

    public const double MinScale = 0.5, MaxScale = 2.5;
    public const double MinOpacity = 0.2, MaxOpacity = 1.0;
    public const double MinZoom = 0.04, MaxZoom = 0.5;

    /// <summary>Clamps every value into its safe range (a hand-edited or corrupt file can't produce an unusable window).</summary>
    public OverlayLayout Normalized()
    {
        Scale = Clamp(Scale, MinScale, MaxScale, 1.0);
        Opacity = Clamp(Opacity, MinOpacity, MaxOpacity, 0.9);
        Zoom = Clamp(Zoom, MinZoom, MaxZoom, 0.12);
        X = Math.Clamp(X, -20000, 40000);
        Y = Math.Clamp(Y, -20000, 40000);
        return this;
    }

    private static double Clamp(double v, double lo, double hi, double fallback)
        => double.IsNaN(v) || double.IsInfinity(v) ? fallback : Math.Clamp(v, lo, hi);
}

/// <summary>
/// [Overlays] Persists overlay layouts to config\overlays.json. Local UI preference only - nothing here affects identity
/// or connection. Load never throws: a missing, locked or corrupt file just means defaults.
/// </summary>
public sealed class OverlayLayoutStore
{
    private static readonly JsonSerializerOptions Json = new() { WriteIndented = true };

    private readonly string _path;
    private readonly Dictionary<string, OverlayLayout> _layouts = new(StringComparer.Ordinal);

    public OverlayLayoutStore(string path)
    {
        _path = path;
        Load();
    }

    public static OverlayLayoutStore ForAppDirectory() =>
        new(Path.Combine(AppContext.BaseDirectory, "config", "overlays.json"));

    public bool LastLoadFailed { get; private set; }

    /// <summary>The saved layout for an overlay (created with defaults on first ask). Mutate it, then call <see cref="Save"/>.</summary>
    public OverlayLayout Get(string id)
    {
        if (!_layouts.TryGetValue(id, out var l)) _layouts[id] = l = new OverlayLayout();
        return l.Normalized();
    }

    private void Load()
    {
        _layouts.Clear();
        LastLoadFailed = false;
        try
        {
            if (!File.Exists(_path)) return;
            var loaded = JsonSerializer.Deserialize<Dictionary<string, OverlayLayout>>(File.ReadAllText(_path));
            if (loaded is null) return;
            foreach (var (id, layout) in loaded)
                if (Array.IndexOf(OverlayIds.All, id) >= 0 && layout is not null) _layouts[id] = layout.Normalized();
        }
        catch
        {
            LastLoadFailed = true;
            _layouts.Clear();
        }
    }

    /// <summary>Writes atomically (temp file, then replace) so a crash mid-save can't leave a half-written file. Returns false on any I/O failure.</summary>
    public bool Save()
    {
        try
        {
            var dir = Path.GetDirectoryName(_path);
            if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
            var tmp = _path + ".tmp";
            File.WriteAllText(tmp, JsonSerializer.Serialize(_layouts, Json));
            File.Move(tmp, _path, overwrite: true);
            return true;
        }
        catch { return false; }
    }
}
