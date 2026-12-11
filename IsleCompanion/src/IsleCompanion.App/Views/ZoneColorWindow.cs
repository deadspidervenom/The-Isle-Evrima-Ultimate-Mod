using System;
using System.Collections.Generic;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.Views;

/// <summary>
/// Colour and visibility editor for the map's zone overlay.
///
/// Built in code rather than XAML because it is seven identical rows over an
/// enum — a data template plus a wrapper view model would be more machinery
/// than the thing it builds, and would put the enum's display order in a
/// second place that could drift from MapZoneStyleService.
///
/// Deliberately NOT modal: the whole point is watching the map change as you
/// drag a picker, which you cannot do if the editor blocks the window
/// underneath. Every change writes straight through to the style service,
/// which persists it and raises Changed — so there is no OK/Cancel, and
/// nothing to lose by closing it.
/// </summary>
public sealed class ZoneColorWindow : Window
{
    private readonly MapZoneStyleService _style;
    private bool _suppress; // guards the picker events fired while we populate

    public ZoneColorWindow(MapZoneStyleService style)
    {
        _style = style;

        Title = "Zone colours";
        Width = 420;
        SizeToContent = SizeToContent.Height;
        CanResize = false;
        WindowStartupLocation = WindowStartupLocation.CenterOwner;

        var rows = new StackPanel { Spacing = 8, Margin = new Avalonia.Thickness(16) };

        rows.Children.Add(new TextBlock
        {
            Text = "Changes apply to the map immediately and are saved as you go.",
            Opacity = 0.7,
            FontSize = 12,
            TextWrapping = TextWrapping.Wrap,
        });

        rows.Children.Add(new TextBlock
        {
            Text = "Each zone type keeps its own colour. Dormant zones are drawn as a "
                 + "pale wash of that colour; zones active for your species are drawn solid.",
            Opacity = 0.7,
            FontSize = 12,
            TextWrapping = TextWrapping.Wrap,
        });

        foreach (MapZoneType type in Enum.GetValues<MapZoneType>())
            rows.Children.Add(BuildRow(type));

        var reset = new Button { Content = "Reset all to defaults", HorizontalAlignment = HorizontalAlignment.Left };
        reset.Click += (_, _) =>
        {
            _style.ResetToDefaults();
            Repopulate();
        };
        rows.Children.Add(reset);

        Content = new ScrollViewer { Content = rows };
    }

    private readonly Dictionary<MapZoneType, ColorPicker> _pickers = new();
    private readonly Dictionary<MapZoneType, CheckBox> _checks = new();

    private Control BuildRow(MapZoneType type)
    {
        var show = new CheckBox
        {
            IsChecked = _style.IsVisible(type),
            VerticalAlignment = VerticalAlignment.Center,
            MinWidth = 32,
        };
        show.IsCheckedChanged += (_, _) =>
        {
            if (_suppress) return;
            _style.SetVisible(type, show.IsChecked == true);
        };
        _checks[type] = show;

        var picker = new ColorPicker
        {
            Color = ParseColor(_style.GetColor(type)),
            IsAlphaEnabled = false, // alpha is decided by zone state, not by the player
            VerticalAlignment = VerticalAlignment.Center,
        };
        picker.ColorChanged += (_, e) =>
        {
            if (_suppress) return;
            // Stored as #RRGGBB; the service applies state-dependent alpha.
            _style.SetColor(type, $"#{e.NewColor.R:X2}{e.NewColor.G:X2}{e.NewColor.B:X2}");
        };
        _pickers[type] = picker;

        var label = new TextBlock
        {
            Text = MapZoneStyleService.DisplayName(type),
            VerticalAlignment = VerticalAlignment.Center,
            Width = 130,
        };

        var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 10 };
        row.Children.Add(show);
        row.Children.Add(label);
        row.Children.Add(picker);
        return row;
    }

    private void Repopulate()
    {
        // Suppressed so writing the controls back doesn't fire their own
        // change handlers and re-save what we just read.
        _suppress = true;
        try
        {
            foreach (var (type, picker) in _pickers) picker.Color = ParseColor(_style.GetColor(type));
            foreach (var (type, check) in _checks) check.IsChecked = _style.IsVisible(type);
        }
        finally { _suppress = false; }
    }

    private static Color ParseColor(string hex)
    {
        // Never throws: a hand-edited preferences file shouldn't be able to
        // stop the editor opening.
        return Color.TryParse(hex, out var c) ? c : Colors.Gray;
    }
}
