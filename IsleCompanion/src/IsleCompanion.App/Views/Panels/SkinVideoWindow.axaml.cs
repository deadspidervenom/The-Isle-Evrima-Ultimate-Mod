using System;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.ApplicationLifetimes;
using Avalonia.Threading;
using IsleCompanion.App.Services;
using IsleCompanion.App.Utils;

namespace IsleCompanion.App.Views.Panels;

/// <summary>
/// Plays one skin's YouTube video in an embedded player. Constructed only through
/// <see cref="Open"/>, which refuses anything but a valid 11-character video id.
/// </summary>
public partial class SkinVideoWindow : Window
{
    private readonly SkinVideoServer? _server;

    // Required by the XAML loader / designer; never used to show a video.
    public SkinVideoWindow()
    {
        InitializeComponent();
    }

    private SkinVideoWindow(string videoId) : this()
    {
        _server = new SkinVideoServer(videoId);
        Player.Source = _server.Url;
        Closed += (_, _) => _server.Dispose();      // stops the loopback listener with the window
    }

    /// <summary>Opens the embedded player for a validated video id. Safe to call from any thread; a bad id or a failure is logged and ignored.</summary>
    public static void Open(string videoId)
    {
        if (!YouTubeLink.IsValidVideoId(videoId)) return;
        Dispatcher.UIThread.Post(() =>
        {
            try
            {
                var window = new SkinVideoWindow(videoId);
                var owner = (Application.Current?.ApplicationLifetime as IClassicDesktopStyleApplicationLifetime)?.MainWindow;
                if (owner is not null) window.Show(owner); else window.Show();
            }
            catch (Exception ex)
            {
                AppLogger.Warn("[SkinVideo] Couldn't open the embedded player", ex);
            }
        });
    }
}
