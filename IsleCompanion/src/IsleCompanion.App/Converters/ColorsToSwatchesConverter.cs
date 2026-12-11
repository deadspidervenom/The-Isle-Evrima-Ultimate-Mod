using System;
using System.Globalization;
using System.Text.Json.Nodes;
using Avalonia.Data.Converters;
using IsleCompanion.App.ViewModels.Panels;

namespace IsleCompanion.App.Converters;

/// <summary>
/// Wraps SkinFieldCatalog.SwatchesFrom (ViewModels/Panels/SkinShared.cs) as
/// an IValueConverter so a raw AffiliateInfo.Colors JsonObject can go
/// straight to a swatch preview in XAML, without adding a Swatches
/// property to AffiliateInfo itself — Models stays Avalonia/ViewModel-free
/// on purpose (see AffiliateInfo.Colors' own comment: SkinSwatch.Brush is
/// an IBrush, an Avalonia type, so it can't live on the Model the way
/// ContentCreatorSkinRowViewModel already keeps that conversion out of the
/// Model for the separate Content Creator Skins page).
///
/// Added so the Content Creators
/// directory can show each creator's palette too, not just the dedicated
/// Content Creator Skins page — reliable now that the black-skin fix
/// (mod_dino_skins.cpp's NormalizeBlackSkinColors) means SkinHasColors/
/// Colors can no longer mistake a creator's genuinely-black skin for "no
/// skin configured" — before that fix, a solid-black palette and an
/// affiliate who never touched Skin_* at all were server-side
/// indistinguishable (see IsPaletteConfigured's own comment), so surfacing
/// a swatch preview here would have silently hidden real black skins.
/// </summary>
public sealed class ColorsToSwatchesConverter : IValueConverter
{
    public static readonly ColorsToSwatchesConverter Instance = new();

    public object? Convert(object? value, Type targetType, object? parameter, CultureInfo culture) =>
        SkinFieldCatalog.SwatchesFrom(value as JsonObject);

    public object? ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture) =>
        throw new NotSupportedException();
}
