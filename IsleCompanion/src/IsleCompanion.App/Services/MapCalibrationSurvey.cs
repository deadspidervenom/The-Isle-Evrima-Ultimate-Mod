using System;
using System.Collections.Generic;
using System.Linq;

namespace IsleCompanion.App.Services;

/// <summary>How the calibration survey is going: is there enough data to learn where the map image is inaccurate?</summary>
/// <param name="Count">Enabled readings.</param>
/// <param name="FlatMeters">Typical error (RMS) a reading would have under the flat fit alone, judged leave-one-out (NaN while under the minimum).</param>
/// <param name="PredictedMeters">Typical error left if local corrections learned from the OTHER readings were applied, leave-one-out.</param>
/// <param name="PatchRadiusPixels">The correction radius that predicted best: roughly how far a reading's error carries.</param>
/// <param name="Enough">True when local corrections predict a held-out reading well enough to stop surveying.</param>
/// <param name="Hopeless">True when many readings in, local corrections still barely beat the flat fit: the errors change too quickly to learn.</param>
public sealed record MapSurveyStatus(int Count, double FlatMeters, double PredictedMeters, double PatchRadiusPixels,
                                     bool Enough, bool Hopeless, string Message);

/// <summary>
/// The map image is a stitched composite of screenshots and is locally misaligned
/// by up to ~20 m in patches, which no single flat (affine) fit can follow. The plan is to measure where it is wrong,
/// then place correction pins. This class answers "do we have enough readings yet?" and "where should the next one go?".
/// Pure maths: no UI, no files.
///
/// "Enough" is judged by leave-one-out prediction: hide each reading, refit the flat map from the rest, predict the hidden
/// reading's leftover error from nearby readings' leftover errors (a distance-weighted average that fades to nothing at a
/// radius), and see how far off that prediction is. If hidden readings are predicted well, the pattern is learnable and
/// more readings stop paying off; if they are not, the readings are too sparse (keep going) or the errors change too fast
/// (say so after many readings).
/// </summary>
public static class MapCalibrationSurvey
{
    /// <summary>Fewest readings before a leave-one-out judgement means anything.</summary>
    public const int MinReadings = 12;

    /// <summary>A hidden reading predicted to within this many metres (typical) counts as "learnable".</summary>
    public const double EnoughMeters = 4.0;

    /// <summary>After this many readings, if corrections still don't clearly beat the flat fit, report the errors as not learnable.</summary>
    public const int HopelessAfter = 30;

    /// <summary>Most extra distance (pixels) the "readings here disagree" bonus can add to a suggested spot's score.</summary>
    public const double GapBonusMaxPixels = 1500.0;

    // The predictor is kernel ridge regression: each reading's leftover error spreads out around it as a smooth bump of
    // a given width (the length scale), the bumps are combined so every reading is reproduced, and a "stiffness" term
    // keeps the result calm where readings are sparse or noisy. Far from every reading the prediction fades to zero, i.e.
    // back to the plain flat fit, so it can never invent a big correction out of nothing. Several widths and stiffnesses
    // are tried and the best one on the held-out readings is reported.
    private static readonly double[] LengthScalesPixels = { 600, 1000, 1600, 2600 };
    private static readonly double[] Stiffnesses = { 0.05, 0.25, 1.0 };

    private readonly record struct Residual(double Px, double Py, double Rx, double Ry);

    public static MapSurveyStatus Evaluate(IReadOnlyList<MapCalPoint> points, double metersPerPixel)
    {
        double mpp = double.IsFinite(metersPerPixel) && metersPerPixel > 0 ? metersPerPixel : 1.43;
        var used = points.Where(p => p.Enabled).ToList();
        int n = used.Count;
        if (n < MinReadings)
            return new MapSurveyStatus(n, double.NaN, double.NaN, 0, false, false,
                $"Survey: {n} of the {MinReadings} readings needed before the app can judge how learnable the map's errors are. Keep going.");

        int models = LengthScalesPixels.Length * Stiffnesses.Length;
        var sumSqPred = new double[models];
        double sumSqFlat = 0;
        int counted = 0;
        for (int i = 0; i < n; i++)
        {
            var others = new List<MapCalPoint>(n - 1);
            for (int j = 0; j < n; j++) if (j != i) others.Add(used[j]);
            if (!MapCalibrationMath.TryFit(others, out var fitI, out _)) continue;

            var aff = fitI.Affine;
            var res = new Residual[others.Count];
            for (int j = 0; j < others.Count; j++)
            {
                var (x, y) = aff.Apply(others[j].Wx, others[j].Wy);
                res[j] = new Residual(others[j].Px, others[j].Py, x - others[j].Px, y - others[j].Py);
            }
            var (hx, hy) = aff.Apply(used[i].Wx, used[i].Wy);
            double rix = hx - used[i].Px, riy = hy - used[i].Py;
            sumSqFlat += rix * rix + riy * riy;
            for (int li = 0; li < LengthScalesPixels.Length; li++)
                for (int si = 0; si < Stiffnesses.Length; si++)
                {
                    var (qx, qy) = Predict(res, used[i].Px, used[i].Py, LengthScalesPixels[li], Stiffnesses[si]);
                    double ex = rix - qx, ey = riy - qy;
                    sumSqPred[li * Stiffnesses.Length + si] += ex * ex + ey * ey;
                }
            counted++;
        }
        if (counted == 0)
            return new MapSurveyStatus(n, double.NaN, double.NaN, 0, false, false, $"Survey: {n} readings, but the flat fit could not be repeated without one of them.");

        int best = 0;
        for (int k = 1; k < models; k++) if (sumSqPred[k] < sumSqPred[best]) best = k;
        double bestLength = LengthScalesPixels[best / Stiffnesses.Length];
        double flat = Math.Sqrt(sumSqFlat / counted) * mpp;
        double pred = Math.Sqrt(sumSqPred[best] / counted) * mpp;
        double patchM = bestLength * mpp;

        bool enough = pred <= EnoughMeters;
        bool hopeless = !enough && n >= HopelessAfter && pred > 0.8 * flat;

        string msg;
        if (enough)
            msg = $"Enough readings: with {n}, corrections learned from the others would leave a typical {pred:F1} m (flat fit alone: {flat:F1} m). You can stop surveying.";
        else if (hopeless)
            msg = $"Even with {n} readings, corrections predict only a typical {pred:F1} m against {flat:F1} m for the flat fit. The map's errors change too quickly for this many readings to pin down.";
        else
            msg = $"Survey: {n} readings. A new spot would be about {flat:F1} m off with the flat fit; corrections learned from the other readings would leave about {pred:F1} m " +
                  $"(errors carry about {patchM:F0} m). Goal: {EnoughMeters:F0} m or less.";
        return new MapSurveyStatus(n, flat, pred, bestLength, enough, hopeless, msg);
    }

    /// <summary>
    /// Where the readings around a spot disagree most, as a pixel bonus for the suggestion circle: a place between readings
    /// whose leftover errors differ a lot is where the error changes quickly, so another reading there teaches the most.
    /// </summary>
    public static Func<double, double, double> BuildGapBonus(IReadOnlyList<MapCalPoint> points, MapAffine affine)
    {
        var r = points.Where(p => p.Enabled).Select(p =>
        {
            var (x, y) = affine.Apply(p.Wx, p.Wy);
            return new Residual(p.Px, p.Py, x - p.Px, y - p.Py);
        }).ToArray();

        var disagree = new double[r.Length];
        for (int i = 0; i < r.Length; i++)
            for (int j = 0; j < r.Length; j++)
            {
                if (i == j) continue;
                if (Dist(r[i].Px, r[i].Py, r[j].Px, r[j].Py) > 2000) continue;
                disagree[i] = Math.Max(disagree[i], Dist(r[i].Rx, r[i].Ry, r[j].Rx, r[j].Ry));
            }

        return (x, y) =>
        {
            double best = 0;
            for (int i = 0; i < r.Length; i++)
            {
                double d = Dist(x, y, r[i].Px, r[i].Py);
                if (d > 1500) continue;
                best = Math.Max(best, Math.Min(1.0, disagree[i] / 20.0) * (1.0 - d / 1500.0));
            }
            return best * GapBonusMaxPixels;
        };
    }

    /// <summary>Predicts the leftover error at (x, y) from the other readings' leftover errors (kernel ridge regression).</summary>
    private static (double X, double Y) Predict(Residual[] res, double x, double y, double length, double stiffness)
    {
        int n = res.Length;
        var chol = new double[n, n];
        // K + stiffness*I, then its Cholesky factor (lower triangle). K is a Gaussian bump kernel: symmetric positive definite.
        for (int i = 0; i < n; i++)
            for (int j = 0; j <= i; j++)
            {
                double d = Dist(res[i].Px, res[i].Py, res[j].Px, res[j].Py);
                double k = Math.Exp(-(d * d) / (2 * length * length));
                double sum = k + (i == j ? stiffness : 0.0);
                for (int m = 0; m < j; m++) sum -= chol[i, m] * chol[j, m];
                if (i == j)
                {
                    if (sum <= 1e-12) return (0, 0);
                    chol[i, i] = Math.Sqrt(sum);
                }
                else chol[i, j] = sum / chol[j, j];
            }

        var ax = Solve(chol, res.Select(r => r.Rx).ToArray());
        var ay = Solve(chol, res.Select(r => r.Ry).ToArray());
        double px = 0, py = 0;
        for (int i = 0; i < n; i++)
        {
            double d = Dist(x, y, res[i].Px, res[i].Py);
            double k = Math.Exp(-(d * d) / (2 * length * length));
            px += k * ax[i]; py += k * ay[i];
        }
        return (px, py);
    }

    /// <summary>Solves (L * L^T) v = b given the Cholesky factor L.</summary>
    private static double[] Solve(double[,] l, double[] b)
    {
        int n = b.Length;
        var y = new double[n];
        for (int i = 0; i < n; i++)
        {
            double sum = b[i];
            for (int j = 0; j < i; j++) sum -= l[i, j] * y[j];
            y[i] = sum / l[i, i];
        }
        var v = new double[n];
        for (int i = n - 1; i >= 0; i--)
        {
            double sum = y[i];
            for (int j = i + 1; j < n; j++) sum -= l[j, i] * v[j];
            v[i] = sum / l[i, i];
        }
        return v;
    }

    private static double Dist(double ax, double ay, double bx, double by) => Math.Sqrt((ax - bx) * (ax - bx) + (ay - by) * (ay - by));
}
