using System;
using System.Globalization;
using Avalonia.Data.Converters;

namespace IsleCompanion.App.Converters;

/// <summary>
/// Purely cosmetic: EditableSnapshotField's mutation dropdowns use "" as
/// the literal bound value for "no mutation in this slot" (matches the
/// server's own empty-string convention for an unset FName field, see
/// EditableSnapshotField.SaveInto's Dropdown branch) — this converter is
/// just what's SHOWN for that option so it doesn't render as a blank line
/// in the ComboBox. The bound StringValue itself is never touched by this
/// converter (one-way display only), so round-tripping "" through
/// SaveInto still works exactly as before.
/// </summary>
public sealed class EmptyStringToNoneConverter : IValueConverter
{
    public static readonly EmptyStringToNoneConverter Instance = new();

    public object? Convert(object? value, Type targetType, object? parameter, CultureInfo culture) =>
        value is string s && s.Length == 0 ? "(None)" : value;

    public object? ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture) =>
        throw new NotSupportedException();
}
