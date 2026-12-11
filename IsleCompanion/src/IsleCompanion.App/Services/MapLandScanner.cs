using System;
using System.IO;
using System.Runtime.InteropServices;
using Avalonia;
using Avalonia.Media.Imaging;
using Avalonia.Platform;

namespace IsleCompanion.App.Services;

/// <summary>
/// [Map calibration] Decodes the bundled map image at a small size and hands the pixels to <see cref="MapLandMask"/>.
/// This is the only part of the land-suggestion feature that touches Avalonia, so if a build error ever points at it,
/// it is confined to <see cref="Scan"/>. Runs on a background thread and never throws: any failure is reported as a
/// reason string, and the calibration panel then simply shows no circle.
/// </summary>
public static class MapLandScanner
{
    /// <summary>Width the map is decoded to for scanning (about 20 map pixels per scanned pixel on a 7800 px map).</summary>
    public const int ScanWidth = 390;

    public static MapLandMask? Scan(Uri assetUri, double imageW, double imageH, out string problem)
    {
        problem = string.Empty;
        try
        {
            if (!AssetLoader.Exists(assetUri)) { problem = "the map image asset was not found"; return null; }

            WriteableBitmap bmp;
            using (var stream = AssetLoader.Open(assetUri))
                bmp = WriteableBitmap.DecodeToWidth(stream, ScanWidth, BitmapInterpolationMode.HighQuality);

            using (bmp)
            {
                int w = bmp.PixelSize.Width, h = bmp.PixelSize.Height;

                // The mask maps its cells onto the full-size image by simple proportion, so the picture must have the
                // same shape as the image the app expects (a different map size means the app's own constants need
                // updating too).
                if (Math.Abs((double)w / h - imageW / imageH) > 0.01)
                {
                    problem = "the map image's shape doesn't match the size the app expects";
                    return null;
                }

                var rgba = new byte[w * h * 4];
                using (var fb = bmp.Lock())
                {
                    bool bgra = fb.Format == PixelFormat.Bgra8888;
                    var row = new byte[w * 4];
                    for (int y = 0; y < h; y++)
                    {
                        Marshal.Copy(fb.Address + y * fb.RowBytes, row, 0, w * 4);
                        for (int x = 0; x < w; x++)
                        {
                            int s = x * 4, d = (y * w + x) * 4;
                            rgba[d]     = bgra ? row[s + 2] : row[s];
                            rgba[d + 1] = row[s + 1];
                            rgba[d + 2] = bgra ? row[s] : row[s + 2];
                            rgba[d + 3] = 255;
                        }
                    }
                }

                if (!MapLandMask.TryBuild(rgba, w, h, imageW, imageH, out var mask, out problem)) return null;
                AppLogger.Info($"[MapCal] Land scan: {mask!.LandFraction:P0} land, {mask.CandidateCount} places a suggestion circle can go.");
                return mask;
            }
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[MapCal] Land scan failed", ex);
            problem = "the map image could not be scanned";
            return null;
        }
    }
}
