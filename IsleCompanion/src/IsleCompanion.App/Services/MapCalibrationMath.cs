using System;
using System.Collections.Generic;
using System.Linq;
using System.Text.Json.Nodes;

namespace IsleCompanion.App.Services;

/// <summary>
/// The world -> map-image transform as a full affine: pixelX = A*wx + B*wy + C, pixelY = D*wx + E*wy + F.
/// The old four-bounds calibration is the special case B = D = 0 (see <see cref="FromBounds"/>); the extra terms are what
/// absorb a slightly rotated or skewed map image, which no amount of care with two points could ever fix.
/// </summary>
public readonly record struct MapAffine(double A, double B, double C, double D, double E, double F)
{
    /// <summary>The old axis-aligned bounds expressed as an affine, for an image of the given pixel size.</summary>
    public static MapAffine FromBounds(double minX, double maxX, double minY, double maxY, double imageW, double imageH)
    {
        double a = imageW / (maxX - minX), e = imageH / (maxY - minY);
        return new MapAffine(a, 0, -minX * a, 0, e, -minY * e);
    }

    public (double X, double Y) Apply(double wx, double wy) => (A * wx + B * wy + C, D * wx + E * wy + F);

    public double Determinant => A * E - B * D;

    public bool IsUsable =>
        double.IsFinite(A) && double.IsFinite(B) && double.IsFinite(C) &&
        double.IsFinite(D) && double.IsFinite(E) && double.IsFinite(F) &&
        Math.Abs(Determinant) > 1e-15;

    /// <summary>The pixel -> world transform (same shape: world = inv.Apply(pixel)).</summary>
    public bool TryInvert(out MapAffine inverse)
    {
        double det = Determinant;
        if (!IsUsable) { inverse = default; return false; }
        double ia = E / det, ib = -B / det, id = -D / det, ie = A / det;
        inverse = new MapAffine(ia, ib, -(ia * C + ib * F), id, ie, -(id * C + ie * F));
        return true;
    }

    /// <summary>World units (1 unit = 1 cm in Unreal) covered by one map pixel along the image's X and Y axes.</summary>
    public (double X, double Y) UnitsPerPixel
    {
        get
        {
            if (!TryInvert(out var inv)) return (double.NaN, double.NaN);
            return (Math.Sqrt(inv.A * inv.A + inv.D * inv.D), Math.Sqrt(inv.B * inv.B + inv.E * inv.E));
        }
    }

    /// <summary>The same transform as four axis-aligned bounds, ignoring any rotation: kept so older clients still get a sensible map.</summary>
    public bool TryToBounds(double imageW, double imageH, out double minX, out double maxX, out double minY, out double maxY)
    {
        minX = maxX = minY = maxY = 0;
        if (!IsUsable || Math.Abs(A) < 1e-15 || Math.Abs(E) < 1e-15) return false;
        minX = -C / A; maxX = minX + imageW / A;
        minY = -F / E; maxY = minY + imageH / E;
        return true;
    }
}

/// <summary>One calibration reading: where the server says you were (world), and where you say that is on the map image (pixel).</summary>
public sealed record MapCalPoint(double Wx, double Wy, double Px, double Py, bool Enabled = true);

/// <summary>How well one point agrees with the fit.</summary>
/// <param name="Used">Whether the point took part in the fit.</param>
/// <param name="ErrorMeters">Distance between where the fit puts this point and where it was clicked.</param>
/// <param name="ImprovementIfRemoved">How many times tighter the whole fit becomes if this point is dropped (1 = no change; null with fewer than 5 used points, where it can't be judged).</param>
/// <param name="Suspect">True for the one point that is probably a misclick: dropping it makes the fit far tighter.</param>
public sealed record MapCalPointResult(int Index, bool Used, double ErrorPx, double ErrorMeters, double? ImprovementIfRemoved, bool Suspect);

public sealed class MapCalFit
{
    public required MapAffine Affine { get; init; }
    public required IReadOnlyList<MapCalPointResult> Points { get; init; }
    public required int UsedCount { get; init; }
    public required double RmsMeters { get; init; }
    public required double MaxMeters { get; init; }
    /// <summary>The point most likely to be a misclick (the first one to check or disable), or -1 when none stands out.</summary>
    public required int SuspectIndex { get; init; }
    public required double RotationDegrees { get; init; }
    public required double ShearDegrees { get; init; }
    public required double ScaleDifferencePercent { get; init; }
    public required double MetersPerPixel { get; init; }
}

/// <summary>Which of the five recommended regions (four corners and the middle of the map image) have a point.</summary>
public readonly record struct MapCalCoverage(bool NorthWest, bool NorthEast, bool SouthWest, bool SouthEast, bool Middle)
{
    public int Count => (NorthWest ? 1 : 0) + (NorthEast ? 1 : 0) + (SouthWest ? 1 : 0) + (SouthEast ? 1 : 0) + (Middle ? 1 : 0);
}

/// <summary>
/// [Map calibration] Fits the world -> map-image transform to any number of (world, pixel) readings by least squares, and
/// reports how well each reading agrees with the result. Pure maths: no UI, no network.
///
/// Why this beats two points: two points solve the four unknowns exactly, so a misclick goes straight into the map and
/// nothing can reveal it. With 5+ points the fit averages the clicks, accounts for a slightly rotated image, and the
/// leave-one-out error points straight at a bad click.
/// </summary>
public static class MapCalibrationMath
{
    public const int MinPoints = 3;
    /// <summary>How many readings the panel asks for. Spread widely, 8 to 10 average out click error far better than 5.</summary>
    public const int RecommendedPoints = 8;
    public const int MaxPoints = 64;

    /// <summary>
    /// Misclick detection: a point is flagged when the error it alone accounts for (the drop in total squared error when it
    /// is removed) is at least this many times a normal click's error. Tuned empirically against simulated click noise.
    /// </summary>
    public static double SuspectScore { get; set; } = 4.0;

    /// <summary>The smallest click error (pixels) assumed to be normal, so a lucky tiny estimate from few points can't make ordinary noise look like an outlier.</summary>
    public static double NoiseFloorPixels { get; set; } = 4.0;

    public static bool TryFit(IReadOnlyList<MapCalPoint> points, out MapCalFit fit, out string error)
    {
        fit = null!;
        error = string.Empty;

        var used = new List<int>();
        for (int i = 0; i < points.Count; i++)
            if (points[i].Enabled && AllFinite(points[i])) used.Add(i);

        if (used.Count < MinPoints)
        {
            error = $"Need at least {MinPoints} enabled points to calibrate ({RecommendedPoints} recommended, spread across the island). You have {used.Count}.";
            return false;
        }
        if (!SolveLeastSquares(points, used, out var affine, out error)) return false;
        if (!affine.TryInvert(out _))
        {
            error = "Those points produce an unusable map (the transform collapses). Check each point was taken where you actually were.";
            return false;
        }

        var (upx, upy) = affine.UnitsPerPixel;
        double metersPerPixel = (upx + upy) / 2.0 / 100.0;        // Unreal units are centimetres

        // Residual of the full fit, per point and overall.
        var errPxAll = new double[points.Count];
        double sse = 0;
        for (int i = 0; i < points.Count; i++)
        {
            var (qx, qy) = affine.Apply(points[i].Wx, points[i].Wy);
            errPxAll[i] = Math.Sqrt((qx - points[i].Px) * (qx - points[i].Px) + (qy - points[i].Py) * (qy - points[i].Py));
            if (used.Contains(i)) sse += errPxAll[i] * errPxAll[i];
        }

        // Misclick detection. For each used point: refit without it and see how much tighter the REST become. (Judging a
        // point by how far it sits from a fit that already includes it hides the very error we want to see, and judging it
        // by a leave-one-out prediction is contaminated by every OTHER bad point and inflated at the map's corners.)
        // Needs 5+ points: with 4, removing any one leaves an exact 3-point fit that always looks perfect.
        var improvement = new double?[points.Count];
        int suspect = -1;
        double bestScore = SuspectScore;
        if (used.Count >= MinPoints + 2)
        {
            double sigmaFull = Math.Sqrt(sse / (2 * used.Count - 6));
            foreach (int i in used)
            {
                var without = used.Where(j => j != i).ToList();
                if (!SolveLeastSquares(points, without, out var a2, out _)) continue;
                double sse2 = 0;
                foreach (int j in without)
                {
                    var (qx, qy) = a2.Apply(points[j].Wx, points[j].Wy);
                    sse2 += (qx - points[j].Px) * (qx - points[j].Px) + (qy - points[j].Py) * (qy - points[j].Py);
                }
                double sigmaWithout = Math.Sqrt(sse2 / (2 * without.Count - 6));
                improvement[i] = sigmaWithout > 1e-9 ? sigmaFull / sigmaWithout : (sigmaFull > 1e-9 ? 1e9 : 1.0);

                double explained = Math.Max(0, sse - sse2);                       // error this point alone accounts for
                double score = Math.Sqrt(explained) / Math.Max(sigmaWithout, NoiseFloorPixels);
                if (score >= bestScore) { bestScore = score; suspect = i; }
            }
        }

        var results = new List<MapCalPointResult>(points.Count);
        double sumSq = 0, max = 0;
        for (int i = 0; i < points.Count; i++)
        {
            double errM = errPxAll[i] * metersPerPixel;
            bool isUsed = used.Contains(i);
            if (isUsed) { sumSq += errM * errM; max = Math.Max(max, errM); }
            results.Add(new MapCalPointResult(i, isUsed, errPxAll[i], errM, improvement[i], i == suspect));
        }

        double thetaX = Math.Atan2(affine.B, affine.A), thetaY = Math.Atan2(affine.D, affine.E);
        double lenX = Math.Sqrt(affine.A * affine.A + affine.B * affine.B), lenY = Math.Sqrt(affine.D * affine.D + affine.E * affine.E);

        fit = new MapCalFit
        {
            Affine = affine,
            Points = results,
            UsedCount = used.Count,
            RmsMeters = Math.Sqrt(sumSq / used.Count),
            MaxMeters = max,
            SuspectIndex = suspect,
            RotationDegrees = (thetaX - thetaY) / 2.0 * 180.0 / Math.PI,
            ShearDegrees = (thetaX + thetaY) / 2.0 * 180.0 / Math.PI,
            ScaleDifferencePercent = Math.Abs(lenX - lenY) / ((lenX + lenY) / 2.0) * 100.0,
            MetersPerPixel = metersPerPixel,
        };
        return true;
    }

    /// <summary>Ordinary least squares for the six affine coefficients, on mean-centred, normalised data so the huge world coordinates don't cost precision.</summary>
    private static bool SolveLeastSquares(IReadOnlyList<MapCalPoint> pts, IReadOnlyList<int> idx, out MapAffine affine, out string error)
    {
        affine = default;
        error = string.Empty;
        int n = idx.Count;
        double mx = 0, my = 0, mpx = 0, mpy = 0;
        foreach (var i in idx) { mx += pts[i].Wx; my += pts[i].Wy; mpx += pts[i].Px; mpy += pts[i].Py; }
        mx /= n; my /= n; mpx /= n; mpy /= n;

        double spread = 0;
        foreach (var i in idx) spread += (pts[i].Wx - mx) * (pts[i].Wx - mx) + (pts[i].Wy - my) * (pts[i].Wy - my);
        double s = Math.Sqrt(spread / n);
        if (!(s > 0)) { error = "All the points are in the same place."; return false; }

        double suu = 0, suv = 0, svv = 0, xu = 0, xv = 0, yu = 0, yv = 0;
        foreach (var i in idx)
        {
            double u = (pts[i].Wx - mx) / s, v = (pts[i].Wy - my) / s;
            double dx = pts[i].Px - mpx, dy = pts[i].Py - mpy;
            suu += u * u; suv += u * v; svv += v * v;
            xu += u * dx; xv += v * dx;
            yu += u * dy; yv += v * dy;
        }

        double det = suu * svv - suv * suv;
        // 1 - correlation^2: near zero when the points lie on a line, where the second direction is unconstrained.
        if (suu <= 0 || svv <= 0 || det / (suu * svv) < 1e-4)
        {
            error = "The points lie almost on a straight line, which can't pin down the whole map. Spread them out across the island.";
            return false;
        }

        double a = (xu * svv - xv * suv) / det, b = (suu * xv - suv * xu) / det;
        double d = (yu * svv - yv * suv) / det, e = (suu * yv - suv * yu) / det;
        double A = a / s, B = b / s, D = d / s, E = e / s;
        affine = new MapAffine(A, B, mpx - A * mx - B * my, D, E, mpy - D * mx - E * my);
        return affine.IsUsable;
    }

    private static bool AllFinite(MapCalPoint p) =>
        double.IsFinite(p.Wx) && double.IsFinite(p.Wy) && double.IsFinite(p.Px) && double.IsFinite(p.Py);

    /// <summary>Which of the four corners and the middle (in map-image terms) already have an enabled point.</summary>
    public static MapCalCoverage Coverage(IReadOnlyList<MapCalPoint> points, double imageW, double imageH)
    {
        bool nw = false, ne = false, sw = false, se = false, mid = false;
        foreach (var p in points)
        {
            if (!p.Enabled) continue;
            double fx = p.Px / imageW, fy = p.Py / imageH;
            bool west = fx < 0.35, east = fx > 0.65, north = fy < 0.35, south = fy > 0.65;
            if (west && north) nw = true;
            else if (east && north) ne = true;
            else if (west && south) sw = true;
            else if (east && south) se = true;
            else if (fx >= 0.35 && fx <= 0.65 && fy >= 0.35 && fy <= 0.65) mid = true;
        }
        return new MapCalCoverage(nw, ne, sw, se, mid);
    }

    /// <summary>The index of an existing point within <paramref name="minPixels"/> of this pixel, or -1.</summary>
    public static int NearbyPoint(IReadOnlyList<MapCalPoint> points, double px, double py, double minPixels)
    {
        for (int i = 0; i < points.Count; i++)
            if (Math.Sqrt((points[i].Px - px) * (points[i].Px - px) + (points[i].Py - py) * (points[i].Py - py)) < minPixels) return i;
        return -1;
    }

    // ── wire format: [{"wx":..,"wy":..,"px":..,"py":..,"on":true}, ...] ─────────────────────────────

    public static string ToJson(IReadOnlyList<MapCalPoint> points)
    {
        var arr = new JsonArray();
        foreach (var p in points)
            arr.Add(new JsonObject { ["wx"] = p.Wx, ["wy"] = p.Wy, ["px"] = p.Px, ["py"] = p.Py, ["on"] = p.Enabled });
        return arr.ToJsonString();
    }

    /// <summary>Reads a points array leniently: anything malformed is skipped, never thrown.</summary>
    public static List<MapCalPoint> FromJson(JsonNode? node)
    {
        var list = new List<MapCalPoint>();
        if (node is not JsonArray arr) return list;
        foreach (var n in arr)
        {
            if (list.Count >= MaxPoints) break;
            if (n is not JsonObject o) continue;
            try
            {
                var p = new MapCalPoint(
                    o["wx"]!.GetValue<double>(), o["wy"]!.GetValue<double>(),
                    o["px"]!.GetValue<double>(), o["py"]!.GetValue<double>(),
                    o["on"]?.GetValue<bool>() ?? true);
                if (AllFinite(p)) list.Add(p);
            }
            catch { /* skip this entry */ }
        }
        return list;
    }
}
