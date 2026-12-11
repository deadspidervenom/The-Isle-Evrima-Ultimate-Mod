using System;
using System.Collections.Generic;
using System.IO;

namespace IsleCompanion.App.Services;

/// <summary>
/// The zone types the map overlay distinguishes. Each has its own colour.
///
/// These are kinds, not states. Whether a zone is live for the player is
/// shown by saturation and outline, not by type.
/// </summary>
public enum MapZoneType
{
    YourZone = 0,         // the personal migration zone the game assigned to your dino
    SpeciesMigration = 1, // a zone hosting a migration for specific species
    MassMigration = 2,    // a migration that applies to everyone
    Migration = 3,        // any other zone with a migration running or scoped
    Sanctuary = 4,        // juvenile sanctuary, always on the map
    Other = 5,            // idle: takes part in migration but has nothing assigned
}

/// <summary>
/// Per-player zone colours and per-type visibility, persisted to
/// config/map_zone_style.ini next to the app executable.
///
/// Deliberately LOCAL, unlike map calibration. Calibration describes the map
/// image and must match for everyone or players disagree about where things
/// are; colour is pure preference and affects nobody else, so there is
/// nothing to synchronise and no reason to make an admin own it.
/// </summary>
public sealed class MapZoneStyleService
{
    private const string ConfigDir = "config";
    private const string FileName = "map_zone_style.ini";

    /// <summary>
    /// Defaults chosen to stay distinguishable from each other and from the
    /// map underneath, which is mostly green and blue. Players can change
    /// every one of them.
    /// </summary>
    private static readonly Dictionary<MapZoneType, string> Defaults = new()
    {
        [MapZoneType.YourZone]         = "#3E8FE0", // blue
        [MapZoneType.SpeciesMigration] = "#B368D4", // violet
        [MapZoneType.MassMigration]    = "#E03C2E", // red
        [MapZoneType.Migration]        = "#F09A1E", // orange
        [MapZoneType.Sanctuary]        = "#38D07A", // green
        [MapZoneType.Other]            = "#8B98A5", // slate
    };

    /// <summary>Idle zones are numerous and say little, so they start hidden.</summary>
    private static bool DefaultVisible(MapZoneType t) => t != MapZoneType.Other;

    // Bumped when the set of zone types or their defaults change, so older
    // saved files pick up the new default visibility once.
    private const int StyleVersion = 2;

    private readonly Dictionary<MapZoneType, string> _colors = new(Defaults);
    private readonly Dictionary<MapZoneType, bool> _visible = new();
    private bool _hideDormant;
    private readonly string _path;

    /// <summary>
    /// Hide zones that aren't live for this player — dormant ones, and ones
    /// whose migration is scoped to other species. Off by default: a zone
    /// that's asleep now is still worth knowing the location of, so the
    /// filter is for players who want the map quiet, not the default view.
    ///
    /// Lives here rather than as a plain view-model flag so it persists with
    /// the other zone display settings and reuses the same Changed → restyle
    /// path the per-type toggles already go through.
    /// </summary>
    public bool HideDormant
    {
        get => _hideDormant;
        set
        {
            if (_hideDormant == value) return;
            _hideDormant = value;
            Save();
            Changed?.Invoke();
        }
    }

    /// <summary>Raised whenever a colour or visibility changes, so the map can re-render live rather than on next poll.</summary>
    public event Action? Changed;

    public MapZoneStyleService()
    {
        foreach (MapZoneType t in Enum.GetValues<MapZoneType>()) _visible[t] = DefaultVisible(t);
        _path = Path.Combine(AppContext.BaseDirectory, ConfigDir, FileName);
        Load();
    }

    public string ConfigPath => _path;

    public string GetColor(MapZoneType type) =>
        _colors.TryGetValue(type, out var c) ? c : Defaults[type];

    public bool IsVisible(MapZoneType type) =>
        !_visible.TryGetValue(type, out var v) || v;

    public void SetColor(MapZoneType type, string hexRgb)
    {
        if (string.IsNullOrWhiteSpace(hexRgb)) return;
        if (GetColor(type) == hexRgb) return;
        _colors[type] = hexRgb;
        Save();
        Changed?.Invoke();
    }

    public void SetVisible(MapZoneType type, bool visible)
    {
        if (IsVisible(type) == visible) return;
        _visible[type] = visible;
        Save();
        Changed?.Invoke();
    }

    public void ResetToDefaults()
    {
        foreach (var kv in Defaults) _colors[kv.Key] = kv.Value;
        foreach (MapZoneType t in Enum.GetValues<MapZoneType>()) _visible[t] = DefaultVisible(t);
        _hideDormant = false;
        Save();
        Changed?.Invoke();
    }

    /// <summary>
    /// Fill for a zone of this type. The hue is always the zone's own type.
    ///
    /// State is carried by DESATURATION, not just alpha: a dormant zone is
    /// its own colour pulled most of the way to grey. Alpha alone failed
    /// once zones started overlapping — two pale washes stack into
    /// something as strong as one saturated one, so a pile of dormant zones
    /// read as active. Grey doesn't gain colour by stacking.
    /// </summary>
    public string GetFillArgb(MapZoneType type, bool active)
    {
        var rgb = StripHash(GetColor(type));
        return active ? "#7A" + rgb : "#52" + Desaturate(rgb);
    }

    /// <summary>
    /// Outline. An active zone gets a darker shade of its own colour, so the
    /// edge reads against the fill and each type keeps its own look. A
    /// dormant zone gets the greyed form of its colour, so the ring still
    /// traces the zone's edge without claiming it is live.
    ///
    /// The dormant outline is nearly opaque on purpose: it is the only
    /// thing holding a greyed zone's shape.
    /// </summary>
    public string GetStrokeArgb(MapZoneType type, bool active)
    {
        var rgb = StripHash(GetColor(type));
        if (active) return "#FF" + Darken(rgb, 0.45);
        return "#DD" + Desaturate(rgb);
    }

    /// <summary>Scales each channel toward black by <paramref name="amount"/> (0 = unchanged, 1 = black).</summary>
    private static string Darken(string rgb, double amount)
    {
        try
        {
            int r = Convert.ToInt32(rgb.Substring(0, 2), 16);
            int g = Convert.ToInt32(rgb.Substring(2, 2), 16);
            int b = Convert.ToInt32(rgb.Substring(4, 2), 16);
            int Mix(int c) => (int)Math.Round(Math.Clamp(c * (1.0 - amount), 0, 255));
            return $"{Mix(r):X2}{Mix(g):X2}{Mix(b):X2}";
        }
        catch
        {
            return "3A444D";
        }
    }

    /// <summary>
    /// Pulls a colour most of the way to its own brightness — grey with a
    /// trace of the original hue left, so a dormant zone can still be told
    /// apart from other dormant zones up close while reading as plainly
    /// "not active" at a glance.
    ///
    /// Mixing toward the colour's OWN luminance rather than a fixed grey
    /// keeps light and dark types from all collapsing onto the same value,
    /// which is what a flat mid-grey would do.
    /// </summary>
    private static string Desaturate(string rgb, double amount = 0.78)
    {
        try
        {
            int r = Convert.ToInt32(rgb.Substring(0, 2), 16);
            int g = Convert.ToInt32(rgb.Substring(2, 2), 16);
            int b = Convert.ToInt32(rgb.Substring(4, 2), 16);

            // Rec. 601 luma — cheap, and closer to perceived brightness than
            // a flat average, which would wash greens out and darken blues.
            double lum = 0.299 * r + 0.587 * g + 0.114 * b;

            int Mix(int c) => (int)Math.Round(Math.Clamp(c + (lum - c) * amount, 0, 255));
            return $"{Mix(r):X2}{Mix(g):X2}{Mix(b):X2}";
        }
        catch
        {
            // A malformed colour costs the player a grey zone, not the map.
            return "8B98A5";
        }
    }

    private static string StripHash(string hex)
    {
        var h = hex.TrimStart('#');
        // Tolerate an 8-digit ARGB from the colour picker by dropping alpha:
        // alpha is decided by state here, not by the player's pick.
        if (h.Length == 8) h = h.Substring(2);
        return h.Length == 6 ? h.ToUpperInvariant() : "8B98A5";
    }

    public void Load()
    {
        try
        {
            if (!File.Exists(_path)) { Save(); return; }
            var ini = IniFile.Load(_path);
            foreach (MapZoneType t in Enum.GetValues<MapZoneType>())
            {
                var c = ini.GetString("colors", t.ToString(), string.Empty);
                if (!string.IsNullOrWhiteSpace(c)) _colors[t] = c;
                _visible[t] = ini.GetBool("visible", t.ToString(), DefaultVisible(t));
            }
            _hideDormant = ini.GetBool("filters", "HideDormant", false);
            if (ini.GetInt("meta", "StyleVersion", 1) < StyleVersion)
            {
                // First load after the zone types changed: apply the new
                // default visibility once, then save with the new version.
                foreach (MapZoneType t in Enum.GetValues<MapZoneType>()) _visible[t] = DefaultVisible(t);
                Save();
            }
        }
        catch (Exception ex)
        {
            // Never fatal: a broken preferences file should cost the player
            // their colour choices, not the map panel.
            AppLogger.Warn("[MapZoneStyle] Load failed — using defaults", ex);
        }
    }

    public void Save()
    {
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(_path)!);
            var ini = new IniFile();
            foreach (MapZoneType t in Enum.GetValues<MapZoneType>())
            {
                ini.Set("colors", t.ToString(), GetColor(t));
                ini.Set("visible", t.ToString(), IsVisible(t));
            }
            ini.Set("filters", "HideDormant", _hideDormant);
            ini.Set("meta", "StyleVersion", StyleVersion);
            ini.Save(_path);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[MapZoneStyle] Save failed", ex);
        }
    }

    /// <summary>Display name, used by the legend and the colour editor so the two never drift apart.</summary>
    public static string DisplayName(MapZoneType t) => t switch
    {
        MapZoneType.YourZone         => "Your migration zone",
        MapZoneType.SpeciesMigration => "Species migration",
        MapZoneType.MassMigration    => "Mass migration",
        MapZoneType.Migration        => "Migration",
        MapZoneType.Sanctuary        => "Sanctuary",
        _                            => "Idle",
    };
}
