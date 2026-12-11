namespace IsleCompanion.App.Services;

/// <summary>
/// Admin-only, runtime control surface for the VOIP plugin's diagnostic log
/// file. This is NOT a general app preference
/// (hence it is its own service, not a SettingsService field) and it is NOT
/// exposed anywhere except the admin-gated Plugin Log Stream panel
/// — a non-admin session never sees this toggle at all.
///
/// Mechanism: writes a small, well-known local flag file the plugin can
/// poll (e.g. on mumble_init and periodically thereafter) to decide whether
/// plg_ETUM.log should be written this session. This keeps the toggle
/// effective without requiring a shared-memory/IPC channel between two
/// separate processes (the companion app and the player's Mumble client)
/// for what is fundamentally a rare, admin-driven diagnostic switch.
/// </summary>
public sealed class PluginLogControlService
{
    private const string FlagFileName = "plugin_log_enabled.flag";

    private readonly string _path;

    public bool IsEnabled { get; private set; }

    public PluginLogControlService()
    {
        // Previously wrote to AppContext.BaseDirectory\config\ — the
        // companion app's OWN install directory. The plugin (a separate
        // process, plugin_isle_positional.dll running inside Mumble) has no
        // way to discover that location. Moved to the same folder the
        // plugin already writes plg_ETUM.log to (%APPDATA%\Mumble\Mumble\
        // Plugins\ — see plg_main.cpp's initLogger and
        // PluginLogStreamViewModel's matching tail path), which the plugin
        // can trivially poll since it's already reading/writing there.
        var appData = Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData);
        _path = Path.Combine(appData, "Mumble", "Mumble", "Plugins", FlagFileName);
        IsEnabled = TryReadFlag();
    }

    private bool TryReadFlag()
    {
        try
        {
            return File.Exists(_path) && File.ReadAllText(_path).Trim() == "1";
        }
        catch
        {
            return false;
        }
    }

    public void SetEnabled(bool enabled)
    {
        IsEnabled = enabled;
        try
        {
            var dir = Path.GetDirectoryName(_path);
            if (!string.IsNullOrEmpty(dir))
                Directory.CreateDirectory(dir);
            File.WriteAllText(_path, enabled ? "1" : "0");
        }
        catch
        {
            // Best-effort — a failed write here shouldn't crash the admin
            // panel; the in-memory IsEnabled still reflects what the
            // operator asked for even if persistence briefly failed.
        }
    }
}
