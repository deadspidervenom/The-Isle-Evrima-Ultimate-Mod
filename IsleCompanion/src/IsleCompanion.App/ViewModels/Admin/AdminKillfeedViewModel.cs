using System.Collections.Generic;
using System.Collections.ObjectModel;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// Admin griefer lookup. Reads the server-wide kill log
/// (ADMIN_QUERY_KILLFEED -> mod_killfeed.cpp's QueryDeaths over
/// reports\killfeed.ndjson).
///
/// This is deliberately NOT the same data source as the player-facing Dead
/// Dinos panel. That panel answers "how did MY dino die" out of the
/// player's own dead_dinos\ folder, which is per-victim and therefore
/// structurally incapable of answering the question this panel exists for:
/// "what has this steam id been doing to OTHER people". Only a
/// killer-indexed log can answer that, which is why one exists.
///
/// No search-by-name: the log stores steam ids as the identity and player
/// names only as labels, so filtering by name would silently miss anyone
/// who had renamed. An admin who has a name and not an id can find the id
/// in Player Management and paste it here.
///
/// Loads on first activation rather than on connect — this reads a
/// whole-file scan server-side, and firing it for every admin session
/// regardless of whether anyone opens the panel would be work nobody asked
/// for.
/// </summary>
public sealed partial class AdminKillfeedViewModel : PanelViewModelBase
{
    public override string Title => "Kill Feed";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "KillFeed" };
    public override string IconKey => "SkullOutline";
    public override bool AdminOnly => true;

    private readonly ConnectionService _connection;
    private bool _loadedOnce;

    public ObservableCollection<KillfeedEntry> Entries { get; } = new();

    /// <summary>Blank means "the whole server" — see the class remarks on why this is a steam id and not a name.</summary>
    [ObservableProperty] private string _steamIdFilter = string.Empty;

    /// <summary>Index into <see cref="RoleOptions"/>. Killer-first because that is the griefer question.</summary>
    [ObservableProperty] private int _selectedRoleIndex;

    /// <summary>Display order must match the wire values in <see cref="RoleWireValues"/>.</summary>
    public string[] RoleOptions { get; } =
    {
        "As killer",
        "As victim",
        "Either side",
    };

    private static readonly string[] RoleWireValues = { "killer", "victim", "any" };

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private string? _statusText;

    /// <summary>
    /// When the currently-displayed rows were fetched. Shown in the header
    /// because this panel does NOT live-update: the kill log is appended to
    /// server-side and nothing pushes that to open clients, so a view left
    /// open during a busy evening silently goes stale. A timestamp makes
    /// that visible instead of leaving an admin to assume the quiet list
    /// means a quiet server.
    /// </summary>
    [ObservableProperty] private DateTime? _lastUpdated;

    public bool HasLastUpdated => LastUpdated.HasValue;
    public string LastUpdatedLabel => LastUpdated is { } t
        ? $"Updated {t:HH:mm:ss}"
        : string.Empty;

    partial void OnLastUpdatedChanged(DateTime? value)
    {
        OnPropertyChanged(nameof(HasLastUpdated));
        OnPropertyChanged(nameof(LastUpdatedLabel));
    }
    public bool HasStatus => !string.IsNullOrEmpty(StatusText);
    partial void OnStatusTextChanged(string? value) => OnPropertyChanged(nameof(HasStatus));

    public AdminKillfeedViewModel(ConnectionService connection)
    {
        _connection = connection;
    }

    /// <summary>
    /// Called by the view when the panel becomes visible. Idempotent —
    /// only the first activation triggers a load, after that the admin
    /// refreshes explicitly. Re-querying on every tab switch would re-run a
    /// full-file scan on the server for no new information.
    /// </summary>
    public void EnsureLoaded()
    {
        if (_loadedOnce) return;
        _loadedOnce = true;
        _ = RefreshAsync();
    }

    [RelayCommand]
    private async Task RefreshAsync()
    {
        IsLoading = true;
        StatusText = null;
        try
        {
            string role = RoleWireValues[
                SelectedRoleIndex >= 0 && SelectedRoleIndex < RoleWireValues.Length ? SelectedRoleIndex : 2];

            var resp = await _connection.AdminQueryKillfeedAsync(SteamIdFilter.Trim(), role);
            if (!resp.Ok || resp.Data is null)
            {
                StatusText = resp.Error switch
                {
                    "NOT_ADMIN" => "Server does not currently consider this session an admin.",
                    "DISABLED" => "The kill feed is turned off on this server ([killfeed] enabled=false in companion.ini).",
                    _ => "Could not load the kill feed.",
                };
                return;
            }

            Entries.Clear();
            var arr = resp.Data["kills"]?.AsArray();
            if (arr is not null)
            {
                foreach (var node in arr)
                {
                    if (node is System.Text.Json.Nodes.JsonObject obj)
                        Entries.Add(KillfeedEntry.FromJson(obj));
                }
            }

            LastUpdated = DateTime.Now;

            if (Entries.Count == 0)
            {
                // Distinguished on purpose: "this player has no record" and
                // "nothing has been logged at all yet" look identical in an
                // empty table but mean very different things to an admin
                // deciding whether the feature is even working.
                StatusText = string.IsNullOrWhiteSpace(SteamIdFilter)
                    ? "No deaths logged yet. If the server has been up a while and players have died, "
                      + "check the server log for a [KillFeed] line — the ApplyDamage hook may not have resolved."
                    : "No deaths logged for that steam id on the selected side.";
            }
        }
        catch
        {
            StatusText = "Connection dropped while loading the kill feed.";
        }
        finally
        {
            IsLoading = false;
        }
    }

    /// <summary>Clears the filter back to the whole-server view and re-queries.</summary>
    [RelayCommand]
    private async Task ClearFilterAsync()
    {
        SteamIdFilter = string.Empty;
        await RefreshAsync();
    }
}
