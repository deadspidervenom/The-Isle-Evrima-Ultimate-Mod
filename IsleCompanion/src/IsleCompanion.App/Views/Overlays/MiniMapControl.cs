using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Globalization;
using System.Threading.Tasks;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Media;
using Avalonia.Media.Imaging;
using Avalonia.Platform;
using Avalonia.Threading;
using IsleCompanion.App.Services;
using IsleCompanion.App.Utils;
using IsleCompanion.App.ViewModels.Overlays;

namespace IsleCompanion.App.Views.Overlays;

/// <summary>
/// The map picture the mini-map crops from. Decoded ONCE, at half resolution (the Map panel keeps its own copy), on a
/// background thread; the mini-map shows "Loading map…" until it arrives. Half resolution is still crisp at the
/// mini-map's zoom range.
/// </summary>
internal static class MiniMapImage
{
    private const int DecodeWidth = 3900;
    private static Task? s_load;
    public static Bitmap? Bitmap { get; private set; }

    public static Task EnsureLoadedAsync() => s_load ??= Task.Run(() =>
    {
        try
        {
            var uri = new Uri("avares://IsleCompanion/Assets/gateway-map.webp");
            if (!AssetLoader.Exists(uri)) { AppLogger.Warn("[Overlays] Mini-map: map asset not found"); return; }
            using var stream = AssetLoader.Open(uri);
            Bitmap = Bitmap.DecodeToWidth(stream, DecodeWidth);
        }
        catch (Exception ex) { AppLogger.Warn("[Overlays] Mini-map: map image failed to decode", ex); }
    });
}

/// <summary>
/// The mini-map overlay's picture: a rounded square showing the map around the player, who stays at the centre as the
/// map scrolls under them, with a facing arrow and the other players' dots. Drawn directly (no 7800 px canvas), so it
/// costs one cropped DrawImage per frame. All geometry comes from MiniMapMath.
/// </summary>
public sealed class MiniMapControl : Control
{
    private static readonly IBrush Backdrop = new SolidColorBrush(Color.Parse("#F00B1A1C"));
    private static readonly IBrush OtherDot = new SolidColorBrush(Color.Parse("#FFFFA040"));
    private static readonly IPen Frame = new Pen(new SolidColorBrush(Color.Parse("#FF3FC4B5")), 3);
    private static readonly IPen Outline = new Pen(Brushes.Black, 1.5);
    private static readonly IBrush Dim = new SolidColorBrush(Color.Parse("#FFB5C7C5"));
    private static readonly StreamGeometry Arrow = BuildArrow();

    private MiniMapOverlayViewModel? _vm;

    // Colours arrive as "#AARRGGBB" strings; parse each once.
    private static readonly ConcurrentDictionary<string, IBrush> Brushes_ = new();
    private static IBrush BrushFor(string argb) =>
        Brushes_.GetOrAdd(argb, a => Color.TryParse(a, out var c) ? new SolidColorBrush(c) : Brushes.Transparent);
    private static readonly ConcurrentDictionary<string, IPen> Pens_ = new();
    private static IPen PenFor(string argb, double thickness) =>
        Pens_.GetOrAdd(argb + "|" + thickness, _ => new Pen(BrushFor(argb), thickness));
    private static readonly StreamGeometry Diamond = BuildDiamond();

    private static StreamGeometry BuildDiamond()
    {
        var g = new StreamGeometry();
        using var c = g.Open();
        c.BeginFigure(new Point(0, -6), true);
        c.LineTo(new Point(6, 0));
        c.LineTo(new Point(0, 6));
        c.LineTo(new Point(-6, 0));
        c.EndFigure(true);
        return g;
    }

    private static StreamGeometry PolygonGeometry(MiniMapView view, IReadOnlyList<Point> pts, bool closed)
    {
        var g = new StreamGeometry();
        using var c = g.Open();
        for (int i = 0; i < pts.Count; i++)
        {
            var (x, y) = MiniMapMath.ToView(view, pts[i].X, pts[i].Y);
            if (i == 0) c.BeginFigure(new Point(x, y), closed);
            else c.LineTo(new Point(x, y));
        }
        c.EndFigure(closed);
        return g;
    }

    private static void DrawShape(DrawingContext ctx, MiniMapView view, MiniShape sh, Size size)
    {
        var fill = BrushFor(sh.Fill);
        var pen = PenFor(sh.Stroke, 1.5);
        if (sh.Kind == MiniShape.Polygon)
        {
            if (sh.Outline is { Count: >= 3 } o) ctx.DrawGeometry(fill, pen, PolygonGeometry(view, o, true));
            return;
        }
        var (cx, cy) = MiniMapMath.ToView(view, sh.CenterX, sh.CenterY);
        double rx = sh.RadiusX * view.Scale, ry = sh.RadiusY * view.Scale;
        if (cx + rx < 0 || cy + ry < 0 || cx - rx > size.Width || cy - ry > size.Height) return;   // wholly off screen
        if (sh.Kind == MiniShape.Box) ctx.DrawRectangle(fill, pen, new Rect(cx - rx, cy - ry, rx * 2, ry * 2));
        else ctx.DrawEllipse(fill, pen, new Point(cx, cy), rx, ry);
    }

    private static StreamGeometry BuildArrow()
    {
        var g = new StreamGeometry();
        using var c = g.Open();
        c.BeginFigure(new Point(11, 0), true);
        c.LineTo(new Point(-7, -7));
        c.LineTo(new Point(-3.5, 0));
        c.LineTo(new Point(-7, 7));
        c.EndFigure(true);
        return g;
    }

    protected override void OnDataContextChanged(EventArgs e)
    {
        base.OnDataContextChanged(e);
        if (_vm is not null) _vm.Changed -= OnVmChanged;
        _vm = DataContext as MiniMapOverlayViewModel;
        if (_vm is not null) _vm.Changed += OnVmChanged;
        InvalidateVisual();

        _ = MiniMapImage.EnsureLoadedAsync().ContinueWith(_ => Dispatcher.UIThread.Post(InvalidateVisual), TaskScheduler.Default);
    }

    private void OnVmChanged() => InvalidateVisual();

    public override void Render(DrawingContext ctx)
    {
        var size = Bounds.Size;
        var rect = new Rect(size);
        var rounded = new RoundedRect(rect, 14);

        using (ctx.PushClip(rounded))
        {
            ctx.FillRectangle(Backdrop, rect);

            var vm = _vm;
            var bmp = MiniMapImage.Bitmap;
            if (vm is null || !vm.HasSelf)
            {
                DrawCentered(ctx, size, "Waiting for position…");
            }
            else if (bmp is null)
            {
                DrawCentered(ctx, size, "Loading map…");
            }
            else
            {
                var view = MiniMapMath.Compute(vm.SelfX, vm.SelfY, size.Width, size.Height, vm.Zoom);
                if (MiniMapMath.TryClip(view, out var sx, out var sy, out var sw, out var sh, out var dx, out var dy, out var dw, out var dh))
                {
                    double k = bmp.PixelSize.Width / MiniMapMath.ImageWidth;      // map-image px -> decoded-bitmap px
                    ctx.DrawImage(bmp, new Rect(sx * k, sy * k, sw * k, sh * k), new Rect(dx, dy, dw, dh));
                }

                // Same layers as the full map, drawn under the people so players stay readable.
                foreach (var h in vm.HeatRegions())
                    if (h.Points.Count >= 3) ctx.DrawGeometry(h.Fill, PenFor(h.Stroke, 1.5), PolygonGeometry(view, h.Points, true));
                foreach (var zoneShape in vm.Zones()) DrawShape(ctx, view, zoneShape, size);
                foreach (var customShape in vm.CustomZones()) DrawShape(ctx, view, customShape, size);

                var trailPen = PenFor("#FF4FC3F7", 2);
                foreach (var seg in vm.TrailSegments())
                    if (seg.Count >= 2) ctx.DrawGeometry(null, trailPen, PolygonGeometry(view, seg, false));

                foreach (var w in vm.Waypoints())
                {
                    var (wx, wy) = MiniMapMath.ToView(view, w.X, w.Y);
                    if (wx < -8 || wy < -8 || wx > size.Width + 8 || wy > size.Height + 8) continue;
                    using (ctx.PushTransform(Matrix.CreateTranslation(wx, wy)))
                        ctx.DrawGeometry(BrushFor(w.Color), Outline, Diamond);
                }

                foreach (var (mx, my) in vm.OtherDots())
                {
                    var (px, py) = MiniMapMath.ToView(view, mx, my);
                    if (px < -6 || py < -6 || px > size.Width + 6 || py > size.Height + 6) continue;
                    ctx.DrawEllipse(OtherDot, Outline, new Point(px, py), 4.5, 4.5);
                }

                // You: always at the centre, an arrow pointing the way you're facing (or a plain disc if the server sent no facing).
                var centre = new Point(size.Width / 2, size.Height / 2);
                if (vm.HasLook)
                {
                    double rad = vm.LookAngleDegrees * Math.PI / 180.0;
                    using (ctx.PushTransform(Matrix.CreateRotation(rad) * Matrix.CreateTranslation(centre.X, centre.Y)))
                        ctx.DrawGeometry(Brushes.White, Outline, Arrow);
                }
                else
                {
                    ctx.DrawEllipse(Brushes.White, Outline, centre, 6, 6);
                }

                var north = new FormattedText("N", CultureInfo.InvariantCulture, FlowDirection.LeftToRight, Typeface.Default, 13, Brushes.White);
                ctx.DrawText(north, new Point(size.Width / 2 - north.Width / 2, 5));
            }
        }

        ctx.DrawRectangle(null, Frame, rounded);
    }

    private static void DrawCentered(DrawingContext ctx, Size size, string text)
    {
        var ft = new FormattedText(text, CultureInfo.InvariantCulture, FlowDirection.LeftToRight, Typeface.Default, 14, Dim);
        ctx.DrawText(ft, new Point((size.Width - ft.Width) / 2, (size.Height - ft.Height) / 2));
    }
}
