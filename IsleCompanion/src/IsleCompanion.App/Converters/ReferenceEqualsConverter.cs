using System;
using System.Collections.Generic;
using System.Globalization;
using Avalonia;
using Avalonia.Data.Converters;
using Avalonia.Media;

namespace IsleCompanion.App.Converters;

/// <summary>
/// Reference-equality MultiBinding converter, used purely for sidebar row
/// selection highlighting. Needed after moving the sidebar off
/// ListBox.SelectedItem two-way binding — six separate ListBoxes (one per
/// group) all two-way bound to the SAME shared MainWindowViewModel.
/// SelectedPanel property fought over the value: selecting an item in one
/// group's list pushed the new value into SelectedPanel, which then
/// propagated back down to every OTHER group's ListBox too, each of which
/// (correctly, since the new value isn't a member of their own
/// ItemsSource) cleared its own SelectedItem to null — and that
/// null-coercion could itself echo back and clobber the just-set selection
/// depending on notification order. Root cause was "multiple controls
/// bound two-way to one shared value," not any one binding being wrong, so
/// the fix is architectural: rows are now plain Buttons wired to
/// MainWindowViewModel.SelectPanelCommand (one-directional, no ambiguity),
/// and this converter drives the highlight by comparing each row's own
/// panel instance against SelectedPanel via a MultiBinding instead.
///
/// The highlight color used to be a single fixed
/// SolidColorBrush, which (same root problem as the ~85 hardcoded hex
/// colors fixed elsewhere in the view files) never responded to
/// RequestedThemeVariant. Now looks up "SelectedRowBrush" from
/// Application.Current's resources at Convert-time, same Dark/Light
/// ThemeDictionaries entry the rest of the app uses — so it re-resolves
/// correctly whichever theme is currently active, not just at app startup.
/// </summary>
public sealed class ReferenceEqualsConverter : IMultiValueConverter
{
    public static readonly ReferenceEqualsConverter Instance = new();

    public object? Convert(IList<object?> values, Type targetType, object? parameter, CultureInfo culture)
    {
        if (values.Count != 2) return Brushes.Transparent;
        if (!ReferenceEquals(values[0], values[1])) return Brushes.Transparent;

        var app = Application.Current;
        if (app is not null && app.Resources.TryGetValue("SelectedRowBrush", out var res) && res is IBrush brush)
            return brush;

        return Brushes.Transparent; // resource genuinely missing — fail visible (no highlight) rather than a wrong-theme hardcoded guess
    }
}
