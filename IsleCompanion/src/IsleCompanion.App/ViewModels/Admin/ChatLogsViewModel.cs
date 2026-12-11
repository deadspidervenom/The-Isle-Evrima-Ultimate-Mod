using System.Collections.Generic;
using System.Collections.ObjectModel;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// Chat Logs — live tail of decoded in-game chat, relayed from the
/// server via BuildChatLinePush() (mod_chat_hook.cpp, called from the same
/// site as — and gated identically to — the existing chat_log.txt write)
/// + CompanionTcpServer::PushToAllAdmins.
///
/// Deliberately its own class rather than a LogTailViewModelBase subclass:
/// that base is built around a single pre-rendered LOG_LINE string per
/// push, but CHAT_LINE carries structured fields (steamId/displayName/
/// chatMode/text/isAdmin) the server already has broken out post-decode —
/// keeping them structured here lets the view highlight admin chat and
/// leaves room for filtering by mode later without re-parsing a string.
/// Same shape otherwise: AdminOnly, capped collection, UI-thread-marshaled
/// mutations (ConnectionService.Pushed fires off the receive thread — see
/// LogTailViewModelBase's own remarks, same reasoning applies here).
/// </summary>
public sealed partial class ChatLogsViewModel : PanelViewModelBase
{
    public override string Title => "Chat Logs";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "ChatHook" };
    public override string IconKey => "TextBoxOutline"; // matches the existing Chat Logs placeholder's icon key in MainWindowViewModel
    public override bool AdminOnly => true;

    private const int MaxLines = 1000;

    private readonly ConnectionService _connection;

    public ObservableCollection<ChatLogEntry> Entries { get; } = new();

    /// <summary>Raised when the Back button is pressed —: returns to the new "Admin Logs" landing page, same shape as LogTailViewModelBase's own BackRequested.</summary>
    public event System.Action? BackRequested;

    [RelayCommand]
    private void Back() => BackRequested?.Invoke();

    public ChatLogsViewModel(ConnectionService connection)
    {
        _connection = connection;

        // Lives for the app's lifetime, same as every other panel's
        // Pushed subscription (e.g. LogTailViewModelBase) — no explicit
        // unsubscribe, process exit is what stops it.
        _connection.Pushed += OnPushed;
    }

    [RelayCommand]
    private void ClearDisplayedLog() => Entries.Clear();

    private void OnPushed(CompanionPush push)
    {
        if (push.Push != "CHAT_LINE") return;

        var entry = ChatLogEntry.FromJson(push.Raw);
        if (string.IsNullOrEmpty(entry.SteamId)) return; // malformed/incomplete push — drop rather than show a blank row

        Dispatcher.UIThread.Post(() =>
        {
            Entries.Add(entry);
            while (Entries.Count > MaxLines)
                Entries.RemoveAt(0);
        });
    }
}
