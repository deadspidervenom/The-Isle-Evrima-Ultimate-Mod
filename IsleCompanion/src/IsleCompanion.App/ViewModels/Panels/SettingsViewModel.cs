using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// LOCAL-ONLY app/GUI preferences (config\settings.ini). Deliberately
/// does NOT contain:
///   - A server host/port field. The connection target is hardcoded at
///     build time (<see cref="CompanionEndpoint"/>) and is never stored in
///     settings.ini or exposed as an editable field anywhere in the GUI —
///     if an operator needs players pointed at a different address, that's
///     a rebuild, not a runtime setting.
///   - A plugin-logging toggle. That control is intentionally admin-only
///     and lives in the Admin-only Plugin Log Stream panel,
///     backed by <see cref="PluginLogControlService"/> — not here, and not
///     visible to non-admin sessions at all.
///   - A general minimize-on-startup option. What IS here now is a single
///     "minimize/close to tray" toggle (<see cref="CloseToTray"/>) — off by default,
///     matching the app's original always-exits-on-close behavior until an
///     operator opts in. Changing it takes effect on next launch, not live
///     (see App.axaml.cs, which reads it once at startup to decide whether
///     to create the tray icon at all) — same "restart required" convention
///     already used elsewhere in this project for load-time-only settings.
/// </summary>
public sealed partial class SettingsViewModel : PanelViewModelBase
{
    public override string Title => "Graphic Settings";
    public override string IconKey => "Monitor";

    private readonly SettingsService _settings;

    [ObservableProperty] private string _themeVariant;
    [ObservableProperty] private bool _closeToTray;
    [ObservableProperty] private string _saveStatus = string.Empty;

    /// <summary>
    /// The only valid values for ThemeVariant — a prior revision of this
    /// panel used a free-text TextBox for theme, which let it hold any
    /// string at all (typos, wrong casing, anything), most of which
    /// wouldn't actually correspond to a real theme. A dropdown bound to
    /// this fixed list is what the view should use instead.
    ///
    /// This used to be `static`, which
    /// Avalonia's compiled {Binding} can't resolve on the DataContext
    /// instance (same class of bug already found and fixed in
    /// AdminContentCreatorsViewModel's PlatformOptions/etc. earlier —
    /// see that file's own note). Instance property now.
    /// </summary>
    public IReadOnlyList<string> ThemeOptions { get; } = new[] { "Dark", "Light", "System" };

    public SettingsViewModel(SettingsService settings)
    {
        _settings = settings;

        // A settings.ini written before this fix (free-text TextBox) could
        // contain anything — normalize to a valid option so the ComboBox
        // always has something selected rather than showing blank.
        _themeVariant = ThemeOptions.Contains(settings.ThemeVariant) ? settings.ThemeVariant : "Dark";
        _closeToTray = settings.CloseToTray;
    }

    [RelayCommand]
    private void Save()
    {
        _settings.ThemeVariant = ThemeVariant;
        _settings.CloseToTray = CloseToTray;
        _settings.Save();

        //
        // Unlike CloseToTray (which genuinely needs a restart — see
        // App.axaml.cs's own comment on why), Avalonia applies a
        // RequestedThemeVariant change immediately. Applied live here
        // rather than only on the next launch.
        if (Avalonia.Application.Current is { } app)
            app.RequestedThemeVariant = SettingsService.ToAvaloniaThemeVariant(ThemeVariant);

        SaveStatus = "Saved. Theme applied. Restart Isle Companion for the close-to-tray change to take effect.";
    }

    [RelayCommand]
    private void RestoreDefaults()
    {
        ThemeVariant = "Dark";
        CloseToTray = false;
        SaveStatus = "Defaults restored — click Save to persist.";
    }
}
