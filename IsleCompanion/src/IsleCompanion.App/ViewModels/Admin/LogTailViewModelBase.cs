using System.Collections.Generic;
using System.Collections.ObjectModel;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// Server Log / Mod Log / Mixed Log — shared base for the three
/// concrete log-tail panels. Each instance subscribes to
/// <see cref="ConnectionService.Pushed"/> and keeps the subset of
/// LOG_LINE pushes whose "source" field is in <see cref="_acceptedSources"/>.
///
/// Server-side counterpart: mod_log_relay.h/.cpp's LogRelayTailer, two
/// instances (source "server" / "mod"), both broadcasting via
/// CompanionTcpServer::PushToAllAdmins — every currently-authenticated
/// admin session receives every LOG_LINE push regardless of which panel
/// (if any) they currently have open; filtering which lines actually
/// matter happens here, client-side, per panel instance.
///
/// AdminOnly = true for every derived panel — same precedent as
/// PluginLogStreamViewModel/AdminPlayerManagementViewModel. Note this is
/// a companion-server-relayed tail (round-trips through version.dll),
/// unlike PluginLogStreamViewModel's tail, which reads a local file
/// directly off disk with no server involvement at all — different
/// mechanism, same "keep memory bounded, auto-scroll" UX shape.
/// </summary>
public abstract partial class LogTailViewModelBase : PanelViewModelBase
{
    public override bool AdminOnly => true;

    // Keeps memory bounded for a long-running session — same cap/eviction
    // pattern as PluginLogStreamViewModel.LogLines.
    private const int MaxLines = 1000;

    private readonly ConnectionService _connection;
    private readonly HashSet<string> _acceptedSources;

    // Mixed Log prefixes each line with its source so the two interleaved
    // streams stay distinguishable — Server Log and Mod Log don't need
    // this since every line they show is already known to be theirs.
    // Derived purely from acceptedSources.Count rather than a separate
    // constructor flag, since "more than one accepted source" and "needs
    // a prefix to stay readable" are the same condition in practice.
    private readonly bool _prefixWithSource;

    public ObservableCollection<string> LogLines { get; } = new();

    /// <summary>Raised when the Back button is pressed —: all five log panels (this base's three plus ChatLogsViewModel/PluginLogStreamViewModel) lost their own sidebar entry in favor of a single "Admin Logs" landing page; MainWindowViewModel wires this to return to it, same "plain event, wired at the composition root" shape as SkinShopViewModel/ContentCreatorSkinsViewModel's own BackRequested.</summary>
    public event System.Action? BackRequested;

    [RelayCommand]
    private void Back() => BackRequested?.Invoke();

    protected LogTailViewModelBase(ConnectionService connection, IEnumerable<string> acceptedSources)
    {
        _connection = connection;
        _acceptedSources = new HashSet<string>(acceptedSources);
        _prefixWithSource = _acceptedSources.Count > 1;

        // Lives for the lifetime of the app, same as every other panel's
        // Pushed subscription (e.g. AccountInfoViewModel) — no explicit
        // unsubscribe, the process exiting is what stops it.
        _connection.Pushed += OnPushed;
    }

    [RelayCommand]
    private void ClearDisplayedLog() => LogLines.Clear();

    private void OnPushed(CompanionPush push)
    {
        if (push.Push != "LOG_LINE") return;

        var source = push.Raw["source"]?.GetValue<string>();
        if (source is null || !_acceptedSources.Contains(source)) return;

        var line = push.Raw["line"]?.GetValue<string>();
        if (string.IsNullOrEmpty(line)) return;

        var displayLine = _prefixWithSource ? $"[{source.ToUpperInvariant()}] {line}" : line;

        // ConnectionService.Pushed fires off the connection's own
        // background receive thread — confirmed by reading
        // ConnectionService.cs, no Dispatcher call anywhere near the
        // Pushed?.Invoke site. AccountInfoViewModel's OnPushed gets away
        // with direct off-thread property sets (existing, not-yet-fixed
        // looseness elsewhere, out of scope to touch here), but
        // ObservableCollection mutations are more thread-sensitive than a
        // plain property setter — WPF/Avalonia collection views can throw
        // or corrupt state if mutated off the UI thread while bound.
        Dispatcher.UIThread.Post(() =>
        {
            LogLines.Add(displayLine);
            while (LogLines.Count > MaxLines)
                LogLines.RemoveAt(0);
        });
    }
}
