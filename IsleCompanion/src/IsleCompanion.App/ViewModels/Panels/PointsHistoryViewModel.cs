using System.Collections.Generic;
using System;
using System.Threading.Tasks;
using System.Collections.ObjectModel;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// The player's own points history.
///
/// <para>
/// The server has appended every points change to points_ledger.ndjson
/// since the point system shipped, and nothing has ever read it. Account
/// Info could show a balance but never account for it, which makes any
/// dispute about points unanswerable for the player and for an admin.
/// </para>
///
/// <para>
/// Read-only and self-only by construction: the server uses the session's
/// own steam id and ignores anything in the request, so this panel cannot
/// be pointed at another player.
/// </para>
/// </summary>
public sealed partial class PointsHistoryViewModel : PanelViewModelBase
{
    public override string Title => "Points History";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "Points" };
    public override string IconKey => "CurrencyUsd";

    private readonly ConnectionService _connection;

    public ObservableCollection<PointsLedgerEntry> Entries { get; } = new();

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private string? _statusText;
    public bool HasStatus => !string.IsNullOrEmpty(StatusText);
    partial void OnStatusTextChanged(string? value) => OnPropertyChanged(nameof(HasStatus));

    /// <summary>
    /// When the displayed rows were fetched. Shown because this does not
    /// live-update: points accrue server-side and nothing pushes that, so a
    /// panel left open goes stale without saying so.
    /// </summary>
    [ObservableProperty] private DateTime? _lastUpdated;
    public bool HasLastUpdated => LastUpdated.HasValue;
    public string LastUpdatedLabel => LastUpdated is { } t ? $"Updated {t:HH:mm:ss}" : string.Empty;
    partial void OnLastUpdatedChanged(DateTime? value)
    {
        OnPropertyChanged(nameof(HasLastUpdated));
        OnPropertyChanged(nameof(LastUpdatedLabel));
    }

    public PointsHistoryViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        // Loads on authenticate rather than on panel open: the ledger is one
        // small file per player, and having it ready means the panel is
        // never blank on first view.
        if (state == ConnectionState.Authenticated)
            Dispatcher.UIThread.Post(() => { _ = RefreshAsync(); });
    }

    [RelayCommand]
    private async Task RefreshAsync()
    {
        IsLoading = true;
        StatusText = null;
        try
        {
            var resp = await _connection.GetMyPointsHistoryAsync();
            if (!resp.Ok || resp.Data is null)
            {
                StatusText = "Could not load your points history.";
                return;
            }

            Entries.Clear();
            if (resp.Data["entries"] is System.Text.Json.Nodes.JsonArray arr)
            {
                foreach (var node in arr)
                {
                    if (node is System.Text.Json.Nodes.JsonObject obj)
                        Entries.Add(PointsLedgerEntry.FromJson(obj));
                }
            }

            LastUpdated = DateTime.Now;

            if (Entries.Count == 0)
            {
                StatusText = "No points activity recorded yet. Entries appear here as you "
                           + "earn or spend points.";
            }
        }
        catch
        {
            StatusText = "Connection dropped while loading your points history.";
        }
        finally
        {
            IsLoading = false;
        }
    }
}
