using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// One creator with a configured skin — view-only wrapper around
/// AffiliateInfo that precomputes the 10-swatch preview grid (see
/// AffiliateInfo.Colors' own comment on why that conversion happens here,
/// not on the Model). No commands, no buttons — this page never lets a
/// player act on a row, only see it.
/// </summary>
public sealed class ContentCreatorSkinRowViewModel
{
    public AffiliateInfo Info { get; }
    public System.Collections.Generic.List<SkinSwatch> Swatches { get; }

    /// <summary>Optional picture of this creator's skin, shown in addition to the swatches.</summary>
    public SkinScreenshotHolder Screenshot { get; }

    /// <summary>The preset's real display name, resolved server-side. Rows only reach this panel when it resolved, so this is never blank here.</summary>
    public string SkinName => Info.SkinLabel;

    public ContentCreatorSkinRowViewModel(AffiliateInfo info)
    {
        Info = info;
        Swatches = SkinFieldCatalog.SwatchesFrom(info.Colors, info.Animation);   // moving swatches for an animated creator skin
        Screenshot = new SkinScreenshotHolder(info.Screenshot);
    }
}

/// <summary>
/// Reached from the sidebar or the Point Shop's "Content Creator Skins"
/// card (PointShopViewModel's OpenContentCreatorSkinsRequested). Same
/// visual layout as SkinShopViewModel/SkinsView — see those classes' own
/// doc comments — but view-only (no buttons, no click-through) and
/// genuinely backed by real data: every affiliate's `Content_Creator_Skin`
/// name + colors, and this player's own unlock status, are already
/// tracked server-side (LIST_AFFILIATES' `skin`/`colors` fields,
/// GET_MY_CREATOR_STATS' `skinUnlocked`).
///
/// Shows a full 10-swatch preview per creator (it used to be just
/// a Locked/Unlocked badge with no colors at all) whether or not the
/// player has unlocked it, same "browse before you've earned/bought it"
/// posture the Skin Shop's presets already have — the unlock gate is
/// about being allowed to actually USE the skin (via APPLY_SKIN's
/// affiliate-skin path, whenever that gets built — still not wired to any
/// command), not about being
/// allowed to LOOK at it.
/// </summary>
public sealed partial class ContentCreatorSkinsViewModel : PanelViewModelBase
{
    public override string Title => "Content Creator Skins";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "ContentCreators" };
    public override string IconKey => "TshirtCrew";

    private readonly ConnectionService _connection;

    /// <summary>What the view renders — the DISPLAYED rows, after search and the creator-type filter.</summary>
    public ObservableCollection<ContentCreatorSkinRowViewModel> Skins { get; } = new();

    /// <summary>Every skin-bearing creator the server sent, unfiltered. ApplyFilter rebuilds Skins from this, so filtering never costs a round trip.</summary>
    private readonly List<ContentCreatorSkinRowViewModel> _allSkins = new();

    /// <summary>Matched against the creator's name AND the skin's name — a player usually remembers one or the other, rarely both.</summary>
    [ObservableProperty] private string _searchText = string.Empty;

    /// <summary>Index into <see cref="TypeOptions"/>. 0 is always "All types".</summary>
    [ObservableProperty] private int _typeIndex;

    /// <summary>
    /// "All types" followed by every status actually present in the data,
    /// built at refresh time rather than hardcoded.
    ///
    /// The server's own comment (mod_companion_affiliates.h) lists
    /// dev|affiliate|ex_affiliate|featured_streamer, but that is a comment,
    /// not an enum — Affiliate_Status is a free-text INI field an operator
    /// writes by hand. A hardcoded list would silently drop any status
    /// somebody invents, and would show empty filter entries for statuses
    /// this server doesn't use. Deriving it from the roster does neither.
    /// </summary>
    public ObservableCollection<string> TypeOptions { get; } = new() { AllTypesLabel };

    private const string AllTypesLabel = "All types";

    /// <summary>Raw status strings parallel to <see cref="TypeOptions"/>; index 0 is unused (the "all" entry).</summary>
    private readonly List<string> _typeWireValues = new() { string.Empty };

    partial void OnSearchTextChanged(string value) => ApplyFilter();
    partial void OnTypeIndexChanged(int value) => ApplyFilter();

    public bool IsFiltered => !string.IsNullOrWhiteSpace(SearchText) || TypeIndex != 0;

    public string FilterSummary => _allSkins.Count == Skins.Count
        ? $"{Skins.Count} creator{(Skins.Count == 1 ? "" : "s")}"
        : $"{Skins.Count} of {_allSkins.Count} creators";

    /// <summary>Creators exist, but the current search/filter excluded all of them. Distinct from HasNoSkins — see SkinShopViewModel for why those two are kept apart.</summary>
    public bool HasNoMatches => !IsLoading && !HasError && _allSkins.Count > 0 && Skins.Count == 0;

    /// <summary>
    /// "ex_affiliate" -> "Ex-affiliate", "featured_streamer" -> "Featured
    /// streamer". Presentation only — the raw value is what gets compared,
    /// so a status this doesn't recognise still filters correctly, it just
    /// shows up with its underscores turned into spaces.
    /// </summary>
    private static string PrettyStatus(string raw)
    {
        if (string.IsNullOrWhiteSpace(raw)) return "(none)";
        var spaced = raw.Replace('_', ' ').Trim();
        if (spaced.Length == 0) return "(none)";
        // "ex affiliate" reads better hyphenated; everything else is fine spaced.
        if (spaced.StartsWith("ex ", StringComparison.OrdinalIgnoreCase))
            spaced = "ex-" + spaced.Substring(3);
        return char.ToUpperInvariant(spaced[0]) + spaced.Substring(1);
    }

    /// <summary>
    /// Rebuilds TypeOptions from whatever statuses the roster actually
    /// contains, preserving the player's current selection by its RAW
    /// value rather than by index — a refresh that adds or removes a
    /// status would otherwise silently move the selection to a different
    /// filter under them.
    /// </summary>
    private void RebuildTypeOptions()
    {
        var previous = (TypeIndex > 0 && TypeIndex < _typeWireValues.Count)
            ? _typeWireValues[TypeIndex]
            : string.Empty;

        TypeOptions.Clear();
        _typeWireValues.Clear();
        TypeOptions.Add(AllTypesLabel);
        _typeWireValues.Add(string.Empty);

        foreach (var status in _allSkins
            .Select(r => r.Info.Status ?? string.Empty)
            .Where(st => !string.IsNullOrWhiteSpace(st))
            .Distinct(StringComparer.OrdinalIgnoreCase)
            .OrderBy(st => st, StringComparer.OrdinalIgnoreCase))
        {
            TypeOptions.Add(PrettyStatus(status));
            _typeWireValues.Add(status);
        }

        var restored = _typeWireValues.FindIndex(v =>
            string.Equals(v, previous, StringComparison.OrdinalIgnoreCase));
        TypeIndex = restored > 0 ? restored : 0;
    }

    private void ApplyFilter()
    {
        var needle = SearchText?.Trim() ?? string.Empty;
        var wanted = (TypeIndex > 0 && TypeIndex < _typeWireValues.Count)
            ? _typeWireValues[TypeIndex]
            : string.Empty;

        IEnumerable<ContentCreatorSkinRowViewModel> q = _allSkins;

        if (wanted.Length > 0)
            q = q.Where(r => string.Equals(r.Info.Status, wanted, StringComparison.OrdinalIgnoreCase));

        if (needle.Length > 0)
        {
            // Matches the resolved DISPLAY name as well as the raw ini
            // value: the display name is what the row actually shows and
            // therefore what someone will type, but the raw value is still
            // worth matching for an admin who knows the file.
            q = q.Where(r =>
                (r.Info.Name?.Contains(needle, StringComparison.OrdinalIgnoreCase) ?? false) ||
                (r.Info.SkinDisplayName?.Contains(needle, StringComparison.OrdinalIgnoreCase) ?? false) ||
                (r.Info.Skin?.Contains(needle, StringComparison.OrdinalIgnoreCase) ?? false));
        }

        Skins.Clear();
        foreach (var r in q) Skins.Add(r);

        OnPropertyChanged(nameof(HasNoSkins));
        OnPropertyChanged(nameof(HasNoMatches));
        OnPropertyChanged(nameof(IsFiltered));
        OnPropertyChanged(nameof(FilterSummary));
    }

    [RelayCommand]
    private void ClearFilters()
    {
        SearchText = string.Empty;
        TypeIndex = 0;
    }

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private string? _errorText;

    public bool HasError => !string.IsNullOrEmpty(ErrorText);
    public bool HasNoSkins => !IsLoading && !HasError && _allSkins.Count == 0;

    /// <summary>Raised when the Back button is pressed — MainWindowViewModel wires this to return to the Point Shop, the only page this one is ever reached from.</summary>
    public event System.Action? BackRequested;

    [RelayCommand]
    private void Back() => BackRequested?.Invoke();

    partial void OnErrorTextChanged(string? value)
    {
        OnPropertyChanged(nameof(HasError));
        OnPropertyChanged(nameof(HasNoMatches));
    }
    partial void OnIsLoadingChanged(bool value)
    {
        OnPropertyChanged(nameof(HasNoSkins));
        OnPropertyChanged(nameof(HasNoMatches));
    }

    public ContentCreatorSkinsViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;

        // Re-fetch when the server says the skin catalog changed.
        // Retiring a preset (or deleting an affiliate with "keep skin",
        // which mints a legacy one) reloads the registry server-side, but
        // an already-open panel kept showing the old catalog until its
        // client reconnected.
        _connection.Pushed += OnSkinCatalogPushed;
    }

    /// <summary>
    /// SKIN_CATALOG_CHANGED carries no catalog data — each panel
    /// asks its own question, because the answer genuinely differs per
    /// player (retired presets are only listed to those who own them).
    /// </summary>
    private void OnSkinCatalogPushed(CompanionPush push)
    {
        if (!string.Equals(push.Push, "SKIN_CATALOG_CHANGED", StringComparison.Ordinal)) return;

        // Fires off the connection's receive thread, and RefreshAsync
        // touches bound collections.
        Dispatcher.UIThread.Post(() => { _ = RefreshAsync(); });
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state != ConnectionState.Authenticated) return;

        // Same off-thread hazard as SkinsViewModel's own OnConnectionStateChanged
        // — see that class's doc comment for the confirmed root cause
        // (ConnectionService.StateChanged fires from its background
        // connection-loop thread). This page now creates Brush objects
        // (swatch previews) reactively too, same crash
        // risk SkinsViewModel/SkinShopViewModel already document — fixed
        // here for the same reason, not just the ObservableCollection
        // mutation concern this comment used to cite alone.
        Dispatcher.UIThread.Post(() => _ = RefreshAsync());
    }

    /// <summary>
    /// Same two-call shape as ContentCreatorsViewModel.RefreshAsync —
    /// LIST_AFFILIATES for the roster (here, filtered to skin-bearing
    /// entries only), then GET_MY_CREATOR_STATS merged in for this
    /// player's own SkinUnlocked per row. No semaphore/overlap-guard like
    /// that method has: this page has no interactive state (no open
    /// viewer, no filters) that a racing second call could corrupt —
    /// worst case here is one redundant fetch, not a corrupted list.
    /// </summary>
    [RelayCommand]
    private async Task RefreshAsync()
    {
        IsLoading = true;
        ErrorText = null;
        try
        {
            var resp = await _connection.ListAffiliatesAsync();
            if (!resp.Ok || resp.Data is null)
            {
                ErrorText = "Could not load content creator skins.";
                return;
            }

            var arr = resp.Data["affiliates"]?.AsArray();
            var fetched = new List<AffiliateInfo>();
            if (arr is not null)
            {
                foreach (var node in arr)
                {
                    if (node is not System.Text.Json.Nodes.JsonObject obj) continue;
                    var info = AffiliateInfo.FromJson(obj);
                    // Resolution, not merely "the field isn't
                    // blank". Three of the seeded affiliate files carry
                    // the placeholder "example_id", which names no preset
                    // that has ever existed — those rows used to appear
                    // here with an empty swatch grid and a skin name
                    // pointing at nothing.
                    // Colours, not preset resolution. Gating on
                    // SkinResolved emptied this page: the tile renders the
                    // affiliate's own palette, which has nothing to do with
                    // whether their skin NAME matches a Point Shop preset.
                    if (info.SkinHasColors) fetched.Add(info);
                }
            }

            _allSkins.Clear();
            foreach (var info in fetched) _allSkins.Add(new ContentCreatorSkinRowViewModel(info));

            // Order matters: the type list has to reflect the new roster
            // before the filter runs against it, or a selection restored
            // from the previous roster would be compared against a stale
            // wire-value table.
            RebuildTypeOptions();
            ApplyFilter();

            _ = MergeMyUnlocksAsync();
        }
        catch
        {
            ErrorText = "Connection dropped while loading content creator skins.";
        }
        finally
        {
            IsLoading = false;
        }
    }

    /// <summary>
    /// Same fire-and-forget, sparse-response, silent-on-failure posture as
    /// ContentCreatorsViewModel.MergeMyStatsAsync — the list itself already
    /// rendered successfully before this resolves; a failure here just
    /// means every row stays at its default "not unlocked" until the next
    /// refresh, not a page-level error. Only mutates AffiliateInfo.SkinUnlocked
    /// (an [ObservableProperty] on an already-constructed, already-bound
    /// object), not the Skins collection itself, so this doesn't need the
    /// same Dispatcher wrapping RefreshAsync does — no Brush creation, no
    /// collection mutation, just a plain bool flip on an existing row,
    /// same already-accepted posture AccountInfoViewModel's own OnPushed has.
    /// </summary>
    private async Task MergeMyUnlocksAsync()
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

                var match = Skins.FirstOrDefault(row =>
                    string.Equals(row.Info.FileName, creatorId, StringComparison.OrdinalIgnoreCase) ||
                    string.Equals(row.Info.Name, creatorId, StringComparison.OrdinalIgnoreCase));
                if (match is null) continue;

                match.Info.SkinUnlocked = obj["skinUnlocked"]?.GetValue<bool>() ?? false;
            }
        }
        catch
        {
            // Deliberately swallowed — see method summary.
        }
    }
}
