using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Linq;
using Avalonia;
using Avalonia.Media;
using Avalonia.Threading;
using IsleCompanion.App.ViewModels.Panels;

namespace IsleCompanion.App.ViewModels.Overlays;

/// <summary>One filled area on the mini-map, in map-image pixels: a circle or ellipse, a box, or a traced outline.</summary>
public readonly record struct MiniShape(int Kind, double CenterX, double CenterY, double RadiusX, double RadiusY,
                                        IReadOnlyList<Point>? Outline, string Fill, string Stroke)
{
    public const int Ellipse = 0, Box = 1, Polygon = 2;
}

/// <summary>A waypoint marker: its map-image pixel position and colour.</summary>
public readonly record struct MiniWaypoint(double X, double Y, string Color);

/// <summary>A heatmap region: its outline in map-image pixels, its fill brush and outline colour.</summary>
public readonly record struct MiniHeat(IReadOnlyList<Point> Points, IBrush Fill, string Stroke);

/// <summary>
/// [Overlays] The mini-map overlay's data: it just WATCHES the Map panel's own view model (live dots, your position and
/// facing, all already in map-image pixel space), so there is no second poll and no second copy of the calibration.
/// Raises <see cref="Changed"/> (coalesced, on the UI thread) whenever something it draws has moved.
/// </summary>
public sealed class MiniMapOverlayViewModel : IDisposable
{
    private readonly MapViewModel _map;
    private bool _pending;
    private double _zoom = 0.12;

    public event Action? Changed;

    public MiniMapOverlayViewModel(MapViewModel map)
    {
        _map = map;
        _map.PropertyChanged += OnMapPropertyChanged;
        _map.Dots.CollectionChanged += OnDotsChanged;
        _map.Zones.CollectionChanged += OnDotsChanged;
        _map.CustomZones.CollectionChanged += OnDotsChanged;
        _map.Waypoints.CollectionChanged += OnDotsChanged;
        _map.HeatRegions.CollectionChanged += OnDotsChanged;
    }

    /// <summary>View pixels per map-image pixel.</summary>
    public double Zoom
    {
        get => _zoom;
        set { if (Math.Abs(_zoom - value) > 1e-9) { _zoom = value; Notify(); } }
    }

    public bool HasSelf => _map.SelfPixel is not null;
    public double SelfX => _map.SelfPixel?.X ?? 0;
    public double SelfY => _map.SelfPixel?.Y ?? 0;
    public bool HasLook => _map.HasLookDirection;
    public double LookAngleDegrees => _map.LookAngleDegrees;

    /// <summary>Other players' dots (your own is drawn separately as the arrow). A copy, safe to enumerate while the map refreshes.</summary>
    public IReadOnlyList<(double X, double Y)> OtherDots()
    {
        double sx = SelfX, sy = SelfY;
        try
        {
            return _map.Dots
                .Select(d => (d.ScreenX, d.ScreenY))
                .Where(p => !HasSelf || Math.Abs(p.ScreenX - sx) > 1.0 || Math.Abs(p.ScreenY - sy) > 1.0)
                .ToList();
        }
        catch (InvalidOperationException) { return Array.Empty<(double, double)>(); }   // collection changed mid-copy; next frame is fine
    }

    // Each layer follows the Map panel's own toggle, so what the mini-map shows matches what the full map shows.

    /// <summary>Migration, mass-migration and sanctuary zones that are visible on the full map right now.</summary>
    public IReadOnlyList<MiniShape> Zones()
    {
        if (!_map.ShowZones) return Array.Empty<MiniShape>();
        try
        {
            var list = new List<MiniShape>();
            foreach (var z in _map.Zones)
            {
                if (!z.IsZoneVisible) continue;
                if (z.HasOutline)
                    list.Add(new MiniShape(MiniShape.Polygon, 0, 0, 0, 0, z.Outline.ToList(), z.ZoneFillColor, z.ZoneStrokeColor));
                else
                    list.Add(new MiniShape(z.IsBox ? MiniShape.Box : MiniShape.Ellipse, z.CenterX, z.CenterY, z.RadiusX, z.RadiusY, null, z.ZoneFillColor, z.ZoneStrokeColor));
            }
            return list;
        }
        catch (InvalidOperationException) { return Array.Empty<MiniShape>(); }
    }

    /// <summary>The admin-drawn Custom Zones, when the map is showing them.</summary>
    public IReadOnlyList<MiniShape> CustomZones()
    {
        if (!_map.ShowCustomZones) return Array.Empty<MiniShape>();
        try
        {
            return _map.CustomZones
                .Select(z => new MiniShape(z.IsBox ? MiniShape.Box : MiniShape.Ellipse,
                    z.Left + z.Width / 2, z.Top + z.Height / 2, z.Width / 2, z.Height / 2, null, z.FillColor, z.StrokeColor))
                .ToList();
        }
        catch (InvalidOperationException) { return Array.Empty<MiniShape>(); }
    }

    public IReadOnlyList<MiniWaypoint> Waypoints()
    {
        if (!_map.ShowWaypoints) return Array.Empty<MiniWaypoint>();
        try { return _map.Waypoints.Select(w => new MiniWaypoint(w.ScreenX, w.ScreenY, w.MarkerColor)).ToList(); }
        catch (InvalidOperationException) { return Array.Empty<MiniWaypoint>(); }
    }

    public IReadOnlyList<MiniHeat> HeatRegions()
    {
        if (!_map.ShowHeatmap) return Array.Empty<MiniHeat>();
        try { return _map.HeatRegions.Select(h => new MiniHeat(h.Points.ToList(), h.Fill, h.StrokeColor)).ToList(); }
        catch (InvalidOperationException) { return Array.Empty<MiniHeat>(); }
    }

    /// <summary>Your trail since you spawned, as polylines in map-image pixels.</summary>
    public IReadOnlyList<IReadOnlyList<Point>> TrailSegments()
    {
        if (!_map.ShowTrail) return Array.Empty<IReadOnlyList<Point>>();
        try { return _map.TrailSegments.Select(t => (IReadOnlyList<Point>)t.Points.ToList()).ToList(); }
        catch (InvalidOperationException) { return Array.Empty<IReadOnlyList<Point>>(); }
    }

    private void OnMapPropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName is nameof(MapViewModel.SelfPixel) or nameof(MapViewModel.LookAngleDegrees) or nameof(MapViewModel.HasLookDirection)
            or nameof(MapViewModel.TrailSegments)
            or nameof(MapViewModel.ShowZones) or nameof(MapViewModel.ShowCustomZones) or nameof(MapViewModel.ShowWaypoints)
            or nameof(MapViewModel.ShowHeatmap) or nameof(MapViewModel.ShowTrail))
            Notify();
    }

    private void OnDotsChanged(object? sender, System.Collections.Specialized.NotifyCollectionChangedEventArgs e) => Notify();

    // The map's poll loop raises its property changes from a background thread, and refreshes the dots with a Clear()
    // plus many Add()s - coalesce all of that into one UI-thread redraw.
    private void Notify()
    {
        if (_pending) return;
        _pending = true;
        Dispatcher.UIThread.Post(() => { _pending = false; Changed?.Invoke(); });
    }

    public void Dispose()
    {
        _map.PropertyChanged -= OnMapPropertyChanged;
        _map.Dots.CollectionChanged -= OnDotsChanged;
        _map.Zones.CollectionChanged -= OnDotsChanged;
        _map.CustomZones.CollectionChanged -= OnDotsChanged;
        _map.Waypoints.CollectionChanged -= OnDotsChanged;
        _map.HeatRegions.CollectionChanged -= OnDotsChanged;
    }
}
