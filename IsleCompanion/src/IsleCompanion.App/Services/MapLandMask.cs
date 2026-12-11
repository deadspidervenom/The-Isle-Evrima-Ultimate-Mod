using System;
using System.Collections.Generic;

namespace IsleCompanion.App.Services;

/// <summary>A spot on the map image suggested for the next calibration reading: a circle centre and radius, in map-image pixels.</summary>
public readonly record struct MapSuggestedSpot(double X, double Y, double Radius);

/// <summary>
/// [Map calibration] A coarse land/sea picture of the map image, used to suggest where the next calibration reading
/// should be taken. Pure maths on a pixel buffer: no UI, no files (MapLandScanner does the decoding).
///
/// Why it exists: the old "go to the bottom-right corner" hint assumed land reaches every corner of the image. On a
/// map where it doesn't, the hint could never be satisfied. This instead finds real land that is far from the readings
/// already taken, which is what a good calibration needs (readings spread as widely as possible).
///
/// It works from the image itself, never from remembered numbers, so a different map gets its own result:
///  - The sea colour is SAMPLED from the image's outer edge, not hard-coded. If the edge isn't one consistent colour
///    (a shaded sea, a border, labels) it gives up and says so, rather than guess.
///  - Land = not the sea colour, and not blue-dominant water (lakes). A result that is almost all land or almost all
///    sea is rejected as "couldn't tell them apart".
///  - A spot is only offered where most of the circle around it is land, so lakes, rivers and lone rocks are avoided.
/// </summary>
public sealed class MapLandMask
{
    /// <summary>How far (in 0-255 RGB distance) a pixel may be from the sampled sea colour and still count as sea.</summary>
    public const double SeaTolerance = 24.0;

    /// <summary>The share of edge pixels that must match the sampled sea colour for the sea to be considered one colour.</summary>
    public const double EdgeAgreement = 0.90;

    /// <summary>Radius of the suggestion circle, in map-image pixels (about 430 m on Gateway).</summary>
    public const double SpotRadiusPixels = 300.0;

    /// <summary>Share of the circle that must be land for the spot to be offered.</summary>
    public const double MinLandFraction = 0.85;

    /// <summary>Candidate spots are tried every this many mask cells.</summary>
    private const int CandidateStrideCells = 2;

    private readonly bool[] _land;
    private readonly List<(double X, double Y)> _candidates = new();
    private (double X, double Y) _landCentroid;

    public int Width { get; }
    public int Height { get; }
    public double ImageWidth { get; }
    public double ImageHeight { get; }

    /// <summary>Share of the image that was judged to be land (for logging and sanity checks).</summary>
    public double LandFraction { get; }

    /// <summary>How many places a circle could be offered (0 means the map has no land big enough).</summary>
    public int CandidateCount => _candidates.Count;

    private MapLandMask(bool[] land, int w, int h, double imageW, double imageH, double landFraction)
    {
        _land = land; Width = w; Height = h; ImageWidth = imageW; ImageHeight = imageH; LandFraction = landFraction;
    }

    /// <param name="rgba">Opaque pixels, 4 bytes each in R,G,B,A order, row after row with no padding.</param>
    /// <param name="imageW">Width of the full map image in pixels (the space readings are clicked in).</param>
    public static bool TryBuild(byte[] rgba, int w, int h, double imageW, double imageH, out MapLandMask? mask, out string problem)
    {
        mask = null;
        problem = string.Empty;
        if (w < 32 || h < 32 || rgba.Length < w * h * 4) { problem = "the map image was too small to scan"; return false; }

        // 1. The sea colour: median of the outer ring of pixels.
        var ringR = new List<int>(); var ringG = new List<int>(); var ringB = new List<int>();
        void Ring(int x, int y) { int i = (y * w + x) * 4; ringR.Add(rgba[i]); ringG.Add(rgba[i + 1]); ringB.Add(rgba[i + 2]); }
        for (int x = 0; x < w; x++) { Ring(x, 0); Ring(x, h - 1); }
        for (int y = 1; y < h - 1; y++) { Ring(0, y); Ring(w - 1, y); }
        double seaR = Median(ringR), seaG = Median(ringG), seaB = Median(ringB);

        int agree = 0;
        for (int i = 0; i < ringR.Count; i++)
            if (Dist(ringR[i], ringG[i], ringB[i], seaR, seaG, seaB) <= SeaTolerance) agree++;
        if (agree < EdgeAgreement * ringR.Count)
        {
            problem = "the edge of the map image is not one consistent sea colour, so land can't be told apart from sea";
            return false;
        }

        // 2. Land = not sea, and not blue-dominant water.
        var land = new bool[w * h];
        int landCount = 0;
        double sumX = 0, sumY = 0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                int i = (y * w + x) * 4;
                int r = rgba[i], g = rgba[i + 1], b = rgba[i + 2];
                bool notSea = Dist(r, g, b, seaR, seaG, seaB) > SeaTolerance;
                bool blueWater = b > g + 12 && b > r + 30;
                if (notSea && !blueWater) { land[y * w + x] = true; landCount++; sumX += x; sumY += y; }
            }
        double fraction = landCount / (double)(w * h);
        if (fraction < 0.02 || fraction > 0.85)
        {
            problem = $"the scan found {fraction:P0} land, which doesn't look like a map with an island on it";
            return false;
        }

        var m = new MapLandMask(land, w, h, imageW, imageH, fraction);
        m._landCentroid = ((sumX / landCount + 0.5) * imageW / w, (sumY / landCount + 0.5) * imageH / h);
        m.BuildCandidates();
        if (m.CandidateCount == 0)
        {
            problem = "no stretch of land on the map is big enough to suggest";
            return false;
        }
        mask = m;
        return true;
    }

    /// <summary>True when the map-image pixel is land.</summary>
    public bool IsLand(double imageX, double imageY)
    {
        int x = (int)(imageX / ImageWidth * Width), y = (int)(imageY / ImageHeight * Height);
        return x >= 0 && y >= 0 && x < Width && y < Height && _land[y * Width + x];
    }

    private void BuildCandidates()
    {
        double cellW = ImageWidth / Width, cellH = ImageHeight / Height;
        int rx = (int)Math.Ceiling(SpotRadiusPixels / cellW), ry = (int)Math.Ceiling(SpotRadiusPixels / cellH);

        // The cells of one circle, as offsets from its centre.
        var offsets = new List<(int dx, int dy)>();
        for (int dy = -ry; dy <= ry; dy++)
            for (int dx = -rx; dx <= rx; dx++)
            {
                double px = dx * cellW, py = dy * cellH;
                if (px * px + py * py <= SpotRadiusPixels * SpotRadiusPixels) offsets.Add((dx, dy));
            }

        for (int cy = ry; cy < Height - ry; cy += CandidateStrideCells)
            for (int cx = rx; cx < Width - rx; cx += CandidateStrideCells)
            {
                if (!_land[cy * Width + cx]) continue;
                int hits = 0;
                foreach (var (dx, dy) in offsets) if (_land[(cy + dy) * Width + cx + dx]) hits++;
                if (hits >= MinLandFraction * offsets.Count)
                    _candidates.Add(((cx + 0.5) * cellW, (cy + 0.5) * cellH));
            }
    }

    /// <summary>Within this distance of an existing reading a spot gets no "probe here" bonus (it would be nearly on top of it).</summary>
    public const double BonusMinSeparationPixels = 350.0;

    /// <summary>
    /// The best place for the next reading: land that is as far as possible from every reading already taken (or, for
    /// the very first reading, as far as possible from the middle of the land), skipping anywhere near a spot the
    /// user has already said "not here" to. Null when nowhere qualifies.
    /// </summary>
    /// <param name="bonus">
    /// Optional extra worth (in pixels of distance) of a spot because the readings around it disagree with each other,
    /// i.e. the map's error changes quickly there and more readings would teach the most. Ignored for spots nearly on
    /// top of an existing reading.
    /// </param>
    public MapSuggestedSpot? FindSpot(IReadOnlyList<(double X, double Y)> existing, IReadOnlyList<(double X, double Y)> rejected,
                                      Func<double, double, double>? bonus = null)
    {
        double bestScore = -1, bx = 0, by = 0;
        double rejectRadius = SpotRadiusPixels * 2;
        foreach (var (x, y) in _candidates)
        {
            bool skip = false;
            foreach (var r in rejected)
                if (Dist2(x, y, r.X, r.Y) < rejectRadius * rejectRadius) { skip = true; break; }
            if (skip) continue;

            double nearest2 = double.MaxValue;
            if (existing.Count == 0) nearest2 = Dist2(x, y, _landCentroid.X, _landCentroid.Y);
            else foreach (var e in existing) nearest2 = Math.Min(nearest2, Dist2(x, y, e.X, e.Y));

            double nearest = Math.Sqrt(nearest2);
            double score = nearest;
            if (bonus is not null && existing.Count > 0 && nearest >= BonusMinSeparationPixels) score += bonus(x, y);

            if (score > bestScore) { bestScore = score; bx = x; by = y; }
        }
        return bestScore < 0 ? null : new MapSuggestedSpot(bx, by, SpotRadiusPixels);
    }

    private static double Dist2(double ax, double ay, double bx, double by) => (ax - bx) * (ax - bx) + (ay - by) * (ay - by);

    private static double Dist(double r1, double g1, double b1, double r2, double g2, double b2) =>
        Math.Sqrt((r1 - r2) * (r1 - r2) + (g1 - g2) * (g1 - g2) + (b1 - b2) * (b1 - b2));

    private static double Median(List<int> values)
    {
        var a = values.ToArray();
        Array.Sort(a);
        return a[a.Length / 2];
    }
}
