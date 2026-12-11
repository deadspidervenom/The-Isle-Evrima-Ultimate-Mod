using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// guided first-run setup. Visible to every user (not
/// admin-gated), and deliberately independent of the companion server
/// connection: both pieces here (Mumble plugin install, firewall
/// exception) are purely local-machine actions a fresh install needs
/// regardless of whether the app has ever successfully linked yet.
///
/// Every panel view model, this one
/// included, is constructed eagerly in MainWindowViewModel's constructor —
/// i.e. before the main window is even shown, on every single launch. This
/// view model's constructor used to eagerly call RefreshFirewallStatus(),
/// which shells out to `netsh` synchronously on the UI thread. That meant
/// every app launch silently spawned a child process before the window
/// ever appeared — a real source of startup slowness/hangs, and exactly
/// the kind of thing that should only ever happen because the PLAYER
/// clicked a button on this panel. The constructor below does nothing but
/// wire up commands; checking plugin/firewall status, installing the
/// plugin, and adding the firewall exception are now 100% user-initiated.
/// </summary>
public sealed partial class SetupViewModel : PanelViewModelBase
{
    public override string Title => "Setup";
    public override string IconKey => "WrenchOutline";

    private readonly SetupService _setup;

    [ObservableProperty] private bool _pluginInstalled;
    [ObservableProperty] private string _pluginStatusText = "Not checked yet — click \"Check status\".";
    [ObservableProperty] private string _pluginActionMessage = string.Empty;

    [ObservableProperty] private bool _firewallRulePresent;
    [ObservableProperty] private string _firewallStatusText = "Not checked yet — click \"Check status\".";
    [ObservableProperty] private string _firewallActionMessage = string.Empty;

    // [New] Separate from the app's own firewall section above — see
    // SetupService's own doc comment on why Mumble needs its own distinct
    // exception that nothing else here was ever actually adding.
    [ObservableProperty] private bool _mumbleFirewallRulePresent;
    [ObservableProperty] private string _mumbleFirewallStatusText = "Not checked yet — click \"Check status\".";
    [ObservableProperty] private string _mumbleFirewallActionMessage = string.Empty;

    // [New] Manual override for AddMumbleFirewallRules — both optional,
    // left blank they fall back to auto-detection (registry + common
    // Program Files paths). Needed for a portable Mumble install, a
    // non-default install location, or a renamed/rebranded build where
    // the exe isn't literally "mumble.exe" — see SetupService.
    // AddMumbleFirewallRules's own doc comment.
    [ObservableProperty] private string _mumbleFolderOverride = string.Empty;
    [ObservableProperty] private string _mumbleExeNameOverride = string.Empty;

    public SetupViewModel(SetupService setup)
    {
        _setup = setup;
        // Deliberately empty otherwise — see class remarks above. No file
        // checks, no process launches, nothing happens here until the
        // player clicks one of the buttons below.
    }

    /// <summary>Button: "Check status" (plugin). Cheap local file check only.</summary>
    [RelayCommand]
    private void RecheckPlugin()
    {
        var status = _setup.GetPluginStatus();
        PluginInstalled = status.IsInstalled;

        PluginStatusText = status.IsInstalled
            ? $"Installed{(status.InstalledVersion is { } v ? $" (v{v})" : string.Empty)}."
            : status.BundledPluginAvailable
                ? "Not installed."
                : $"Not installed, and no plugin file found in the install folder ({_setup.GetInstallFolderPath()}) — " +
                  "place plugin_isle_positional.dll there and click \"Check status\" again, or install manually with install.bat.";
    }

    /// <summary>Button: "Install now" (plugin). Only ever runs on click.</summary>
    [RelayCommand]
    private void InstallPlugin()
    {
        var (success, message) = _setup.InstallMumblePlugin();
        PluginActionMessage = message;
        if (success)
            RecheckPlugin();
    }

    /// <summary>Button: "Open install folder" (plugin). Creates the folder if it doesn't exist yet.</summary>
    [RelayCommand]
    private void OpenInstallFolder() => _setup.OpenInstallFolder();

    /// <summary>Button: "Check status" (firewall). This is the one that shells out to netsh — user-triggered only.</summary>
    [RelayCommand]
    private void RecheckFirewall()
    {
        FirewallRulePresent = _setup.IsFirewallRulePresent();
        FirewallStatusText = FirewallRulePresent
            ? "Outbound exception present."
            : "No outbound exception found yet — this is normal on a fresh install; " +
              "you'll only need this if the app has trouble connecting.";
    }

    /// <summary>Button: "Add exception (needs admin)". Only ever runs on click.</summary>
    [RelayCommand]
    private void AddFirewallException()
    {
        var (success, message) = _setup.AddFirewallRules();
        FirewallActionMessage = message;
        if (success)
            RecheckFirewall();
    }

    [RelayCommand]
    private void OpenFirewallSettings() => _setup.OpenWindowsFirewallSettings();

    /// <summary>Button: "Check status" (Mumble firewall). Same "user-triggered only" reasoning as RecheckFirewall.</summary>
    [RelayCommand]
    private void RecheckMumbleFirewall()
    {
        MumbleFirewallRulePresent = _setup.IsMumbleFirewallRulePresent();
        MumbleFirewallStatusText = MumbleFirewallRulePresent
            ? "Outbound exception present."
            : "No outbound exception found yet — you'll only need this if Mumble VOIP has trouble connecting " +
              "(this is separate from the app's own connection above — Mumble is its own program).";
    }

    /// <summary>Button: "Add exception (needs admin)" (Mumble firewall). Only ever runs on click.</summary>
    [RelayCommand]
    private void AddMumbleFirewallException()
    {
        var (success, message) = _setup.AddMumbleFirewallRules(MumbleFolderOverride, MumbleExeNameOverride);
        MumbleFirewallActionMessage = message;
        if (success)
            RecheckMumbleFirewall();
    }
}
