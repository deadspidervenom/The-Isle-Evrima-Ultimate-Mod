using System;
using System.Globalization;
using Avalonia.Data.Converters;

namespace IsleCompanion.App.Converters;

/// <summary>Purely cosmetic — the expand/collapse arrow glyph on a DeadDinoGroupViewModel's header button. One-way display only, same convention as EmptyStringToNoneConverter.</summary>
public sealed class BoolToExpandArrowConverter : IValueConverter
{
    public static readonly BoolToExpandArrowConverter Instance = new();

    public object? Convert(object? value, Type targetType, object? parameter, CultureInfo culture) =>
        value is true ? "▼" : "▶";

    public object? ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture) =>
        throw new NotSupportedException();
}
