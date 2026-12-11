using System;
using System.Collections.ObjectModel;
using System.Linq;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Shell;

/// <summary>Which page of the chooser is on screen. One window, four states — see the class remarks on ServerChooserViewModel.</summary>
public enum ChooserPage
{
    Menu,
    DirectConnect,
    ServerList,
    ServerEditor,
}

/// <summary>
/// The pre-session screen shown only on builds where
/// <see cref="CompanionEndpoint.UseBakedInServer"/> is false. Nothing here
/// exists on a baked-in build, which goes straight to the main window.
///
/// <para>
/// One window with four swapped pages rather than four windows. The pages
/// are small, always modal to each other in practice, and every one of them
/// ends by either connecting or going back — four real windows would mean
/// four sets of open/close/focus/ownership handling to get exactly one
/// screen visible at a time.
/// </para>
///
/// <para>
/// This view model does NOT connect to anything. It resolves an endpoint
/// and raises <see cref="ConnectRequested"/>; App.axaml.cs owns what
/// happens next, because building a session means building a service graph
/// and a window, which is a composition-root job rather than a chooser one.
/// </para>
/// </summary>
public sealed partial class ServerChooserViewModel : ObservableObject
{
    private readonly ServerListService _store;

    /// <summary>Raised with a resolved host/port once the player has chosen. App.axaml.cs builds the session.</summary>
    public event Action<string, int>? ConnectRequested;

    /// <summary>Raised by the menu's Exit button. App.axaml.cs shuts the app down.</summary>
    public event Action? ExitRequested;

    public ObservableCollection<ServerEntry> Servers { get; } = new();

    [ObservableProperty] private ChooserPage _page = ChooserPage.Menu;

    // Compiled bindings can't switch on an enum without a converter, and a
    // converter for four states is more machinery than four bools.
    public bool IsMenuPage => Page == ChooserPage.Menu;
    public bool IsDirectPage => Page == ChooserPage.DirectConnect;
    public bool IsListPage => Page == ChooserPage.ServerList;
    public bool IsEditorPage => Page == ChooserPage.ServerEditor;

    partial void OnPageChanged(ChooserPage value)
    {
        OnPropertyChanged(nameof(IsMenuPage));
        OnPropertyChanged(nameof(IsDirectPage));
        OnPropertyChanged(nameof(IsListPage));
        OnPropertyChanged(nameof(IsEditorPage));
        // A message from the page being left would be confusing on the page
        // being entered.
        ErrorText = null;
    }

    [ObservableProperty] private string? _errorText;
    public bool HasError => !string.IsNullOrEmpty(ErrorText);
    partial void OnErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasError));

    // ── Direct connect fields ────────────────────────────────────────────
    [ObservableProperty] private string _directHost = string.Empty;
    [ObservableProperty] private string _directPort = "27021";

    // ── Server list / editor state ───────────────────────────────────────
    [ObservableProperty] private ServerEntry? _selectedServer;

    public bool HasSelection => SelectedServer is not null;
    public bool HasNoServers => Servers.Count == 0;

    partial void OnSelectedServerChanged(ServerEntry? value) => OnPropertyChanged(nameof(HasSelection));

    [ObservableProperty] private string _editName = string.Empty;
    [ObservableProperty] private string _editHost = string.Empty;
    [ObservableProperty] private string _editPort = "27021";

    /// <summary>Null while adding, the entry being changed while editing. Decides which of the two the editor's Save does.</summary>
    private ServerEntry? _editing;

    public string EditorTitle => _editing is null ? "Add server" : "Edit server";

    public ServerChooserViewModel(ServerListService store)
    {
        _store = store;
        foreach (var s in _store.Load()) Servers.Add(s);
        if (_store.LastError is { } err) ErrorText = err;
        OnPropertyChanged(nameof(HasNoServers));
    }

    // ── Menu ─────────────────────────────────────────────────────────────
    [RelayCommand] private void GoDirectConnect() => Page = ChooserPage.DirectConnect;
    [RelayCommand] private void GoServerList() => Page = ChooserPage.ServerList;
    [RelayCommand] private void Exit() => ExitRequested?.Invoke();
    [RelayCommand] private void BackToMenu() => Page = ChooserPage.Menu;

    // ── Direct connect ───────────────────────────────────────────────────
    [RelayCommand]
    private void DirectConnect()
    {
        if (!TryResolve(DirectHost, DirectPort, out var host, out var port, out var error))
        {
            ErrorText = error;
            return;
        }
        ConnectRequested?.Invoke(host, port);
    }

    // ── Server list ──────────────────────────────────────────────────────
    [RelayCommand]
    private void ConnectSelected()
    {
        if (SelectedServer is not { } s)
        {
            ErrorText = "Pick a server first.";
            return;
        }
        ConnectRequested?.Invoke(s.Host, s.Port);
    }

    [RelayCommand]
    private void AddServer()
    {
        _editing = null;
        EditName = string.Empty;
        EditHost = string.Empty;
        EditPort = "27021";
        OnPropertyChanged(nameof(EditorTitle));
        Page = ChooserPage.ServerEditor;
    }

    [RelayCommand]
    private void EditServer()
    {
        if (SelectedServer is not { } s)
        {
            ErrorText = "Pick a server to edit.";
            return;
        }
        _editing = s;
        EditName = s.DisplayName;
        EditHost = s.Host;
        EditPort = s.Port.ToString();
        OnPropertyChanged(nameof(EditorTitle));
        Page = ChooserPage.ServerEditor;
    }

    [RelayCommand]
    private void DeleteServer()
    {
        if (SelectedServer is not { } s)
        {
            ErrorText = "Pick a server to delete.";
            return;
        }
        Servers.Remove(s);
        SelectedServer = null;
        OnPropertyChanged(nameof(HasNoServers));
        Persist();
    }

    // ── Editor ───────────────────────────────────────────────────────────
    [RelayCommand]
    private void SaveServer()
    {
        var name = EditName?.Trim() ?? string.Empty;
        if (name.Length == 0)
        {
            ErrorText = "Give the server a display name.";
            return;
        }

        // Unique by name, as specified. Compared case-insensitively and
        // excluding the entry being edited — otherwise renaming a server to
        // its own current name would collide with itself.
        if (Servers.Any(s => !ReferenceEquals(s, _editing) &&
                             string.Equals(s.DisplayName, name, StringComparison.OrdinalIgnoreCase)))
        {
            ErrorText = $"There's already a server called \"{name}\".";
            return;
        }

        if (!TryResolve(EditHost, EditPort, out var host, out var port, out var error))
        {
            ErrorText = error;
            return;
        }

        if (_editing is null)
        {
            var entry = ServerEntry.New(name, host, port);
            Servers.Add(entry);
            SelectedServer = entry;
        }
        else
        {
            _editing.DisplayName = name;
            _editing.Host = host;
            _editing.Port = port;

            // ServerEntry's fields are plain settable properties, not
            // [ObservableProperty] — the list is small and rebuilt rarely,
            // so rather than making the model observable for this one case,
            // the edited row is replaced in place to force the row to
            // re-render.
            var index = Servers.IndexOf(_editing);
            if (index >= 0)
            {
                Servers[index] = _editing;
                SelectedServer = _editing;
            }
        }

        OnPropertyChanged(nameof(HasNoServers));
        Persist();
        Page = ChooserPage.ServerList;
    }

    [RelayCommand]
    private void CancelEdit() => Page = ChooserPage.ServerList;

    private void Persist()
    {
        if (!_store.Save(Servers))
            ErrorText = _store.LastError ?? "Could not save the server list.";
    }

    /// <summary>
    /// Validates a host/port pair typed by a person.
    ///
    /// The host is not resolved or pinged here — only checked for being
    /// non-empty. A DNS lookup on the UI thread to tell someone they typed
    /// a bad name is a poor trade when the connection attempt itself will
    /// report the same thing a moment later, with a real error.
    /// </summary>
    private static bool TryResolve(string? rawHost, string? rawPort,
        out string host, out int port, out string? error)
    {
        host = (rawHost ?? string.Empty).Trim();
        port = 0;
        error = null;

        if (host.Length == 0)
        {
            error = "Enter an address.";
            return false;
        }

        if (!int.TryParse((rawPort ?? string.Empty).Trim(), out port) || port <= 0 || port > 65535)
        {
            error = "Port must be a number between 1 and 65535.";
            return false;
        }

        return true;
    }
}
