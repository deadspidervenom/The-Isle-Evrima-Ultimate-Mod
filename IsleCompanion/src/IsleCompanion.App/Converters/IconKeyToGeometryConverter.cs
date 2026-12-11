using System;
using System.Globalization;
using Avalonia;
using Avalonia.Data.Converters;
using Avalonia.Media;

namespace IsleCompanion.App.Converters;

/// <summary>
/// Looks up a <see cref="Geometry"/> resource from a
/// <c>PanelViewModelBase.IconKey</c> string, via the "Icon" + key naming
/// convention in App.axaml's Application.Resources (e.g. IconKey
/// "AccountCircle" -> resource key "IconAccountCircle").
///
/// Replaces the previous TextBlock+FontFamily="Segoe Fluent Icons"
/// rendering approach, which showed every single panel icon as a blank
/// tofu box on any machine without that specific font installed (Windows
/// 11 22H2+ only, or a manual install) — the codepoint being valid or not
/// made no difference, the font itself simply wasn't there. Vector Path
/// geometry (sourced from IconPacks.Avalonia's Material set) has no such
/// dependency and renders identically everywhere.
/// </summary>
public sealed class IconKeyToGeometryConverter : IValueConverter
{
    public static readonly IconKeyToGeometryConverter Instance = new();

    public object? Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        if (value is not string key || string.IsNullOrEmpty(key)) return null;
        var app = Application.Current;
        if (app is null) return null;
        return app.Resources.TryGetValue("Icon" + key, out var res) ? res as Geometry : null;
    }

    public object? ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => throw new NotSupportedException();
}
