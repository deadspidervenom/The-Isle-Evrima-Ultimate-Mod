using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// Affiliate directory backed by LIST_AFFILIATES, with an
/// embedded-webview drill-down for actually watching a creator.
/// The admin CRUD sub-panel and creator self-service sub-panel
/// are still deferred — UI-heavy pieces intentionally left for
/// later. for the current tracker
/// entry on what's left.
/// </summary>
public sealed partial class ContentCreatorsViewModel : PanelViewModelBase
{
    public override string Title => "Content Creators";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "ContentCreators" };
    public override string IconKey => "VideoAccount";

    private readonly ConnectionService _connection;
    private readonly OAuthSessionService _oauthSession;
    private readonly TwitchChatService _twitchChat;
    private readonly YoutubeChatService _youtubeChat;

    public ObservableCollection<AffiliateInfo> Affiliates { get; } = new();

    // Filter/search, new. FilteredAffiliates is what the view actually
    // binds/renders — Affiliates itself stays the raw, unfiltered fetch
    // result (also what filter options are computed from — see
    // RebuildFilterOptions — so the available OPTIONS always reflect the
    // full dataset, not whatever's currently filtered in/out).
    public ObservableCollection<AffiliateInfo> FilteredAffiliates { get; } = new();

    // Auto-populated from whatever's actually present in Affiliates (see
    // RebuildFilterOptions) — e.g. if the whole roster is only Twitch and
    // Kick, "Youtube" never appears as a Platform option at all. Same
    // logic for all three. AllFilterOption is always first in each list —
    // the "no filter on this dimension" choice — a ComboBox with a single
    // SelectedItem is exactly a "pick one option" control by construction,
    // so there's no separate "clear filter" affordance needed beyond just
    // picking that entry.
    public const string AllFilterOption = "All";
    public ObservableCollection<string> AvailablePlatforms { get; } = new();
    public ObservableCollection<string> AvailableContentTypes { get; } = new();
    public ObservableCollection<string> AvailableStatuses { get; } = new();

    [ObservableProperty] private string _selectedPlatformFilter = AllFilterOption;
    [ObservableProperty] private string _selectedContentTypeFilter = AllFilterOption;
    [ObservableProperty] private string _selectedStatusFilter = AllFilterOption;
    [ObservableProperty] private string _searchText = string.Empty;

    partial void OnSelectedPlatformFilterChanged(string value) => ApplyFilters();
    partial void OnSelectedContentTypeFilterChanged(string value) => ApplyFilters();
    partial void OnSelectedStatusFilterChanged(string value) => ApplyFilters();
    partial void OnSearchTextChanged(string value) => ApplyFilters();

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private string? _errorText;

    // Null = showing the list; non-null = showing that creator's embedded
    // viewer. Never more than one ContentCreatorViewerViewModel alive at a
    // time — opening a new one always closes (and heartbeat-stops) the
    // previous, see OpenCreator below.
    [ObservableProperty] private ContentCreatorViewerViewModel? _viewing;

    public bool HasError => !string.IsNullOrEmpty(ErrorText);

    partial void OnErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasError));

    public ContentCreatorsViewModel(ConnectionService connection, OAuthSessionService oauthSession, TwitchChatService twitchChat, YoutubeChatService youtubeChat)
    {
        _connection = connection;
        _oauthSession = oauthSession;
        _twitchChat = twitchChat;
        _youtubeChat = youtubeChat;
        _connection.StateChanged += OnConnectionStateChanged;
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state == ConnectionState.Authenticated)
            _ = RefreshAsync();

        // Losing the companion connection mid-watch means WATCH_HEARTBEAT
        // calls would just fail silently anyway (ContentCreatorViewerViewModel
        // already swallows that) — but closing the viewer here makes that
        // visible to the player instead of leaving them staring at a
        // stream that's quietly no longer earning anything.
        if (state is ConnectionState.Disconnected or ConnectionState.Reconnecting)
            CloseViewer();
    }

    [RelayCommand]
    private void OpenCreator(AffiliateInfo creator)
    {
        Viewing?.Close(); // stop the previous viewer's heartbeat loop before starting a new one
        Viewing = new ContentCreatorViewerViewModel(creator, _connection, _oauthSession, _twitchChat, _youtubeChat);
    }

    [RelayCommand]
    private void CloseViewer()
    {
        Viewing?.Close();
        Viewing = null;
    }

    // Massive duplication on server restart. RefreshAsync's own
    // Clear()-then-Add() wasn't safe against two overlapping calls: if
    // ConnectionService's Authenticated state fired more than once in quick
    // succession (exactly what a server restart's reconnect sequence can
    // do), both calls would each Clear() the list near-simultaneously, then
    // both independently Add() their own fetched results — the second
    // call's adds landing on top of the first's instead of replacing them,
    // since its own Clear() already happened before the first call
    // finished populating. A semaphore makes a second overlapping call
    // simply wait for the first to finish (then run its own full
    // Clear+Add normally) instead of interleaving with it.
    private readonly SemaphoreSlim _refreshGate = new(1, 1);

    [RelayCommand]
    private async Task RefreshAsync()
    {
        await _refreshGate.WaitAsync();
        try
        {
            IsLoading = true;
            ErrorText = null;
            try
            {
                var resp = await _connection.ListAffiliatesAsync();
                if (!resp.Ok || resp.Data is null)
                {
                    ErrorText = "Could not load content creators.";
                    return;
                }

                var arr = resp.Data["affiliates"]?.AsArray();

                // Built into a local list first and swapped in one shot
                // rather than Clear()-then-Add() in place — belt-and-
                // suspenders alongside the semaphore above: even a caller
                // that somehow bypassed the gate can't leave the visible
                // list in a half-cleared, half-repopulated state mid-fetch.
                var fetched = new List<AffiliateInfo>();
                if (arr is not null)
                {
                    foreach (var node in arr)
                    {
                        if (node is System.Text.Json.Nodes.JsonObject obj)
                            fetched.Add(AffiliateInfo.FromJson(obj));
                    }
                }

                Affiliates.Clear();
                foreach (var affiliate in fetched)
                    Affiliates.Add(affiliate);

                RebuildFilterOptions();

                // per-row stats — fire-and-forget relative to the
                // directory itself rendering: the list is fully usable
                // (browsable, searchable, openable) before this resolves,
                // and each row's watch-time/points/skin-unlocked columns
                // just pop in whenever it does. Not inside the same
                // try/finally as the list fetch above — a failure here
                // shouldn't set ErrorText or blank the (already
                // successfully loaded) directory.
                _ = MergeMyStatsAsync();
            }
            catch
            {
                ErrorText = "Connection dropped while loading content creators.";
            }
            finally
            {
                IsLoading = false;
            }
        }
        finally
        {
            _refreshGate.Release();
        }
    }

    /// <summary>
    /// per-row stats — fetches this player's own watch-time/points/
    /// skin-unlocked numbers and merges them into whichever Affiliates
    /// rows match by FileName. Sparse response (see ConnectionService.
    /// GetMyCreatorStatsAsync's own remarks) — a creator with no matching
    /// entry simply keeps that row's default 0/false values, not treated
    /// as an error. Silent no-op on failure (connection drop, etc.) — the
    /// directory itself already rendered successfully before this was
    /// ever called; a stats-merge failure shouldn't surface its own error
    /// banner on top of an otherwise-working panel.
    /// </summary>
    private async Task MergeMyStatsAsync()
    {
        try
        {
            var resp = await _connection.GetMyCreatorStatsAsync();
            if (!resp.Ok || resp.Data is null) return;

            var arr = resp.Data["creators"]?.AsArray();
            if (arr is null) return;

            foreach (var node in arr)
            {
                if (node is not System.Text.Json.Nodes.JsonObject obj) continue;

                var creatorId = obj["creatorId"]?.GetValue<string>();
                if (string.IsNullOrEmpty(creatorId)) continue;

                // Matches either identifier — creatorId is now typically
                // the creator's Name (Content_Creator_Name), not
                // FileName, per a since-made decision (see
                // ContentCreatorViewerViewModel's own WATCH_HEARTBEAT call
                // site), but this stays tolerant of both so it keeps
                // matching any already-persisted FileName-keyed data too.
                var match = Affiliates.FirstOrDefault(a =>
                    string.Equals(a.FileName, creatorId, StringComparison.OrdinalIgnoreCase) ||
                    string.Equals(a.Name, creatorId, StringComparison.OrdinalIgnoreCase));
                if (match is null) continue; // stats for a creator no longer in the roster — ignore

                match.WatchHours = obj["watchHours"]?.GetValue<double>() ?? 0.0;
                match.PointsEarned = obj["pointsEarned"]?.GetValue<long>() ?? 0L;
                match.SkinUnlocked = obj["skinUnlocked"]?.GetValue<bool>() ?? false;
            }
        }
        catch
        {
            // See method summary — deliberately swallowed.
        }
    }

    /// <summary>
    /// Recomputes each filter dropdown's available options from the just-
    /// refreshed Affiliates, preserving the current selection if it's still
    /// a valid option afterward (e.g. still-present platform) — resets to
    /// AllFilterOption only if the previously-selected value no longer
    /// exists in the new data (the affiliate file changed, a platform's
    /// entries were all removed, etc.). Always ends by reapplying filters,
    /// since a changed dataset means FilteredAffiliates needs recomputing
    /// regardless of whether any selection actually changed.
    /// </summary>
    private void RebuildFilterOptions()
    {
        string prevPlatform = SelectedPlatformFilter;
        string prevContentType = SelectedContentTypeFilter;
        string prevStatus = SelectedStatusFilter;

        RebuildOptionList(AvailablePlatforms, Affiliates.Select(a => a.Platform));
        RebuildOptionList(AvailableContentTypes, Affiliates.Select(a => a.ContentType));
        RebuildOptionList(AvailableStatuses, Affiliates.Select(a => a.Status));

        // Assigning through the [ObservableProperty] setters (not the
        // backing fields) so a genuine change still notifies the ComboBox
        // — but each partial On...Changed handler above would otherwise
        // call ApplyFilters() redundantly up to 3 times in a row here;
        // suppressed via _suppressFilterReapply and one explicit
        // ApplyFilters() call at the end instead.
        _suppressFilterReapply = true;
        SelectedPlatformFilter = AvailablePlatforms.Contains(prevPlatform) ? prevPlatform : AllFilterOption;
        SelectedContentTypeFilter = AvailableContentTypes.Contains(prevContentType) ? prevContentType : AllFilterOption;
        SelectedStatusFilter = AvailableStatuses.Contains(prevStatus) ? prevStatus : AllFilterOption;
        _suppressFilterReapply = false;

        ApplyFilters();
    }

    private static void RebuildOptionList(ObservableCollection<string> target, IEnumerable<string> values)
    {
        target.Clear();
        target.Add(AllFilterOption);
        foreach (var v in values
                     .Where(v => !string.IsNullOrWhiteSpace(v))
                     .Distinct(StringComparer.OrdinalIgnoreCase)
                     .OrderBy(v => v, StringComparer.OrdinalIgnoreCase))
        {
            target.Add(v);
        }
    }

    private bool _suppressFilterReapply;

    /// <summary>
    /// Rebuilds FilteredAffiliates (what the view actually renders) from
    /// Affiliates using the three single-select dropdowns (each either
    /// AllFilterOption — no constraint on that dimension — or an exact
    /// match) plus the free-text search box (substring match against
    /// Name, case-insensitive). All four narrow the same result
    /// independently — an AND across whichever ones aren't at their "All"/
    /// empty default, not an OR.
    /// </summary>
    private void ApplyFilters()
    {
        if (_suppressFilterReapply) return;

        IEnumerable<AffiliateInfo> query = Affiliates;

        if (SelectedPlatformFilter != AllFilterOption)
            query = query.Where(a => string.Equals(a.Platform, SelectedPlatformFilter, StringComparison.OrdinalIgnoreCase));
        if (SelectedContentTypeFilter != AllFilterOption)
            query = query.Where(a => string.Equals(a.ContentType, SelectedContentTypeFilter, StringComparison.OrdinalIgnoreCase));
        if (SelectedStatusFilter != AllFilterOption)
            query = query.Where(a => string.Equals(a.Status, SelectedStatusFilter, StringComparison.OrdinalIgnoreCase));
        if (!string.IsNullOrWhiteSpace(SearchText))
            query = query.Where(a => a.Name.Contains(SearchText, StringComparison.OrdinalIgnoreCase));

        FilteredAffiliates.Clear();
        foreach (var affiliate in query)
            FilteredAffiliates.Add(affiliate);
    }
}
