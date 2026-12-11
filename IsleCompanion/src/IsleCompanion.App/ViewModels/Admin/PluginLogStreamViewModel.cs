using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Text;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// Admin-only panel that toggles the VOIP plugin's runtime
/// diagnostic logging on/off AND live-tails the actual log content — the
/// second half was missing entirely until now (this panel used to be just
/// the toggle, no viewer at all, despite's own spec describing "the
/// app tails that file directly").
///
/// AdminOnly is what makes this disappear from the sidebar entirely for a
/// non-admin session, via PanelViewModelBase.IsVisible.
///
/// The toggle is backed by <see cref="PluginLogControlService"/> — see
/// that service (and plg_logger.h's PollLogFlagFileIfDue) for the
/// companion-app-writes/plugin-polls IPC mechanism, fixed this same pass
/// (it was writing its flag file somewhere the plugin process had no way
/// to find). The tail below is unrelated to that IPC — it just reads the
/// plugin's own log file directly off disk, same file the plugin writes
/// to (%APPDATA%\Mumble\Mumble\Plugins\plg_ETUM.log), entirely
/// client-local, no server round-trip of any kind.
/// </summary>
public sealed partial class PluginLogStreamViewModel : PanelViewModelBase
{
    public override string Title => "Plugin Log Stream";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "LogRelay" };
    public override string IconKey => "TextBoxOutline";
    public override bool AdminOnly => true;

    // Keeps memory bounded for a long-running session — oldest lines drop
    // off once this many are showing, same "don't grow forever" reasoning
    // as every other live-updating collection in this app.
    private const int MaxLines = 1000;

    private readonly PluginLogControlService _pluginLogControl;
    private readonly string _logFilePath;
    private long _lastReadPosition;

    [ObservableProperty] private bool _pluginLoggingEnabled;

    public ObservableCollection<string> LogLines { get; } = new();

    [ObservableProperty] private string? _tailErrorText;
    public bool HasTailError => !string.IsNullOrEmpty(TailErrorText);
    partial void OnTailErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasTailError));

    // Previously claimed the
    // log lands at "logs\plugin_isle_positional.log next to this app" —
    // it never did; the plugin (a separate process) writes plg_ETUM.log
    // to %APPDATA%\Mumble\Mumble\Plugins\, which is also exactly where
    // this panel's own live tail below reads from.
    public string Note =>
        "Admin/local-testing only. Toggling this writes a flag file the VOIP " +
        "plugin (plugin_isle_positional.dll) polls at runtime — no Mumble " +
        "restart required. Logging is written to plg_ETUM.log in Mumble's own " +
        "Plugins folder, tailed live below.";

    /// <summary>Raised when the Back button is pressed —: returns to the new "Admin Logs" landing page, same shape as LogTailViewModelBase's own BackRequested.</summary>
    public event System.Action? BackRequested;

    [RelayCommand]
    private void Back() => BackRequested?.Invoke();

    public PluginLogStreamViewModel(PluginLogControlService pluginLogControl)
    {
        _pluginLogControl = pluginLogControl;
        _pluginLoggingEnabled = pluginLogControl.IsEnabled;

        var appData = Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData);
        _logFilePath = Path.Combine(appData, "Mumble", "Mumble", "Plugins", "plg_ETUM.log");

        // Tails from construction, independent of the companion server
        // connection or PluginLoggingEnabled's current value — this is a
        // local file read, nothing server-related, and shows whatever
        // history already exists regardless of whether logging happens to
        // be toggled on right this moment. Runs for the lifetime of the
        // app; no explicit teardown (same as this app's other
        // app-lifetime background loops — the process exiting is what
        // stops it).
        _ = TailLoopAsync();
    }

    partial void OnPluginLoggingEnabledChanged(bool value) =>
        _pluginLogControl.SetEnabled(value);

    [RelayCommand]
    private void ClearDisplayedLog() => LogLines.Clear();

    private async Task TailLoopAsync()
    {
        while (true)
        {
            try
            {
                if (File.Exists(_logFilePath))
                {
                    // FILE_SHARE_READ is all the plugin's own write handle
                    // requires from other readers (plg_logger.h's
                    // ensureOpen), so opening for read here alongside it
                    // is safe and won't block or be blocked.
                    using var fs = new FileStream(_logFilePath, FileMode.Open, FileAccess.Read,
                        FileShare.ReadWrite | FileShare.Delete);

                    // Shrunk = rotated (plg_logger.h truncates at 10 MB) —
                    // start over from the beginning rather than seeking
                    // past EOF or missing the post-rotation content.
                    if (fs.Length < _lastReadPosition)
                        _lastReadPosition = 0;

                    long toRead = fs.Length - _lastReadPosition;
                    if (toRead > 0)
                    {
                        fs.Seek(_lastReadPosition, SeekOrigin.Begin);

                        // Raw byte read, NOT a StreamReader wrapping fs —
                        // StreamReader's internal read-ahead buffering
                        // means fs.Position after reading lines doesn't
                        // reliably reflect "bytes consumed up to the last
                        // complete line," which would risk skipping or
                        // re-reading content across iterations. Reading
                        // raw bytes and tracking _lastReadPosition myself
                        // keeps this exact.
                        var buffer = new byte[toRead];
                        int totalRead = 0;
                        while (totalRead < toRead)
                        {
                            int n = await fs.ReadAsync(buffer.AsMemory(totalRead, (int)toRead - totalRead));
                            if (n == 0) break; // shouldn't happen mid-file, but don't spin if it does
                            totalRead += n;
                        }
                        _lastReadPosition += totalRead;

                        var text = Encoding.UTF8.GetString(buffer, 0, totalRead);
                        var lines = text.Split('\n', StringSplitOptions.RemoveEmptyEntries);
                        foreach (var rawLine in lines)
                        {
                            var line = rawLine.TrimEnd('\r');
                            if (line.Length == 0) continue;

                            LogLines.Add(line);
                            while (LogLines.Count > MaxLines)
                                LogLines.RemoveAt(0);
                        }
                    }
                }

                TailErrorText = null;
            }
            catch (Exception ex)
            {
                // Best-effort — a transient read failure (e.g. the plugin
                // mid-rotation-truncate at the exact moment we opened the
                // file) shouldn't crash the panel; just surface it and
                // keep trying next tick.
                TailErrorText = $"Log read error: {ex.Message}";
            }

            await Task.Delay(1000);
        }
    }
}
