using System.ComponentModel;
using System.Diagnostics;

namespace IsleCompanion.App.Services;

/// <summary>Result of checking whether the Mumble plugin is installed.</summary>
public sealed class MumblePluginStatus
{
    public bool IsInstalled { get; init; }
    public string? InstalledVersion { get; init; }
    public bool BundledPluginAvailable { get; init; }
    public string? BundledVersion { get; init; }
}

/// <summary>
/// Backs the Setup panel: guided first-run help that doesn't
/// depend on the companion server connection at all — Mumble VOIP plugin
/// detection/one-click install, a Windows Firewall outbound-exception
/// helper for this app's own connection, and — [New] — a SEPARATE
/// firewall exception for Mumble itself (mumble.exe), which neither of the
/// other two pieces ever actually covered (this app's own rule is scoped
/// to this app's own exe; installing the plugin is just a file copy).
/// All three mirror the existing install.bat/companion_install.bat scripts'
/// behavior (same destination folder, same rule names) so a player who
/// runs the batch script once and this panel another time never ends up
/// with duplicate, conflicting state.
/// </summary>
public sealed class SetupService
{
    private const string PluginFileName = "plugin_isle_positional.dll";
    private const string FirewallOutRuleName = "IsleCompanion App (Out)";
    private const string FirewallInRuleName = "IsleCompanion App (In)";

    // [New] Neither of the two rules above, nor InstallMumblePlugin (which
    // only ever copies a DLL into Mumble's plugins folder), touch Mumble's
    // OWN firewall exception at all — Mumble is a completely separate
    // program (mumble.exe), and Windows Firewall's program-scoped rules
    // only ever apply to the exact executable path named in the rule. A
    // rule for IsleCompanion.App.exe has no bearing on mumble.exe's own
    // traffic, and copying a plugin DLL is just a file copy — nothing
    // about it touches the firewall. So if Mumble VOIP can't connect,
    // THIS is the exception that's actually missing; the two above aren't
    // it.
    private const string MumbleFirewallOutRuleName = "IsleCompanion Mumble VOIP (Out)";
    private const string MumbleFirewallInRuleName = "IsleCompanion Mumble VOIP (In)";

    private readonly string _mumblePluginsDir;
    private readonly string _installFolderPath;
    private readonly string _bundledPluginPath;

    public SetupService()
    {
        var appData = Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData);
        _mumblePluginsDir = Path.Combine(appData, "Mumble", "Mumble", "Plugins");

        //
        // Previously named "vendor" and documented as "the plugin DLL
        // ships sitting next to the app" — but nothing in this repo or
        // its build actually puts a real plugin_isle_positional.dll
        // there; it was always going to be an empty expectation unless
        // someone manually dropped a file in. Renamed to "install" and
        // reframed honestly: this is a folder an admin/operator places
        // the real plugin DLL into themselves before distributing a
        // build, not something the app ships with. GetInstallFolderPath/
        // OpenInstallFolder below exist so the Setup panel can point
        // directly at this exact folder rather than the user needing
        // to already know it exists.
        _installFolderPath = Path.Combine(AppContext.BaseDirectory, "install");
        _bundledPluginPath = Path.Combine(_installFolderPath, PluginFileName);
    }

    /// <summary>
    /// The exact folder the plugin DLL needs to be placed in. Exposed so
    /// the Setup panel can show it as text and/or open it directly (see
    /// OpenInstallFolder) rather than the user needing to know or guess
    /// the path themselves.
    /// </summary>
    public string GetInstallFolderPath() => _installFolderPath;

    /// <summary>
    /// Opens the install folder in File Explorer, creating it first if it
    /// doesn't exist yet — so "place the DLL here" always has somewhere
    /// real to point at, even on a completely fresh install where no one
    /// has placed anything there yet.
    /// </summary>
    public void OpenInstallFolder()
    {
        try
        {
            Directory.CreateDirectory(_installFolderPath);
            Process.Start(new ProcessStartInfo("explorer.exe", $"\"{_installFolderPath}\"")
            {
                UseShellExecute = true,
            });
        }
        catch (Exception ex)
        {
            // Best-effort convenience only, same reasoning as
            // OpenWindowsFirewallSettings below — nothing to recover here.
            AppLogger.Warn("OpenInstallFolder failed", ex);
        }
    }

    /// <summary>
    /// Checks both "is it already installed" and "do we even have a copy to
    /// offer" — the Setup panel needs both to decide what to show/offer.
    /// </summary>
    public MumblePluginStatus GetPluginStatus()
    {
        string? installedVersion = null;
        var installed = false;

        var installedPath = Path.Combine(_mumblePluginsDir, PluginFileName);
        if (File.Exists(installedPath))
        {
            installed = true;
            installedVersion = TryReadFileVersion(installedPath);
        }

        var bundledAvailable = File.Exists(_bundledPluginPath);
        var bundledVersion = bundledAvailable ? TryReadFileVersion(_bundledPluginPath) : null;

        return new MumblePluginStatus
        {
            IsInstalled = installed,
            InstalledVersion = installedVersion,
            BundledPluginAvailable = bundledAvailable,
            BundledVersion = bundledVersion,
        };
    }

    private static string? TryReadFileVersion(string path)
    {
        try
        {
            return FileVersionInfo.GetVersionInfo(path).FileVersion;
        }
        catch
        {
            // Missing/invalid version resource isn't fatal to detection —
            // the file existing is what actually matters.
            return null;
        }
    }

    /// <summary>
    /// One-click install: copies the bundled plugin DLL into Mumble's
    /// plugin folder, creating that folder if needed (mirrors install.bat).
    /// No elevation needed — this is a plain per-user AppData copy.
    /// </summary>
    public (bool Success, string Message) InstallMumblePlugin()
    {
        if (!File.Exists(_bundledPluginPath))
        {
            AppLogger.Warn($"InstallMumblePlugin: no copy found at {_bundledPluginPath}");
            return (false,
                $"No plugin file found in the install folder ({_installFolderPath}). " +
                $"Place {PluginFileName} there, then click \"Install now\" again — or install manually with install.bat.");
        }

        try
        {
            Directory.CreateDirectory(_mumblePluginsDir);
            var dest = Path.Combine(_mumblePluginsDir, PluginFileName);
            File.Copy(_bundledPluginPath, dest, overwrite: true);
            AppLogger.Info($"Mumble plugin installed to {dest}");
            return (true, "Installed. Restart Mumble for the plugin to load.");
        }
        catch (IOException ex)
        {
            // The overwhelmingly common cause: Mumble has the DLL loaded
            // and locked right now.
            AppLogger.Warn("InstallMumblePlugin: copy failed (likely Mumble has the DLL locked)", ex);
            return (false, "Could not copy the plugin — close Mumble first if it's running, then try again.");
        }
        catch (UnauthorizedAccessException ex)
        {
            AppLogger.Warn("InstallMumblePlugin: access denied", ex);
            return (false, "Could not copy the plugin — access denied writing to the Mumble plugins folder.");
        }
        catch (Exception ex)
        {
            AppLogger.Error("InstallMumblePlugin failed", ex);
            return (false, $"Install failed: {ex.Message}");
        }
    }

    /// <summary>
    /// Best-effort, non-elevated read of whether the outbound rule already
    /// exists. `netsh ... show rule` doesn't require admin rights to query,
    /// only to add/delete. This shells out to a child process, so it is
    /// only ever invoked from the Setup panel's "Check status" button
    /// click — never automatically (see SetupViewModel's class remarks).
    /// </summary>
    public bool IsFirewallRulePresent()
    {
        try
        {
            var psi = new ProcessStartInfo("netsh",
                $"advfirewall firewall show rule name=\"{FirewallOutRuleName}\"")
            {
                RedirectStandardOutput = true,
                UseShellExecute = false,
                CreateNoWindow = true,
            };
            using var proc = Process.Start(psi);
            if (proc is null) return false;

            var output = proc.StandardOutput.ReadToEnd();
            proc.WaitForExit(3000);
            return output.IndexOf("No rules match", StringComparison.OrdinalIgnoreCase) < 0;
        }
        catch (Exception ex)
        {
            // netsh missing/unavailable (non-Windows dev environment, etc.)
            // — treat as "can't tell", not "definitely missing".
            AppLogger.Warn("IsFirewallRulePresent: netsh check failed", ex);
            return false;
        }
    }

    /// <summary>
    /// Adds (or refreshes) both outbound and inbound program-scoped
    /// firewall rules for this app's own executable, elevated via a single
    /// UAC prompt — matches the program-scoped rule pair
    /// companion_install.bat already adds for IsleCompanion.exe. This is
    /// purely a client-side outbound-connection exception; it has
    /// nothing to do with the server's own inbound port.
    /// </summary>
    public (bool Success, string Message) AddFirewallRules()
    {
        string exePath;
        try
        {
            exePath = Process.GetCurrentProcess().MainModule?.FileName
                      ?? Path.Combine(AppContext.BaseDirectory, "IsleCompanion.exe");
        }
        catch
        {
            exePath = Path.Combine(AppContext.BaseDirectory, "IsleCompanion.exe");
        }

        // netsh itself has no "run several subcommands in one invocation"
        // syntax — that's cmd.exe's job. Delete-then-add makes re-running
        // this idempotent instead of piling up duplicate rules, same
        // reasoning already used in companion_install.bat.
        var script =
            $"netsh advfirewall firewall delete rule name=\"{FirewallOutRuleName}\" >nul 2>&1 & " +
            $"netsh advfirewall firewall delete rule name=\"{FirewallInRuleName}\" >nul 2>&1 & " +
            $"netsh advfirewall firewall add rule name=\"{FirewallOutRuleName}\" dir=out action=allow program=\"{exePath}\" enable=yes profile=any & " +
            $"netsh advfirewall firewall add rule name=\"{FirewallInRuleName}\" dir=in action=allow program=\"{exePath}\" enable=yes profile=any";

        var psi = new ProcessStartInfo("cmd.exe", $"/c \"{script}\"")
        {
            UseShellExecute = true,
            Verb = "runas",
            WindowStyle = ProcessWindowStyle.Hidden,
            CreateNoWindow = true,
        };

        try
        {
            using var proc = Process.Start(psi);
            proc?.WaitForExit();

            if (proc is not null && proc.ExitCode != 0)
            {
                AppLogger.Warn($"AddFirewallRules: netsh reported exit code {proc.ExitCode}");
                return (false, $"netsh reported an error (exit code {proc.ExitCode}). Try again, or add the exception manually.");
            }

            AppLogger.Info($"Firewall exception added for {exePath}");
            return (true, "Firewall exception added. You shouldn't see this prompt again unless the rule is removed.");
        }
        catch (Win32Exception ex) when (ex.NativeErrorCode == 1223)
        {
            // ERROR_CANCELLED — the user dismissed the UAC prompt.
            AppLogger.Info("AddFirewallRules: user cancelled the UAC prompt.");
            return (false, "Cancelled — the firewall exception was not added.");
        }
        catch (Exception ex)
        {
            AppLogger.Error("AddFirewallRules failed", ex);
            return (false, $"Could not add the firewall exception: {ex.Message}");
        }
    }

    /// <summary>Opens Windows' own Firewall settings page as a manual fallback.</summary>
    public void OpenWindowsFirewallSettings()
    {
        try
        {
            Process.Start(new ProcessStartInfo("explorer.exe", "shell:::{4026492F-2F69-46B8-B9BF-5654FC07E423}")
            {
                UseShellExecute = true,
            });
        }
        catch
        {
            // Best-effort convenience only — nothing to recover here if the
            // shell folder shortcut doesn't resolve on some Windows build.
        }
    }

    /// <summary>
    /// Best-effort mumble.exe location. Unlike this app's own exe path
    /// (Process.GetCurrentProcess().MainModule — trivial, it's always
    /// exactly this running process), there's no equivalent shortcut for a
    /// completely separate program that may or may not even be running —
    /// this has to actually go looking for it. Tries, in order:
    ///   1. The registry "App Paths" key most installers (Mumble's own
    ///      official installer included) register for their main exe —
    ///      the standard, most reliable way to ask Windows "where did this
    ///      known program actually get installed."
    ///   2. The two common fixed Program Files locations, as a fallback for
    ///      a portable/zip install that skipped the registry step.
    /// Returns null if none of those pan out — the caller surfaces that as
    /// "couldn't find Mumble" rather than guessing further or silently
    /// doing nothing.
    /// </summary>
    private static string? FindMumbleExecutablePath()
    {
        try
        {
            using var key = Microsoft.Win32.Registry.LocalMachine.OpenSubKey(
                @"SOFTWARE\Microsoft\Windows\CurrentVersion\App Paths\mumble.exe");
            if (key?.GetValue(null) is string regPath && File.Exists(regPath))
                return regPath;
        }
        catch (Exception ex)
        {
            AppLogger.Warn("FindMumbleExecutablePath: registry lookup failed", ex);
        }

        foreach (var candidate in new[]
                 {
                     Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "Mumble", "mumble.exe"),
                     Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86), "Mumble", "mumble.exe"),
                 })
        {
            if (File.Exists(candidate)) return candidate;
        }

        return null;
    }

    /// <summary>
    /// Same idea as IsFirewallRulePresent, for Mumble's own rule instead —
    /// see that method's doc comment for the "netsh show rule needs no
    /// elevation, only add/delete does" reasoning, which applies here too.
    /// </summary>
    public bool IsMumbleFirewallRulePresent()
    {
        try
        {
            var psi = new ProcessStartInfo("netsh",
                $"advfirewall firewall show rule name=\"{MumbleFirewallOutRuleName}\"")
            {
                RedirectStandardOutput = true,
                UseShellExecute = false,
                CreateNoWindow = true,
            };
            using var proc = Process.Start(psi);
            if (proc is null) return false;

            var output = proc.StandardOutput.ReadToEnd();
            proc.WaitForExit(3000);
            return output.IndexOf("No rules match", StringComparison.OrdinalIgnoreCase) < 0;
        }
        catch (Exception ex)
        {
            AppLogger.Warn("IsMumbleFirewallRulePresent: netsh check failed", ex);
            return false;
        }
    }

    /// <summary>
    /// Adds (or refreshes) both outbound and inbound program-scoped
    /// firewall rules for mumble.exe specifically — the exception this
    /// app's own AddFirewallRules (and InstallMumblePlugin, which is just a
    /// file copy) never actually covered. Same elevation/idempotency
    /// approach as AddFirewallRules — see its own doc comment.
    ///
    /// [New] overrideFolder/overrideExeName let the caller specify exactly
    /// where Mumble lives instead of relying on FindMumbleExecutablePath's
    /// auto-detection (registry App Paths lookup + the two common fixed
    /// Program Files locations) — needed for a portable install, a
    /// non-default install location, or a renamed/rebranded Mumble build
    /// where the exe genuinely isn't named "mumble.exe". Both optional and
    /// independent: an empty/whitespace overrideExeName still defaults to
    /// "mumble.exe" even if overrideFolder is given, so specifying just the
    /// folder is enough for the common "installed somewhere unusual but
    /// still named mumble.exe" case.
    /// </summary>
    public (bool Success, string Message) AddMumbleFirewallRules(string? overrideFolder = null, string? overrideExeName = null)
    {
        string? exePath;
        if (!string.IsNullOrWhiteSpace(overrideFolder))
        {
            var exeName = string.IsNullOrWhiteSpace(overrideExeName) ? "mumble.exe" : overrideExeName.Trim();
            var candidate = Path.Combine(overrideFolder.Trim(), exeName);
            if (!File.Exists(candidate))
            {
                AppLogger.Warn($"AddMumbleFirewallRules: override path does not exist: {candidate}");
                return (false, $"Could not find \"{exeName}\" in \"{overrideFolder.Trim()}\" — check the folder and exe name, then try again.");
            }
            exePath = candidate;
        }
        else
        {
            exePath = FindMumbleExecutablePath();
        }

        if (exePath is null)
        {
            AppLogger.Warn("AddMumbleFirewallRules: could not locate mumble.exe");
            return (false,
                "Could not find mumble.exe automatically (checked the registry and the usual Program Files " +
                "locations) — enter your Mumble folder (and exe name, if it isn't mumble.exe) above and try again.");
        }

        var script =
            $"netsh advfirewall firewall delete rule name=\"{MumbleFirewallOutRuleName}\" >nul 2>&1 & " +
            $"netsh advfirewall firewall delete rule name=\"{MumbleFirewallInRuleName}\" >nul 2>&1 & " +
            $"netsh advfirewall firewall add rule name=\"{MumbleFirewallOutRuleName}\" dir=out action=allow program=\"{exePath}\" enable=yes profile=any & " +
            $"netsh advfirewall firewall add rule name=\"{MumbleFirewallInRuleName}\" dir=in action=allow program=\"{exePath}\" enable=yes profile=any";

        var psi = new ProcessStartInfo("cmd.exe", $"/c \"{script}\"")
        {
            UseShellExecute = true,
            Verb = "runas",
            WindowStyle = ProcessWindowStyle.Hidden,
            CreateNoWindow = true,
        };

        try
        {
            using var proc = Process.Start(psi);
            proc?.WaitForExit();

            if (proc is not null && proc.ExitCode != 0)
            {
                AppLogger.Warn($"AddMumbleFirewallRules: netsh reported exit code {proc.ExitCode}");
                return (false, $"netsh reported an error (exit code {proc.ExitCode}). Try again, or add the exception manually.");
            }

            AppLogger.Info($"Mumble firewall exception added for {exePath}");
            return (true, "Firewall exception added for Mumble. You shouldn't need this again unless the rule is removed.");
        }
        catch (Win32Exception ex) when (ex.NativeErrorCode == 1223)
        {
            AppLogger.Info("AddMumbleFirewallRules: user cancelled the UAC prompt.");
            return (false, "Cancelled — the firewall exception was not added.");
        }
        catch (Exception ex)
        {
            AppLogger.Error("AddMumbleFirewallRules failed", ex);
            return (false, $"Could not add the firewall exception: {ex.Message}");
        }
    }
}
