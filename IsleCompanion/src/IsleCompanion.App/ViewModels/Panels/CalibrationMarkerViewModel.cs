using CommunityToolkit.Mvvm.ComponentModel;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// [Calibration survey] One reading drawn on the map while calibrating, coloured by how far the flat fit puts it from
/// where it was clicked: green under 4 m, amber 4-10 m, red over 10 m, grey when switched off. Together they show where
/// the map image is inaccurate. Same shape as MapDotViewModel: positioned in map-image pixels, with a counter-scale so
/// the marker keeps a constant on-screen size at any zoom.
/// </summary>
public sealed partial class CalibrationMarkerViewModel : ObservableObject
{
    public double ScreenX { get; }
    public double ScreenY { get; }
    public string FillColor { get; }
    public string Label { get; }
    public string Tip { get; }

    [ObservableProperty] private double _scale;

    public CalibrationMarkerViewModel(double screenX, double screenY, double scale, string fillColor, string label, string tip)
    {
        ScreenX = screenX; ScreenY = screenY; _scale = scale; FillColor = fillColor; Label = label; Tip = tip;
    }
}
