using System.Collections.Generic;
using CommunityToolkit.Mvvm.Input;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// landing page for the five log-type panels
/// (Chat Logs, Server Log, Mod Log, Mixed Log, Plugin Log Stream), which
/// used to each have their own top-level Admin sidebar entry. A real panel with the same "grid of cards, one per
/// destination, each just a name + Open →" shape PointShopViewModel
/// already established for Skins/Content Creator Skins, just with five
/// cards instead of two and no purchase logic involved.
///
/// This view model owns none of the five view models it navigates to —
/// MainWindowViewModel constructs all five exactly as before and wires
/// each Open*Requested here to SelectedPanel, then wires each of the
/// five's own BackRequested back to this page. All five keep their
/// existing spot in Panels (so the AdminOnly sidebar-visibility gate and
/// ViewLocator resolution still see them) — they've just lost their own
/// Groups entry.
/// </summary>
public sealed partial class AdminLogsViewModel : PanelViewModelBase
{
    public override string Title => "Admin Logs";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "LogRelay" };
    public override string IconKey => "TextBoxOutline";
    public override bool AdminOnly => true;

    /// <summary>Raised when the "Chat Logs" card is clicked.</summary>
    public event System.Action? OpenChatLogsRequested;

    /// <summary>Raised when the "Server Log" card is clicked.</summary>
    public event System.Action? OpenServerLogRequested;

    /// <summary>Raised when the "Mod Log" card is clicked.</summary>
    public event System.Action? OpenModLogRequested;

    /// <summary>Raised when the "Mixed Log" card is clicked.</summary>
    public event System.Action? OpenMixedLogRequested;

    /// <summary>Raised when the "Plugin Log Stream" card is clicked.</summary>
    public event System.Action? OpenPluginLogStreamRequested;

    [RelayCommand]
    private void OpenChatLogs() => OpenChatLogsRequested?.Invoke();

    [RelayCommand]
    private void OpenServerLog() => OpenServerLogRequested?.Invoke();

    [RelayCommand]
    private void OpenModLog() => OpenModLogRequested?.Invoke();

    [RelayCommand]
    private void OpenMixedLog() => OpenMixedLogRequested?.Invoke();

    [RelayCommand]
    private void OpenPluginLogStream() => OpenPluginLogStreamRequested?.Invoke();
}
