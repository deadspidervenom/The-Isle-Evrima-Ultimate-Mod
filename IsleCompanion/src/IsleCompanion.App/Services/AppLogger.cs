using System.Text;

namespace IsleCompanion.App.Services;

/// <summary>
/// Minimal, dependency-free file logger — logs\IsleCompanion.log, next to
/// the exe (same "logs\" folder tier already used for the Mumble plugin's
/// own log). This is purely a LOCAL, this-machine
/// diagnostic log for the companion app itself: startup/shutdown,
/// connection state changes, link/auth outcomes, and — critically —
/// anything that would otherwise crash the app with zero visible trace.
///
/// [Why this exists] A self-contained, console-less Release build gives
/// NO visible error dialog on a crash — an unhandled exception during
/// startup just silently ends the process (this is exactly what happened
/// with an earlier build: a malformed embedded icon threw the instant the
/// main window was constructed, and the app simply vanished with no way to
/// tell why). <see cref="Init"/> wires up AppDomain/TaskScheduler handlers
/// in Program.cs specifically so a repeat of that class of bug leaves a
/// concrete "FATAL ... " line behind instead of nothing at all.
///
/// Every method here is best-effort and must NEVER itself throw — a
/// logging failure (locked file, read-only folder, disk full) must never
/// be what actually crashes the app.
/// </summary>
public static class AppLogger
{
    private const string LogDir = "logs";
    private const string LogFileName = "IsleCompanion.log";
    private const long MaxBytesBeforeRotate = 5 * 1024 * 1024; // 5 MB, mirrors plg_logger.h's rotation convention

    private static readonly object Sync = new();
    private static string? _path;

    /// <summary>
    /// Call once, as the very first thing in Program.Main — before any
    /// Avalonia type is touched. Resolves the log path, rotates an
    /// oversized existing log, and writes a session-start banner. Safe to
    /// call even if the logs\ folder can't be created (every subsequent
    /// Write() call below already no-ops safely when <see cref="_path"/>
    /// stays null).
    /// </summary>
    public static void Init()
    {
        try
        {
            var dir = Path.Combine(AppContext.BaseDirectory, LogDir);
            Directory.CreateDirectory(dir);
            _path = Path.Combine(dir, LogFileName);
            RotateIfTooBig();
        }
        catch
        {
            _path = null;
        }

        Info($"──────── IsleCompanion starting (v{AppVersion}) — PID {Environment.ProcessId} ────────");
    }

    private static string AppVersion =>
        System.Reflection.Assembly.GetExecutingAssembly().GetName().Version?.ToString() ?? "unknown";

    private static void RotateIfTooBig()
    {
        if (_path is null) return;
        try
        {
            var info = new FileInfo(_path);
            if (info.Exists && info.Length > MaxBytesBeforeRotate)
            {
                var oldPath = Path.Combine(Path.GetDirectoryName(_path)!, "IsleCompanion.old.log");
                File.Copy(_path, oldPath, overwrite: true);
                File.WriteAllText(_path, string.Empty);
            }
        }
        catch
        {
            // Best-effort — an oversized/unrotated log is still a working log.
        }
    }

    public static void Info(string message) => Write("INFO ", message);

    public static void Warn(string message) => Write("WARN ", message);
    public static void Warn(string message, Exception ex) => Write("WARN ", $"{message}: {ex}");

    public static void Error(string message, Exception? ex = null) =>
        Write("ERROR", ex is null ? message : $"{message}: {ex}");

    /// <summary>
    /// For exceptions that are about to take (or just took) the whole
    /// process down — an AppDomain.UnhandledException, or anything
    /// escaping Program.Main's own try/catch. This is the single most
    /// important line in this whole class for after-the-fact diagnosis.
    /// </summary>
    public static void Fatal(string message, Exception? ex) =>
        Write("FATAL", ex is null ? message : $"{message}: {ex}");

    private static void Write(string level, string message)
    {
        if (_path is null) return;

        var line = $"[{DateTime.UtcNow:yyyy-MM-dd HH:mm:ss.fff}Z] [{level}] {message}{Environment.NewLine}";

        try
        {
            lock (Sync)
            {
                File.AppendAllText(_path, line, new UTF8Encoding(encoderShouldEmitUTF8Identifier: false));
            }
        }
        catch
        {
            // Swallowed — see class remarks. A logging failure must never
            // be what crashes the app.
        }
    }
}
