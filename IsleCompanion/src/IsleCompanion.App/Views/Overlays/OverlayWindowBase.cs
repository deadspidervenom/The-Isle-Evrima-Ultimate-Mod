using System;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Input;
using Avalonia.Media;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.Views.Overlays;

/// <summary>Where an overlay first appears (before the user has dragged it anywhere).</summary>
public enum OverlayAnchor { TopRight, MiddleLeft, LowerLeft }

/// <summary>
/// [Overlays] The shared behaviour of the in-game overlay windows - and ONLY the behaviour. Each overlay supplies its
/// own, visually distinct content.
///
/// A transparent, borderless, always-on-top window owned by this companion app: a separate process that never injects
/// into the game, never reads its memory and never hooks anything. It shows on top of a borderless-windowed game
/// (exclusive fullscreen won't show any external overlay). Click-through by default; in "move / resize" mode it can be
/// dragged and its size changed with the mouse wheel.
///
/// The content is laid out at a fixed design size inside a Viewbox, so the window's size (design size x the user's
/// scale) just scales everything uniformly.
/// </summary>
public class OverlayWindowBase : Window
{
    private readonly double _baseWidth, _baseHeight;
    private readonly Grid _root;
    private readonly Border _editFrame;
    private readonly OverlayAnchor _anchor;
    private bool _interactive;
    private bool _placeDefaultWhenOpened;

    public string OverlayId { get; }

    /// <summary>The user dragged the window to a new screen position (pixels).</summary>
    public event Action<int, int>? UserMoved;

    /// <summary>The wheel turned over the window in move/resize mode (positive = up = bigger).</summary>
    public event Action<double>? WheelScaled;

    protected OverlayWindowBase(string overlayId, double baseWidth, double baseHeight, OverlayAnchor anchor, Control content)
    {
        OverlayId = overlayId;
        _baseWidth = baseWidth;
        _baseHeight = baseHeight;
        _anchor = anchor;

        Title = "ETUM overlay";
        WindowDecorations = WindowDecorations.None;   // Avalonia 12: replaces the obsolete SystemDecorations
        Background = Brushes.Transparent;
        TransparencyLevelHint = new[] { WindowTransparencyLevel.Transparent };
        Topmost = true;
        ShowInTaskbar = false;
        ShowActivated = false;
        CanResize = false;
        WindowStartupLocation = WindowStartupLocation.Manual;
        Width = baseWidth;
        Height = baseHeight;

        // Drawn over the content only in move/resize mode, so the user can see where the window's edges are.
        _editFrame = new Border
        {
            BorderBrush = new SolidColorBrush(Color.Parse("#FFFFC107")),
            BorderThickness = new Thickness(3),
            CornerRadius = new CornerRadius(10),
            Background = Brushes.Transparent,
            IsHitTestVisible = false,
            IsVisible = false,
        };
        _root = new Grid { Width = baseWidth, Height = baseHeight, Background = Brushes.Transparent };
        _root.Children.Add(content);
        _root.Children.Add(_editFrame);
        Content = new Viewbox { Stretch = Stretch.Uniform, Child = _root };

        Opened += (_, _) =>
        {
            ApplyClickThrough();
            if (_placeDefaultWhenOpened) PlaceDefault();
        };
        PointerPressed += OnPointerPressed;
        PointerWheelChanged += OnWheel;
        PositionChanged += (_, _) => { if (_interactive) UserMoved?.Invoke(Position.X, Position.Y); };
    }

    /// <summary>Applies the saved layout. A window the user hasn't placed yet goes to its default corner once it has opened.</summary>
    public void ApplyLayout(OverlayLayout layout)
    {
        Width = _baseWidth * layout.Scale;
        Height = _baseHeight * layout.Scale;
        _root.Opacity = layout.Opacity;
        if (layout.HasPosition)
        {
            Position = new PixelPoint(layout.X, layout.Y);
            _placeDefaultWhenOpened = false;
        }
        else
        {
            _placeDefaultWhenOpened = true;
            if (IsVisible) PlaceDefault();
        }
    }

    /// <summary>Puts the window at its default corner of the screen it is on.</summary>
    public void PlaceDefault()
    {
        try
        {
            var screen = Screens?.ScreenFromWindow(this) ?? Screens?.Primary;
            if (screen is null) return;
            var area = screen.WorkingArea;
            double s = RenderScaling;
            int w = (int)Math.Round(Width * s), h = (int)Math.Round(Height * s);
            const int margin = 24;
            int x = _anchor == OverlayAnchor.TopRight ? area.Right - w - margin : area.X + margin;
            int y = _anchor switch
            {
                OverlayAnchor.TopRight => area.Y + margin,
                OverlayAnchor.MiddleLeft => area.Y + Math.Max(margin, (area.Height - h) / 3),
                _ => area.Bottom - h - margin,
            };
            Position = new PixelPoint(x, y);
        }
        catch (Exception ex) { AppLogger.Warn("[Overlays] Couldn't place " + OverlayId, ex); }
    }

    /// <summary>Move/resize mode on: the window takes mouse input, can be dragged, and shows its frame. Off: click-through again.</summary>
    public void SetInteractive(bool interactive)
    {
        _interactive = interactive;
        _editFrame.IsVisible = interactive;
        Cursor = interactive ? new Cursor(StandardCursorType.SizeAll) : Cursor.Default;
        ApplyClickThrough();
    }

    private void ApplyClickThrough() => WindowClickThrough.Apply(this, clickThrough: !_interactive);

    private void OnPointerPressed(object? sender, PointerPressedEventArgs e)
    {
        if (_interactive && e.GetCurrentPoint(this).Properties.IsLeftButtonPressed)
            BeginMoveDrag(e);
    }

    private void OnWheel(object? sender, PointerWheelEventArgs e)
    {
        if (!_interactive) return;
        WheelScaled?.Invoke(e.Delta.Y);
        e.Handled = true;
    }
}
