using System;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.ApplicationLifetimes;
using Avalonia.Markup.Xaml;
using Avalonia.Platform;
using IsleCompanion.App.Services;
using IsleCompanion.App.ViewModels;
using IsleCompanion.App.ViewModels.Shell;
using IsleCompanion.App.Views;
using IsleCompanion.App.Views.Shell;

namespace IsleCompanion.App;

public partial class App : Application
{
    private TrayIcon? _trayIcon;

    // ── App-scoped state ─────────────────────────────────────────────────
    // Everything below outlives an individual session. On a baked-in build
    // there is only ever one session and none of this matters; on a
    // chooser build the main window is torn down and rebuilt each time the
    // player logs out to the menu, and these are the things that must NOT
    // be rebuilt with it (persisted config, saved servers, OAuth tokens).
    private IClassicDesktopStyleApplicationLifetime? _desktop;
    private SettingsService? _settingsService;
    private CredentialService? _credentialService;
    private TokenStore? _tokenStore;
    private ServerListService? _serverListService;

    // ── Session-scoped state ─────────────────────────────────────────────
    // Rebuilt per session. ConnectionService in particular CANNOT be
    // reused: Stop() cancels a CancellationTokenSource that is never
    // replaced, so a stopped service can never start again. Building a
    // fresh one per session is also what detaches the previous session's
    // panels — every panel subscribes to ConnectionService.StateChanged,
    // and with the service gone the whole old graph becomes unreachable
    // and collectable rather than sitting there reacting to a live one.
    private ConnectionService? _connectionService;
    private MainWindowViewModel? _mainViewModel;
    private Window? _mainWindow;
    private Window? _chooserWindow;

    /// <summary>
    /// Set while a session is being torn down on purpose, so the main
    /// window's Closed handler knows this is a log-out rather than the
    /// player closing the app.
    /// </summary>
    private bool _returningToMenu;

    public override void Initialize()
    {
        AvaloniaXamlLoader.Load(this);
    }

    public override void OnFrameworkInitializationCompleted()
    {
        if (ApplicationLifetime is IClassicDesktopStyleApplicationLifetime desktop)
        {
            _desktop = desktop;

            AppLogger.Info("Composition root: building app-scoped services...");

            // ── App-scoped composition ────────────────────────────────────
            // No DI container — the service graph is small and fixed. If it
            // grows, swap this for Microsoft.Extensions.DependencyInjection
            // without touching the rest of the app.
            //
            // These three persist config to disk and are deliberately built
            // ONCE, outside any session: rebuilding them on every log-out
            // would re-read (and on a bad day re-write) files that never
            // changed.
            _settingsService = new SettingsService();
            _credentialService = new CredentialService();
            // Persists OAuth refresh tokens (DPAPI-encrypted) so
            // OAuthLoginService can silently restore a Content Creator
            // login on the next launch — see TokenStore's own doc comment.
            _tokenStore = new TokenStore();

            // theme setting was persisted but never actually
            // applied anywhere App.axaml's RequestedThemeVariant="Dark"
            // is only a compile-time default; nothing previously read
            // settingsService.ThemeVariant back and applied it, so the app
            // always opened in Dark regardless of what was saved. Applied
            // once here, before any window is built — SettingsViewModel.Save
            // applies the same mapping live for the rest of the session.
            RequestedThemeVariant = SettingsService.ToAvaloniaThemeVariant(_settingsService.ThemeVariant);

            //
            // ShutdownRequested fires on the UI (dispatcher) thread. Never
            // block it on ConnectionService.DisposeAsync()'s awaited
            // continuation — that's a sync-over-async deadlock waiting to
            // happen. ConnectionService.Stop() is fully synchronous (cancels
            // the loop's token and closes the socket immediately) and needs
            // no awaiting at all.
            //
            // mainViewModel.Shutdown() closes any open
            // Content Creator viewer — an open viewer's background
            // HttpListener and heartbeat loop
            // were never told to stop here, which is exactly the kind of
            // thing that can leave a process alive with no window and no
            // tray icon. Environment.Exit(0) is a hard guarantee on top of
            // that fix, not a replacement for it.
            //
            // Registered once, app-scoped, and reads the CURRENT session's
            // fields rather than closing over one session's locals — on a
            // chooser build there may have been several sessions by the
            // time this runs, and cleaning up the first one would be worse
            // than useless.
            desktop.ShutdownRequested += (_, _) =>
            {
                AppLogger.Info("Shutdown requested — closing panel resources and stopping connection service.");
                _mainViewModel?.Shutdown();
                _connectionService?.Stop();
                _trayIcon?.Dispose();
                AppLogger.Info("Shutdown cleanup complete — forcing process exit.");
                Environment.Exit(0);
            };

            if (CompanionEndpoint.UseBakedInServer)
            {
                // Unchanged behaviour for a baked-in build: straight into
                // the main window, and closing it ends the process.
                AppLogger.Info($"Baked-in build — connecting directly to " +
                               $"{CompanionEndpoint.Host}:{CompanionEndpoint.Port}.");
                desktop.ShutdownMode = ShutdownMode.OnMainWindowClose;
                StartSession();
            }
            else
            {
                // OnMainWindowClose would end the process the moment the
                // main window closed — which is exactly what a log-out
                // does. Explicit shutdown puts that decision here instead,
                // where it can tell "went back to the menu" apart from
                // "quit". Every path that should actually end the app calls
                // desktop.Shutdown() itself.
                AppLogger.Info("Server-chooser build — opening the chooser.");
                desktop.ShutdownMode = ShutdownMode.OnExplicitShutdown;
                _serverListService = new ServerListService();
                ShowChooser();
            }
        }

        base.OnFrameworkInitializationCompleted();
    }

    // ── Server chooser (non-baked-in builds only) ────────────────────────

    /// <summary>
    /// Shows the server chooser and waits for the player to pick something.
    /// Called at startup and again after every log-out to menu.
    /// </summary>
    private void ShowChooser()
    {
        if (_desktop is null || _serverListService is null) return;

        var vm = new ServerChooserViewModel(_serverListService);
        vm.ConnectRequested += (host, port) =>
        {
            CompanionEndpoint.Select(host, port);
            StartSession();

            // Closed only after the main window exists. With
            // OnExplicitShutdown the app survives having no windows at all,
            // but a visible gap where nothing is on screen looks like a
            // crash, and closing last means there is never one.
            var closing = _chooserWindow;
            _chooserWindow = null;
            closing?.Close();
        };
        vm.ExitRequested += () =>
        {
            AppLogger.Info("Exit requested from the server chooser.");
            _desktop.Shutdown();
        };

        var window = new ServerChooserWindow { DataContext = vm };

        // With no main window yet, this IS the app's window — so closing it
        // with the X must end the app rather than leaving a process with no
        // UI. Only when a session is starting (which nulls the field first)
        // is a close expected.
        window.Closed += (_, _) =>
        {
            if (!ReferenceEquals(_chooserWindow, window)) return;
            AppLogger.Info("Server chooser closed without choosing — exiting.");
            _chooserWindow = null;
            _desktop.Shutdown();
        };

        _chooserWindow = window;
        _desktop.MainWindow = window;
        window.Show();
    }

    /// <summary>
    /// Builds one session: the connection-scoped services, the main window
    /// view model, and the window itself.
    ///
    /// Everything constructed here is thrown away on log-out. See the
    /// session-scoped field block at the top of this class for why
    /// ConnectionService in particular cannot be reused.
    /// </summary>
    private void StartSession()
    {
        if (_desktop is null || _settingsService is null ||
            _credentialService is null || _tokenStore is null) return;

        AppLogger.Info("Composition root: building session services...");

        _returningToMenu = false;

        var pluginLogControlService = new PluginLogControlService();
        var connectionService = new ConnectionService();
        // self-hosted images ("etum:..." refs) are fetched over this session's connection.
        SkinScreenshotCache.SelfHostedFetcher = reference => connectionService.FetchSkinImageAsync(reference);
        // Backs the Content Creators panel's OAuth login prompt (Twitch/
        // Google) — see OAuthLoginService's own doc comment.
        var oauthLoginService = new OAuthLoginService(_tokenStore, connectionService);
        // Single source of truth for Twitch/Google login state, shared
        // across every viewer instance and the Account Info panel — see
        // OAuthSessionService's own doc comment for why this replaced each
        // viewer independently calling OAuthLoginService itself.
        var oauthSessionService = new OAuthSessionService(oauthLoginService);
        // Sends chat as the signed-in viewer via Helix — see
        // TwitchChatService's own doc comment.
        var twitchChatService = new TwitchChatService(connectionService);
        // Sends chat into a YouTube Livestream's live chat as the signed-in
        // viewer via the Data API — see YoutubeChatService's own doc comment.
        var youtubeChatService = new YoutubeChatService(connectionService);

        AppLogger.Info("Composition root: services ready, building main window...");

        var mainViewModel = new MainWindowViewModel(
            connectionService,
            _credentialService,
            _settingsService,
            pluginLogControlService,
            oauthSessionService,
            twitchChatService,
            youtubeChatService);

        // Never raised on a baked-in build — LogoutViewModel isn't
        // constructed there at all.
        mainViewModel.LogoutToMenuRequested += ReturnToMenu;
        mainViewModel.QuitToDesktopRequested += () =>
        {
            AppLogger.Info("Quit to desktop requested from the Log Out panel.");
            _desktop.Shutdown();
        };

        var mainWindow = new MainWindow { DataContext = mainViewModel };

        _connectionService = connectionService;
        _mainViewModel = mainViewModel;
        _mainWindow = mainWindow;
        _desktop.MainWindow = mainWindow;

        // On a chooser build, ShutdownMode is OnExplicitShutdown, so
        // closing the main window would otherwise leave a running process
        // with no UI. A close that ISN'T a deliberate log-out means the
        // player pressed X, which should end the app exactly as it does on
        // a baked-in build.
        if (!CompanionEndpoint.UseBakedInServer)
        {
            mainWindow.Closed += (_, _) =>
            {
                if (_returningToMenu) return;
                AppLogger.Info("Main window closed — exiting.");
                _desktop.Shutdown();
            };
        }

        // Shown explicitly rather than relying on the lifetime to do it.
        // The lifetime only shows MainWindow once, at startup — a session
        // built later (after a log-out) would otherwise never appear. On
        // the startup path this runs just before the lifetime's own
        // Show(), which is a no-op on an already-visible window.
        mainWindow.Show();

        AppLogger.Info("Main window constructed — session live.");

        // ── Minimize-to-tray (opt-in via Settings) ────────────────
        // Read once per session — see SettingsService.CloseToTray's own
        // comment for why this isn't a live toggle. When off (the default,
        // preserving prior behavior exactly), nothing below runs at all:
        // no tray icon is created.
        //
        // This used to also intercept the X button. A previous
        // revision cancelled the window's own Closing event and hid to tray
        // instead, on the theory that "close to tray" meant the X button
        // should behave like minimize. That's not what was wanted:
        // minimizing should go to the tray, but the X button should close
        // the app normally. So there's no Closing handler — only
        // WindowState changing to Minimized is intercepted.
        if (_settingsService.CloseToTray)
        {
            AppLogger.Info("Minimize-to-tray enabled — creating tray icon.");

            // Disposed first: on a log-out the previous session's tray icon
            // still points at a window that no longer exists, and leaving
            // it would put a dead second icon in the tray.
            _trayIcon?.Dispose();
            _trayIcon = BuildTrayIcon(_desktop, mainWindow);
            TrayIcon.SetIcons(this, new TrayIcons { _trayIcon });

            // Minimizing hides the window outright (rather than leaving it
            // minimized in the taskbar) — no taskbar entry either way, only
            // the tray icon remains. The tray icon's own ShowAndActivate
            // already sets WindowState back to Normal explicitly, so it
            // doesn't matter that this leaves WindowState at Minimized
            // while hidden.
            mainWindow.PropertyChanged += (_, e) =>
            {
                if (e.Property == Window.WindowStateProperty &&
                    mainWindow.WindowState == WindowState.Minimized)
                {
                    mainWindow.Hide();
                    AppLogger.Info("Window minimized — hidden to tray (minimize-to-tray enabled).");
                }
            };
        }
    }

    /// <summary>
    /// Tears the current session down and shows the chooser again.
    ///
    /// Order matters: the flag goes up before the window closes, or the
    /// Closed handler above reads this as the player quitting and shuts the
    /// app down mid-log-out.
    /// </summary>
    private void ReturnToMenu()
    {
        if (_desktop is null) return;

        AppLogger.Info("Log out to menu requested — tearing down the session.");

        _returningToMenu = true;

        // Same two calls, in the same order, as the shutdown handler: close
        // panel-owned background resources (the Content Creator viewer's
        // local HTTP listener and heartbeat loop) before dropping the
        // socket. Skipping this on log-out would leak one listener per
        // session rather than one per process.
        _mainViewModel?.Shutdown();
        _connectionService?.Stop();

        _trayIcon?.Dispose();
        _trayIcon = null;

        var closing = _mainWindow;
        _mainWindow = null;
        _mainViewModel = null;
        _connectionService = null;

        // Chooser first, then close — same "never leave the screen empty"
        // reasoning as ConnectRequested above.
        ShowChooser();
        closing?.Close();
    }

    /// <summary>
    /// Builds the tray icon + its right-click menu (Open / Exit). Uses the
    /// same embedded icon as the window itself — see MainWindow.axaml's own
    /// comment on why the avares:// authority must be "IsleCompanion" (the
    /// actual AssemblyName), not "IsleCompanion.App" (the project/namespace
    /// name) — the two are different things and only the former resolves.
    /// </summary>
    private TrayIcon BuildTrayIcon(IClassicDesktopStyleApplicationLifetime desktop, MainWindow mainWindow)
    {
        WindowIcon? icon = null;
        try
        {
            using var stream = AssetLoader.Open(new Uri("avares://IsleCompanion/Assets/app-icon.ico"));
            icon = new WindowIcon(stream);
        }
        catch (Exception ex)
        {
            // Non-fatal — a tray icon with no image still works (the OS
            // shows a generic placeholder glyph); losing the whole close-
            // to-tray feature over a missing icon asset would be worse.
            AppLogger.Warn("Could not load tray icon image — continuing without one", ex);
        }

        void ShowAndActivate()
        {
            mainWindow.Show();
            mainWindow.WindowState = WindowState.Normal;
            mainWindow.Activate();
        }

        var openItem = new NativeMenuItem("Open Isle Companion");
        openItem.Click += (_, _) => ShowAndActivate();

        var exitItem = new NativeMenuItem("Exit");
        exitItem.Click += (_, _) =>
        {
            AppLogger.Info("Exit requested from tray menu.");
            desktop.Shutdown();
        };

        var menu = new NativeMenu
        {
            Items =
            {
                openItem,
                new NativeMenuItemSeparator(),
                exitItem,
            },
        };

        var trayIcon = new TrayIcon
        {
            Icon = icon,
            ToolTipText = "Isle Companion",
            Menu = menu,
            IsVisible = true,
        };
        // Left-click/double-click on most platforms — restores the window
        // without needing to open the right-click menu first.
        trayIcon.Clicked += (_, _) => ShowAndActivate();

        return trayIcon;
    }
}
