namespace IsleCompanion.App.Services;

/// <summary>
/// Local-only GUI/app preferences (config\settings.ini). This file
/// holds NOTHING that affects identity or where the app connects:
///   - The connection target is hardcoded (see <see cref="CompanionEndpoint"/>),
///     never read from here.
///   - The VOIP plugin's diagnostic-log toggle lives in the Admin-only
///     Plugin Log Stream panel, owned by
///     <see cref="PluginLogControlService"/> — it is not a general app
///     preference, so it does not belong here either.
/// This app is a simple, always-visible single-window program by default,
/// but it CAN be switched into a "minimize/close to tray" mode (see
/// <see cref="CloseToTray"/> below) rather than the previous hardcoded
/// "always exits on window close" behavior. What's otherwise left here is
/// genuinely local UI preference: theme.
/// </summary>
public sealed class SettingsService
{
    private const string ConfigDir = "config";
    private const string SettingsFileName = "settings.ini";

    private readonly string _path;

    public string ThemeVariant { get; set; } = "Dark";

    /// <summary>
    /// Maps a persisted ThemeVariant string to Avalonia's own ThemeVariant
    /// type — shared by App.axaml.cs (applied once at startup, so the app
    /// actually opens in the saved theme instead of always the XAML
    /// default regardless of what was saved) and SettingsViewModel.Save
    /// (applied live, no restart needed — unlike CloseToTray, changing
    /// RequestedThemeVariant takes effect immediately in Avalonia).
    /// </summary>
    public static Avalonia.Styling.ThemeVariant ToAvaloniaThemeVariant(string themeVariant) => themeVariant switch
    {
        "Light" => Avalonia.Styling.ThemeVariant.Light,
        "System" => Avalonia.Styling.ThemeVariant.Default,
        _ => Avalonia.Styling.ThemeVariant.Dark,
    };

    /// <summary>
    /// When true, clicking the window's close (X) button hides the main
    /// window to a system tray icon instead of ending the process — the
    /// process only actually exits via the tray icon's own "Exit" menu
    /// item. Defaults to false (the app's prior behavior: closing the
    /// window always ends the process) so upgrading an existing install
    /// never silently changes behavior underneath an operator who hasn't
    /// opted in. Read once at startup (App.axaml.cs) to decide whether to
    /// create the tray icon and which ShutdownMode to use — changing this
    /// in the Settings panel takes effect on the next launch, not live,
    /// same "restart required" convention already used elsewhere in this
    /// project for load-time-only settings.
    /// </summary>
    public bool CloseToTray { get; set; } = false;

    /// <summary>
    /// True if the most recent <see cref="Load"/> call hit an error (locked/
    /// read-only config folder, corrupt file, unexpected I/O failure, etc.)
    /// and had to fall back to safe defaults instead of propagating the
    /// exception. Callers don't need to check this — Load() already leaves
    /// every property in a safe, normal-boot state either way — it's kept
    /// only for optional diagnostics.
    /// </summary>
    public bool LastLoadFailed { get; private set; }

    public SettingsService()
    {
        _path = Path.Combine(AppContext.BaseDirectory, ConfigDir, SettingsFileName);
        Load();
    }

    /// <summary>
    /// This is called from the composition root in App.axaml.cs, BEFORE any
    /// window exists. An uncaught exception here has nowhere to go except
    /// straight out of OnFrameworkInitializationCompleted, which kills the
    /// whole process before a window is ever shown. This method must
    /// therefore never throw: any failure falls back to safe defaults.
    /// </summary>
    public void Load()
    {
        LastLoadFailed = false;
        try
        {
            if (!File.Exists(_path))
            {
                Save(); // create with defaults on first boot, matches credentials.ini's convention
                return;
            }

            var ini = IniFile.Load(_path);
            ThemeVariant = ini.GetString("app", "theme", "Dark");
            CloseToTray = ini.GetBool("app", "close_to_tray", false);
        }
        catch (Exception ex)
        {
            LastLoadFailed = true;
            ThemeVariant = "Dark";
            CloseToTray = false;
            AppLogger.Warn("SettingsService.Load failed — falling back to defaults", ex);
        }
    }

    /// <summary>
    /// Best-effort persistence only. A write failure (read-only install
    /// folder — e.g. an unelevated Program Files install — a locked file,
    /// a missing directory that can't be created, etc.) must never crash
    /// the app or the Settings panel's Save button; the in-memory values
    /// already reflect the requested state for the rest of this session
    /// even if they can't be written to disk right now.
    /// </summary>
    public void Save()
    {
        try
        {
            var ini = new IniFile();
            ini.Set("app", "theme", ThemeVariant);
            ini.Set("app", "close_to_tray", CloseToTray);
            ini.Save(_path);
        }
        catch (Exception ex)
        {
            // Non-fatal — see method comment above. Logged so a silently
            // read-only install folder is at least visible after the fact.
            AppLogger.Warn("SettingsService.Save failed", ex);
        }
    }
}
