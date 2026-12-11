using System;
using System.Collections.Generic;
using Avalonia.Media;
using Avalonia.Media.Immutable;
using Avalonia.Threading;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// Drives every animated SkinSwatch from ONE shared timer, so a page with a dozen animated presets costs
/// one timer, not a dozen.
///
/// Swatches are held by WEAK reference. Panels rebuild their lists on every refresh and never tell anyone
/// the old swatches are gone; with strong references each refresh would leak a generation of swatches that
/// kept animating forever. A swatch the UI no longer holds simply stops being ticked once collected.
/// The timer stops itself when nothing is left to animate and is created again on the next Register, so an
/// app that never shows an animated skin never runs it.
///
/// ~15 updates a second: smooth enough to read as a fade, cheap enough to ignore. This is purely the app's
/// preview — it has no connection to how often the server writes the real dino (that is the server's
/// skin_animation_interval_ms).
/// </summary>
public static class SwatchAnimator
{
    private const int TickMs = 66;

    private static readonly object Gate = new();
    private static readonly List<WeakReference<SkinSwatch>> Live = new();
    private static DispatcherTimer? _timer;

    /// <summary>Safe from any thread — swatch lists are built on the socket continuation.</summary>
    public static void Register(SkinSwatch swatch)
    {
        lock (Gate) Live.Add(new WeakReference<SkinSwatch>(swatch));
        Dispatcher.UIThread.Post(EnsureTimer);
    }

    private static void EnsureTimer()
    {
        if (_timer is not null) return;
        _timer = new DispatcherTimer(DispatcherPriority.Background) { Interval = TimeSpan.FromMilliseconds(TickMs) };
        _timer.Tick += (_, _) => Tick();
        _timer.Start();
    }

    private static void Tick()
    {
        var alive = new List<SkinSwatch>();
        lock (Gate)
        {
            for (int i = Live.Count - 1; i >= 0; i--)
            {
                if (Live[i].TryGetTarget(out var s)) alive.Add(s);
                else Live.RemoveAt(i);
            }
        }

        if (alive.Count == 0)
        {
            _timer?.Stop();
            _timer = null;
            return;
        }

        long now = Environment.TickCount64;
        foreach (var s in alive)
        {
            var evaluate = s.Evaluate;
            if (evaluate is null) continue;
            var color = evaluate(now);
            if (s.LastColor == color) continue;      // nothing visible changed — don't raise PropertyChanged
            s.LastColor = color;
            s.Brush = new ImmutableSolidColorBrush(color);
        }
    }
}
