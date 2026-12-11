using System;

namespace IsleCompanion.App.Utils;

/// <summary>One mini-map frame: which part of the map image (in map-image pixels) is visible, and how big a map pixel is on screen.</summary>
public readonly record struct MiniMapView(double SrcX, double SrcY, double SrcW, double SrcH, double Scale);

/// <summary>
/// [Overlays] Mini-map geometry, kept free of any UI type so it can be tested on its own. The mini-map always keeps
/// the player in the CENTRE of the view (the map scrolls under them), at a fixed zoom, in the same 7800x7817 map-image
/// pixel space the Map panel's dots already use (MapViewModel.WorldToScreen), so nothing about calibration is
/// duplicated here.
/// </summary>
public static class MiniMapMath
{
    public const double ImageWidth = 7800.0;
    public const double ImageHeight = 7817.0;

    /// <param name="zoom">View pixels per map-image pixel (e.g. 0.12 means a 260 px view shows ~2166 map pixels).</param>
    public static MiniMapView Compute(double selfX, double selfY, double viewW, double viewH, double zoom)
    {
        if (!(zoom > 0)) zoom = 0.1;
        double srcW = viewW / zoom, srcH = viewH / zoom;
        return new MiniMapView(selfX - srcW / 2, selfY - srcH / 2, srcW, srcH, zoom);
    }

    /// <summary>A map-image point in view coordinates.</summary>
    public static (double X, double Y) ToView(MiniMapView v, double mapX, double mapY)
        => ((mapX - v.SrcX) * v.Scale, (mapY - v.SrcY) * v.Scale);

    /// <summary>
    /// The part of the view that actually has map under it. Near the map's edge the view reaches past the image; those
    /// areas stay empty rather than stretching. False when the view is entirely off the map.
    /// </summary>
    public static bool TryClip(MiniMapView v,
        out double srcX, out double srcY, out double srcW, out double srcH,
        out double destX, out double destY, out double destW, out double destH)
    {
        double x0 = Math.Max(v.SrcX, 0), y0 = Math.Max(v.SrcY, 0);
        double x1 = Math.Min(v.SrcX + v.SrcW, ImageWidth), y1 = Math.Min(v.SrcY + v.SrcH, ImageHeight);
        srcX = x0; srcY = y0; srcW = x1 - x0; srcH = y1 - y0;
        destX = (x0 - v.SrcX) * v.Scale; destY = (y0 - v.SrcY) * v.Scale;
        destW = srcW * v.Scale; destH = srcH * v.Scale;
        return srcW > 0 && srcH > 0;
    }
}
