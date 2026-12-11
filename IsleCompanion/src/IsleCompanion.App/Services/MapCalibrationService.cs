using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;

namespace IsleCompanion.App.Services;

/// <summary>
/// The four constants that map raw world coordinates onto gateway-map.webp's
/// own pixel space.
///
/// The SERVER is authoritative. Calibration describes the map image, which
/// is the same for everyone, so a per-client value would mean two players
/// disagreeing about where a shared waypoint is. The server sends its
/// bounds plus a revision number in GET_SESSION_INFO.
///
/// This class holds a LOCAL CACHE of that, in config/map_calibration.ini
/// next to the app executable (not AppData), created on first run so it is
/// always there to inspect. The cache exists so the map renders correctly
/// from the moment the panel opens, before any server round trip, and so
/// nothing has to be re-fetched per frame. The cached copy is replaced only
/// when the server reports a revision the client hasn't seen.
///
/// These lived as compile-time constants and were re-derived twice by hand
/// from screenshots, each time needing a rebuild. That is the wrong shape for
/// this value: the correct numbers depend on the exact map image in use, so
/// they are data, not code — and swapping in a newer capture should be an ini
/// edit, not a code change.
///
/// More importantly, hand-derivation could only ever fix the OFFSET. Both
/// reference points taken so far were within a few hundred units of each
/// other at the Gateway facility, which pins translation tightly and says
/// nothing at all about SCALE — which is exactly why positions line up on one
/// side of the map and drift on the other. <see cref="SolveFromTwoPoints"/>
/// fixes that properly, given two points that are actually far apart.
/// </summary>
public sealed class MapCalibrationService
{
    private const string ConfigDir = "config";
    private const string FileName = "map_calibration.ini";

    /// <summary>Native pixel dimensions of gateway-map.webp. Not calibration — a property of the asset.</summary>
    public const double ImageWidth = 7800.0;
    public const double ImageHeight = 7817.0;

    // Defaults are the last hand-derived values: correct at Gateway,
    // progressively less so with distance from it. They are a reasonable
    // starting point for someone who has never calibrated, not a claim of
    // correctness.
    public double MinX { get; private set; } = -557990.0;
    public double MaxX { get; private set; } =  677010.0;
    public double MinY { get; private set; } = -682048.0;
    public double MaxY { get; private set; } =  547952.0;

    /// <summary>
    /// Revision of the cached copy. Compared against the server's to decide
    /// whether to adopt — a plain value comparison would also work, but a
    /// counter makes "the admin changed this" explicit and survives an
    /// admin re-applying values that happen to round to the same numbers.
    /// </summary>
    public int Revision { get; private set; }

    /// <summary>
    /// [Multi-point] The full affine solved from 3+ readings, or null when the calibration is just the four bounds above.
    /// When set it is what projects the map (it also absorbs a slightly rotated image); the bounds are then only the
    /// diagonal-only equivalent, kept for older apps.
    /// </summary>
    public MapAffine? Affine { get; private set; }

    /// <summary>[Multi-point] The readings the current affine was solved from (admin tooling picks up here to keep adding points).</summary>
    public IReadOnlyList<MapCalPoint> Points { get; private set; } = Array.Empty<MapCalPoint>();

    private MapAffine? _inverse;

    private readonly string _path;

    /// <summary>Full path to map_calibration.ini, surfaced in the calibration UI so it can actually be found.</summary>
    public string ConfigPath => _path;

    /// <summary>World position -> pixel on the map image. The one place the calibration is applied.</summary>
    public (double X, double Y) WorldToPixel(double worldX, double worldY)
    {
        if (Affine is { } a) return a.Apply(worldX, worldY);
        return ((worldX - MinX) / (MaxX - MinX) * ImageWidth, (worldY - MinY) / (MaxY - MinY) * ImageHeight);
    }

    /// <summary>Pixel on the map image -> world position (the inverse of <see cref="WorldToPixel"/>).</summary>
    public (double X, double Y) PixelToWorld(double pixelX, double pixelY)
    {
        if (_inverse is { } inv) return inv.Apply(pixelX, pixelY);
        return (pixelX / ImageWidth * (MaxX - MinX) + MinX, pixelY / ImageHeight * (MaxY - MinY) + MinY);
    }

    private void SetAffine(MapAffine? affine, IReadOnlyList<MapCalPoint>? points)
    {
        if (affine is { } a && a.IsUsable && a.TryInvert(out var inv)) { Affine = a; _inverse = inv; }
        else { Affine = null; _inverse = null; }
        Points = points ?? Array.Empty<MapCalPoint>();
    }

    public MapCalibrationService()
    {
        _path = Path.Combine(AppContext.BaseDirectory, ConfigDir, FileName);
        Load();
    }

    /// <summary>
    /// Never throws. A missing or malformed file leaves the defaults in
    /// place — a map that is slightly off is far better than a panel that
    /// won't open.
    /// </summary>
    public void Load()
    {
        try
        {
            if (!File.Exists(_path))
            {
                // Write it out with the defaults on first run, the same way
                // SettingsService seeds settings.ini. Without this the file
                // only appeared after someone pressed Apply, so anyone
                // looking for it to inspect or hand-edit the bounds found
                // nothing and had no way to tell whether they were looking
                // in the wrong place or it simply didn't exist yet.
                Save();
                return;
            }
            var ini = IniFile.Load(_path);
            MinX = ReadDouble(ini, "min_x", MinX);
            MaxX = ReadDouble(ini, "max_x", MaxX);
            MinY = ReadDouble(ini, "min_y", MinY);
            MaxY = ReadDouble(ini, "max_y", MaxY);
            Revision = ini.GetInt("bounds", "revision", Revision);
            LoadAffineAndPoints(ini);

            // A zero span would make WorldToScreen divide by zero and put
            // every marker at a non-finite pixel, which crashes the layout
            // pass rather than merely looking wrong.
            if (MaxX - MinX == 0 || MaxY - MinY == 0)
            {
                AppLogger.Warn("[MapCalibration] Ignoring calibration with a zero-width span; using defaults.");
                ResetToDefaults();
            }
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[MapCalibration] Load failed — using defaults", ex);
        }
    }

    public void Save()
    {
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(_path)!);
            var ini = new IniFile();
            // Round-trippable formatting, and invariant culture so a comma
            // decimal separator can't silently corrupt the file on a
            // non-English machine.
            ini.Set("bounds", "min_x", MinX.ToString("R", CultureInfo.InvariantCulture));
            ini.Set("bounds", "max_x", MaxX.ToString("R", CultureInfo.InvariantCulture));
            ini.Set("bounds", "min_y", MinY.ToString("R", CultureInfo.InvariantCulture));
            ini.Set("bounds", "max_y", MaxY.ToString("R", CultureInfo.InvariantCulture));
            ini.Set("bounds", "revision", Revision);
            if (Affine is { } a)
            {
                ini.Set("affine", "enabled", true);
                ini.Set("affine", "a", R(a.A)); ini.Set("affine", "b", R(a.B)); ini.Set("affine", "c", R(a.C));
                ini.Set("affine", "d", R(a.D)); ini.Set("affine", "e", R(a.E)); ini.Set("affine", "f", R(a.F));
            }
            ini.Set("points", "count", Points.Count);
            for (int i = 0; i < Points.Count; i++)
            {
                var p = Points[i];
                ini.Set("points", "p" + i.ToString(CultureInfo.InvariantCulture),
                    $"{R(p.Wx)},{R(p.Wy)},{R(p.Px)},{R(p.Py)},{(p.Enabled ? 1 : 0)}");
            }
            ini.Save(_path);
            AppLogger.Info($"[MapCalibration] Saved X[{MinX:F0}..{MaxX:F0}] Y[{MinY:F0}..{MaxY:F0}]");
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[MapCalibration] Save failed", ex);
        }
    }

    /// <summary>
    /// Adopts the server's calibration if it is newer than the cached copy,
    /// rewriting the local file so the next launch starts correct without
    /// waiting for a connection. Returns true when something changed, so
    /// the caller knows to re-project anything already on screen.
    /// </summary>
    public bool AdoptFromServer(double minX, double maxX, double minY, double maxY, int revision)
        => AdoptFromServer(minX, maxX, minY, maxY, revision, null, null);

    /// <summary>[Multi-point] As above, plus the affine and the readings it was solved from (both null = a bounds-only calibration, which also clears any earlier affine).</summary>
    public bool AdoptFromServer(double minX, double maxX, double minY, double maxY, int revision,
        MapAffine? affine, IReadOnlyList<MapCalPoint>? points)
    {
        if (revision == Revision) return false;

        // Validated even though the server validates too. This is cheap,
        // and a zero span reaching WorldToScreen puts every marker at a
        // non-finite pixel, which throws during the layout pass and takes
        // the whole app down rather than just looking wrong.
        if (!double.IsFinite(minX) || !double.IsFinite(maxX) ||
            !double.IsFinite(minY) || !double.IsFinite(maxY) ||
            maxX - minX == 0 || maxY - minY == 0)
        {
            AppLogger.Warn($"[MapCalibration] Server sent an unusable calibration (revision {revision}) — keeping the cached one.");
            return false;
        }

        MinX = minX; MaxX = maxX; MinY = minY; MaxY = maxY;
        SetAffine(affine, points);                  // an unusable affine is dropped here and the bounds carry on
        Revision = revision;
        Save();
        AppLogger.Info($"[MapCalibration] Adopted server calibration revision {revision}: X[{MinX:F0}..{MaxX:F0}] Y[{MinY:F0}..{MaxY:F0}]" +
            (Affine is not null ? $", affine from {Points.Count} readings" : string.Empty));
        return true;
    }

    public void ResetToDefaults()
    {
        MinX = -557990.0; MaxX = 677010.0;
        MinY = -682048.0; MaxY = 547952.0;
        SetAffine(null, null);
    }

    /// <summary>
    /// Solves all four bounds from two (world position, map pixel) pairs.
    ///
    /// Each axis is an independent linear fit: world = min + pixel * scale.
    /// Two points give both unknowns exactly —
    ///     scale = (worldA - worldB) / (pixelA - pixelB)
    ///     min   = worldA - pixelA * scale
    /// which is why one point could never be enough: with a single pair,
    /// scale is a free variable and only the offset is determined.
    ///
    /// Rejects points too close together on either axis. The scale divides
    /// by the pixel separation, so a small one amplifies any error in
    /// clicking your own position — at 200px apart, being 5px off in the
    /// click skews the scale by 2.5%, which is thousands of units at the
    /// far edge of the map. Far apart on BOTH axes is what makes the fit
    /// trustworthy.
    /// </summary>
    public bool SolveFromTwoPoints(
        double worldAx, double worldAy, double pixelAx, double pixelAy,
        double worldBx, double worldBy, double pixelBx, double pixelBy,
        out double solvedMinX, out double solvedMaxX,
        out double solvedMinY, out double solvedMaxY,
        out string error)
    {
        error = string.Empty;
        solvedMinX = solvedMaxX = solvedMinY = solvedMaxY = 0;
        const double MinPixelSeparation = 800.0;

        double dpx = pixelAx - pixelBx;
        double dpy = pixelAy - pixelBy;

        if (Math.Abs(dpx) < MinPixelSeparation || Math.Abs(dpy) < MinPixelSeparation)
        {
            error = $"Points are too close to calibrate reliably " +
                    $"({Math.Abs(dpx):F0}px apart horizontally, {Math.Abs(dpy):F0}px vertically; " +
                    $"need at least {MinPixelSeparation:F0} on each). " +
                    "Take the second reading from the far side of the island, diagonally opposite the first.";
            return false;
        }

        double scaleX = (worldAx - worldBx) / dpx;
        double scaleY = (worldAy - worldBy) / dpy;

        double minX = worldAx - pixelAx * scaleX;
        double minY = worldAy - pixelAy * scaleY;
        double maxX = minX + scaleX * ImageWidth;
        double maxY = minY + scaleY * ImageHeight;

        if (!double.IsFinite(minX) || !double.IsFinite(maxX) ||
            !double.IsFinite(minY) || !double.IsFinite(maxY) ||
            maxX - minX == 0 || maxY - minY == 0)
        {
            error = "Calibration produced an unusable result. Check both points were taken where you were actually standing.";
            return false;
        }

        // Deliberately NOT applied or saved here. The solved values are
        // handed to the caller, which sends them to the server; the server
        // validates, bumps the revision and echoes them back, and
        // AdoptFromServer is what actually commits them. Applying locally
        // first would leave this client showing a calibration the server
        // might have rejected.
        solvedMinX = minX; solvedMaxX = maxX;
        solvedMinY = minY; solvedMaxY = maxY;
        return true;
    }

    /// <summary>
    /// Units-per-pixel on each axis. They should be near-identical on an
    /// unstretched map capture, so a large gap between them is a signal
    /// that one of the two calibration points was taken somewhere other
    /// than where the player actually stood.
    /// </summary>
    public (double X, double Y) UnitsPerPixel =>
        Affine is { } a ? a.UnitsPerPixel : ((MaxX - MinX) / ImageWidth, (MaxY - MinY) / ImageHeight);

    private static string R(double v) => v.ToString("R", CultureInfo.InvariantCulture);

    private void LoadAffineAndPoints(IniFile ini)
    {
        MapAffine? affine = null;
        if (ini.GetBool("affine", "enabled", false))
        {
            double a = Num(ini, "affine", "a"), b = Num(ini, "affine", "b"), c = Num(ini, "affine", "c");
            double d = Num(ini, "affine", "d"), e = Num(ini, "affine", "e"), f = Num(ini, "affine", "f");
            affine = new MapAffine(a, b, c, d, e, f);
        }

        var pts = new List<MapCalPoint>();
        int n = Math.Min(ini.GetInt("points", "count", 0), MapCalibrationMath.MaxPoints);
        for (int i = 0; i < n; i++)
        {
            var parts = ini.GetString("points", "p" + i.ToString(CultureInfo.InvariantCulture), string.Empty).Split(',');
            if (parts.Length < 4) continue;
            if (double.TryParse(parts[0], NumberStyles.Float, CultureInfo.InvariantCulture, out var wx) &&
                double.TryParse(parts[1], NumberStyles.Float, CultureInfo.InvariantCulture, out var wy) &&
                double.TryParse(parts[2], NumberStyles.Float, CultureInfo.InvariantCulture, out var px) &&
                double.TryParse(parts[3], NumberStyles.Float, CultureInfo.InvariantCulture, out var py) &&
                double.IsFinite(wx) && double.IsFinite(wy) && double.IsFinite(px) && double.IsFinite(py))
                pts.Add(new MapCalPoint(wx, wy, px, py, parts.Length < 5 || parts[4].Trim() != "0"));
        }
        SetAffine(affine, pts);
    }

    private static double Num(IniFile ini, string section, string key) =>
        double.TryParse(ini.GetString(section, key, string.Empty), NumberStyles.Float, CultureInfo.InvariantCulture, out var v) ? v : double.NaN;

    private static double ReadDouble(IniFile ini, string key, double def)
    {
        var raw = ini.GetString("bounds", key, string.Empty);
        return double.TryParse(raw, NumberStyles.Float, CultureInfo.InvariantCulture, out var v) ? v : def;
    }
}
