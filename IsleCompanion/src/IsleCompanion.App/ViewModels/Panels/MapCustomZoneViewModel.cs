using System;
using System.ComponentModel;
using System.Globalization;
using CommunityToolkit.Mvvm.ComponentModel;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// One Custom Zone on the map. Holds the editable settings in world units and
/// the derived map-pixel geometry the view draws. Admins edit the settings;
/// everyone else only sees the result.
/// </summary>
public sealed partial class MapCustomZoneViewModel : ObservableObject
{
    public int Id { get; set; }

    [ObservableProperty] private string _name = "Zone";
    /// <summary>"circle" or "box".</summary>
    [ObservableProperty] private string _shape = "circle";
    [ObservableProperty] private double _worldX;
    [ObservableProperty] private double _worldY;
    /// <summary>Circle radius, or box half-width, in world units.</summary>
    [ObservableProperty] private double _radiusX = 8000;
    /// <summary>Box half-height in world units. Follows RadiusX for circles.</summary>
    [ObservableProperty] private double _radiusY = 8000;
    [ObservableProperty] private string _color = "#FF8C00";
    [ObservableProperty] private bool _isSelected;
    [ObservableProperty] private bool _visited;

    // Derived, in map pixels.
    [ObservableProperty] private double _left;
    [ObservableProperty] private double _top;
    [ObservableProperty] private double _width;
    [ObservableProperty] private double _height;
    [ObservableProperty] private string _fillColor = "#55FF8C00";
    [ObservableProperty] private string _strokeColor = "#FFFF8C00";
    [ObservableProperty] private double _strokeThickness = 3;

    public bool IsBox => Shape == "box";
    public bool IsCircle => !IsBox;
    public string Description => Visited ? $"{Name} (visited)" : Name;

    /// <summary>Raised when an edit changes what must be saved or redrawn.</summary>
    public event Action<MapCustomZoneViewModel>? Edited;

    // Text forms for the editor, validated on the way in. A value that does not
    // parse or is out of range is ignored and the box snaps back on the next read.
    public string RadiusXText
    {
        get => RadiusX.ToString("0", CultureInfo.InvariantCulture);
        set { if (TryRadius(value, out var v)) RadiusX = v; OnPropertyChanged(); }
    }
    public string RadiusYText
    {
        get => RadiusY.ToString("0", CultureInfo.InvariantCulture);
        set { if (TryRadius(value, out var v)) RadiusY = v; OnPropertyChanged(); }
    }
    public string ColorText
    {
        get => Color;
        set { if (IsHexColor(value)) Color = value.ToUpperInvariant(); OnPropertyChanged(); }
    }

    private static bool TryRadius(string? s, out double v) =>
        double.TryParse(s, NumberStyles.Float, CultureInfo.InvariantCulture, out v) && v >= 500 && v <= 500000;

    public static bool IsHexColor(string? s)
    {
        if (s is null || s.Length != 7 || s[0] != '#') return false;
        for (int i = 1; i < 7; i++) if (!Uri.IsHexDigit(s[i])) return false;
        return true;
    }

    protected override void OnPropertyChanged(PropertyChangedEventArgs e)
    {
        base.OnPropertyChanged(e);
        switch (e.PropertyName)
        {
            case nameof(Shape):
                if (IsCircle) RadiusY = RadiusX;
                OnPropertyChanged(nameof(IsBox));
                OnPropertyChanged(nameof(IsCircle));
                Edited?.Invoke(this);
                break;
            case nameof(RadiusX):
                if (IsCircle) RadiusY = RadiusX;
                OnPropertyChanged(nameof(RadiusXText));
                Edited?.Invoke(this);
                break;
            case nameof(RadiusY):
                OnPropertyChanged(nameof(RadiusYText));
                Edited?.Invoke(this);
                break;
            case nameof(Color):
                OnPropertyChanged(nameof(ColorText));
                Edited?.Invoke(this);
                break;
            case nameof(Name):
                OnPropertyChanged(nameof(Description));
                Edited?.Invoke(this);
                break;
            case nameof(WorldX):
            case nameof(WorldY):
                Edited?.Invoke(this);
                break;
            case nameof(Visited):
                OnPropertyChanged(nameof(Description));
                break;
        }
    }

    /// <summary>Recomputes the map-pixel geometry and colours. <paramref name="toScreen"/> is the map's world-to-pixel conversion.</summary>
    public void Recompute(Func<double, double, (double X, double Y)> toScreen)
    {
        var (cx, cy) = toScreen(WorldX, WorldY);
        var (ex, ey) = toScreen(WorldX + RadiusX, WorldY);
        var (fx, fy) = toScreen(WorldX, WorldY + RadiusY);
        double rx = Math.Sqrt((ex - cx) * (ex - cx) + (ey - cy) * (ey - cy));
        double ry = IsBox ? Math.Sqrt((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy)) : rx;
        if (!double.IsFinite(rx) || rx < 2) rx = 2;
        if (!double.IsFinite(ry) || ry < 2) ry = 2;

        Left = cx - rx; Top = cy - ry; Width = rx * 2; Height = ry * 2;

        string rgb = IsHexColor(Color) ? Color.Substring(1) : "FF8C00";
        // A zone the player has already visited is dimmed, so what is left stands out.
        FillColor = (Visited ? "#22" : "#55") + rgb;
        StrokeColor = "#FF" + rgb;
        StrokeThickness = IsSelected ? 7 : 3;
    }

    partial void OnIsSelectedChanged(bool value) => StrokeThickness = value ? 7 : 3;
}
