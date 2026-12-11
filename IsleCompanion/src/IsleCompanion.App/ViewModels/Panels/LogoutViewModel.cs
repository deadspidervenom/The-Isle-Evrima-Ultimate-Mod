using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// Settings sub-panel offering "back to the server menu" or "quit".
///
/// <para>
/// Only registered on builds where
/// <see cref="CompanionEndpoint.UseBakedInServer"/> is false. On a baked-in
/// build there is no menu to go back to — the app has exactly one server —
/// so the panel would offer a destination that doesn't exist, and quitting
/// is already the window's X button. MainWindowViewModel therefore doesn't
/// construct it at all rather than constructing it hidden: a panel that can
/// never be shown is one more thing in Panels for the AdminOnly guard and
/// the Shutdown loop to walk past.
/// </para>
///
/// <para>
/// Both commands are raised as events rather than acted on here. Tearing
/// down a session means disposing a service graph and swapping the
/// application's main window, which belongs to the composition root
/// (App.axaml.cs) — the same reason ServerChooserViewModel doesn't connect
/// to anything either.
/// </para>
/// </summary>
public sealed partial class LogoutViewModel : PanelViewModelBase
{
    public override string Title => "Log Out";
    public override string IconKey => "CogOutline";

    /// <summary>Raised by "Log out to menu". MainWindowViewModel forwards this up to App.axaml.cs.</summary>
    public event System.Action? LogoutToMenuRequested;

    /// <summary>Raised by "Quit to desktop".</summary>
    public event System.Action? QuitToDesktopRequested;

    [RelayCommand]
    private void LogoutToMenu() => LogoutToMenuRequested?.Invoke();

    [RelayCommand]
    private void QuitToDesktop() => QuitToDesktopRequested?.Invoke();
}
