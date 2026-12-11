using System;
using System.Globalization;
using Avalonia.Data.Converters;
using IsleCompanion.App.Models;
using IsleCompanion.App.ViewModels.Panels;

namespace IsleCompanion.App.Converters;

/// <summary>
/// Like <see cref="ColorsToSwatchesConverter"/>, but takes the whole <see cref="AffiliateInfo"/> so a
/// creator whose skin is animated gets moving swatches (the converter above only ever sees the still colours).
/// Bind it to the row itself: <c>ItemsSource="{Binding ., Converter={x:Static converters:AffiliateSwatchesConverter.Instance}}"</c>.
/// </summary>
public sealed class AffiliateSwatchesConverter : IValueConverter
{
    public static readonly AffiliateSwatchesConverter Instance = new();

    public object? Convert(object? value, Type targetType, object? parameter, CultureInfo culture) =>
        value is AffiliateInfo info ? SkinFieldCatalog.SwatchesFrom(info.Colors, info.Animation) : null;

    public object? ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture) =>
        throw new NotSupportedException();
}
