using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;
using IsleCompanion.App.Utils;
using IsleCompanion.App.ViewModels.Shared;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// Shows the player's own account summary ('s Account Information
/// panel spec) plus link/connection status. Reflects the three credential
/// lifecycle states from:
///   - "waiting to link": HasLinkedOnce == false (no SteamId64 resolved yet)
///   - "linked": HasLinkedOnce == true and last AUTH succeeded
///   - "rejected": last AUTH attempt returned ok=false
///
/// Deliberately does NOT surface machine hash / mumble hash / hash-source
/// anywhere in this panel — those are server-internal credential-matching
/// details, not player-facing account information. Section 9's own field
/// list (points balance, last-played dino, last login, playtime, link
/// status) never mentioned them; a prior revision of this panel exposed
/// them anyway, which is what this fixes.
/// </summary>
public sealed partial class AccountInfoViewModel : PanelViewModelBase
{
    public override string Title => "Account Info";
    public override string IconKey => "AccountCircle";

    private readonly ConnectionService _connection;
    private readonly CredentialService _credentials;
    private readonly OAuthSessionService _oauthSession;

    // [New] — "Chat Logins" section (see AccountInfoView.axaml). Single
    // place a player can see Twitch/Google login state and log in/out,
    // rather than only discovering it via a per-viewer prompt — see
    // OAuthSessionService's own doc comment for why this exists and
    // ContentCreatorViewerViewModel for the other consumer of the same
    // shared state.
    [ObservableProperty] private bool _isTwitchLoggedIn;
    [ObservableProperty] private string _twitchLoginStatusText = "Checking…";
    [ObservableProperty] private bool _isGoogleLoggedIn;
    [ObservableProperty] private string _googleLoginStatusText = "Checking…";

    // [Group VC join/leave — 2026-09] Lets the player opt into their
    // current game group's own Mumble channel without needing to find it
    // manually — the plugin's ChannelRouter reads this preference off the
    // same STATE line it already polls (see mod_group_channel_prefs.h,
    // server side). Session-only, same as that server-side copy: NOT
    // persisted here either, resets to false on every disconnect/reconnect
    // (see OnConnectionStateChanged below) rather than trying to restore
    // it — a fresh session should start "not asked" either way, since the
    // server's own copy already reset too. The server treats
    // JOIN/LEAVE_GROUP_CHANNEL as a harmless no-op when the player isn't
    // currently in a game group at all, so this button doesn't need to
    // know or check that client-side.
    [ObservableProperty] private bool _isInGroupChannel;
    [ObservableProperty] private bool _isTogglingGroupChannel;

    // Drives the periodic points poll below — started on Authenticated,
    // cancelled on any non-authenticated state change. A fresh
    // CancellationTokenSource per authenticated session (rather than one
    // long-lived token) keeps a reconnect from ever leaving two poll loops
    // running concurrently.
    private CancellationTokenSource? _pointsPollCts;
    private bool _oauthSessionInitialized;

    // How often to silently re-fetch GET_ACCOUNT_INFO while connected, as a
    // safety net for a POINTS_UPDATE push that gets dropped during a brief
    // reconnect window — see OnPushed's own remarks for why push, not this
    // poll, is the primary update path. Deliberately NOT tied to
    // companion.ini's playtime_accrual_tick_sec; this doesn't need to
    // track the server's own grant cadence.
    private static readonly TimeSpan PointsPollInterval = TimeSpan.FromSeconds(30);

    [ObservableProperty] private string _steamId64 = string.Empty;
    [ObservableProperty] private bool _isAdmin;
    // set from GET_ACCOUNT_INFO's periodic poll (RefreshPointsAsync
    // below), NOT the one-shot GET_SESSION_INFO call IsAdmin above is set
    // from — deliberately, so an admin adding/removing this player as an
    // affiliate mid-session updates the self-service panel's visibility
    // without needing a reconnect, same reasoning as isContentCreator's
    // own server-side re-check every call (see handleGetAccountInfo).
    [ObservableProperty] private bool _isContentCreator;
    [ObservableProperty] private string _statusText = "Waiting to link…";
    [ObservableProperty] private bool _isRejected;
    [ObservableProperty] private bool _hasLinkedOnce;

    // Steam display name, sent by the server (sourced from PresenceRegistry
    // — see mod_companion_server.cpp's handleGetSessionInfo) rather than
    // anything Steam-API-derived client-side, since the game server is the
    // only thing that actually knows it. Empty until the first successful
    // GET_SESSION_INFO response; LinkedLabel below falls back to the raw
    // SteamID64 whenever this is empty (e.g. briefly after linking, or if
    // the player isn't currently game-side present for the server to read
    // it from).
    [ObservableProperty] private string _displayName = string.Empty;

    /// <summary>What "Linked as ..." should actually show — the Steam name
    /// when known, the numeric SteamID64 otherwise (which is also shown on
    /// its own row already, so this never loses information either way).</summary>
    private string LinkedLabel => string.IsNullOrWhiteSpace(DisplayName) ? SteamId64 : DisplayName;

    // points balance. 0 until the first successful GET_ACCOUNT_INFO
    // response of this session; not persisted client-side (the server's
    // player_data.json / points_ledger.ndjson are the only source of
    // truth — see mod_companion_points.h).
    [ObservableProperty] private long _points;

    // Cumulative connected playtime in seconds — the SAME counter the
    // point system's playtime grants are derived from server-side (see
    // mod_companion_points.h's PlaytimeCache), surfaced here purely for
    // display. PlaytimeDisplay below is the "converts up" human string
    // (minutes -> hours -> days -> years) — bind to that in the view, not
    // to this raw value.
    [ObservableProperty] private long _playtimeSeconds;

    public string PlaytimeDisplay => PlaytimeFormatter.Format(PlaytimeSeconds);

    partial void OnPlaytimeSecondsChanged(long value) => OnPropertyChanged(nameof(PlaytimeDisplay));

    // ── Active dino ──────────────────
    // The "simple" summary (species/growth/health) AND the full stat
    // breakdown (same groups the Dead Dinos detail page shows, PLUS a
    // Vitals group — see DinoDetailViewModel.FromSnapshot's includeVitals
    // parameter) are BOTH refreshed together on the same 30s poll cadence
    // as points/playtime (RefreshPointsAsync below) and shown statically in
    // the page's own blank area — NOT behind a "Details" button/popup
    // anymore. An earlier version used a click-to-open popup; the project owner
    // asked for this to just always be visible instead, scrolled with the
    // rest of the page.
    [ObservableProperty] private bool _hasActiveDino;
    [ObservableProperty] private string _activeDinoSpecies = string.Empty;
    [ObservableProperty] private double _activeDinoGrowth;
    [ObservableProperty] private double _activeDinoHealth;
    public string ActiveDinoSummary => HasActiveDino
        ? $"{ActiveDinoSpecies} — Growth {ActiveDinoGrowth * 100:0.#}%, Health {ActiveDinoHealth:0.#}"
        : "No dino currently alive.";

    [ObservableProperty] private DinoDetailViewModel? _activeDinoDetail;
    [ObservableProperty] private bool _isLoadingActiveDinoDetail;

    /// <summary>Computed rather than a XAML MultiBinding — same convention this project already uses elsewhere (see DeadDinosViewModel.FavoritesLabel's own comment).</summary>
    public bool ShowNoActiveDinoMessage => !IsLoadingActiveDinoDetail && !HasActiveDino;

    partial void OnHasActiveDinoChanged(bool value)
    {
        OnPropertyChanged(nameof(ActiveDinoSummary));
        OnPropertyChanged(nameof(ShowNoActiveDinoMessage));
    }
    partial void OnActiveDinoSpeciesChanged(string value) => OnPropertyChanged(nameof(ActiveDinoSummary));
    partial void OnActiveDinoGrowthChanged(double value) => OnPropertyChanged(nameof(ActiveDinoSummary));
    partial void OnActiveDinoHealthChanged(double value) => OnPropertyChanged(nameof(ActiveDinoSummary));
    partial void OnIsLoadingActiveDinoDetailChanged(bool value) => OnPropertyChanged(nameof(ShowNoActiveDinoMessage));

    public AccountInfoViewModel(ConnectionService connection, CredentialService credentials, OAuthSessionService oauthSession)
    {
        _connection = connection;
        _credentials = credentials;
        _oauthSession = oauthSession;

        _connection.StateChanged += OnConnectionStateChanged;
        _connection.Pushed += OnPushed;
        _connection.FeaturesChanged += OnFeaturesChanged;
        _oauthSession.Changed += OnOAuthSessionChanged;
        RefreshFromCredentialFile();
        RefreshOAuthDisplay(OAuthProvider.Twitch);
        RefreshOAuthDisplay(OAuthProvider.Google);
    }

    // As specified: this panel's
    // internals hide based on what's disabled server-side, section by
    // section, rather than the whole panel hiding as one unit (it
    // contains the core identity fields — steamId/displayName/isAdmin —
    // which have no feature gate at all and always show).
    private void OnFeaturesChanged()
    {
        OnPropertyChanged(nameof(IsChatLoginsSectionVisible));
        OnPropertyChanged(nameof(IsGroupChannelSectionVisible));
        OnPropertyChanged(nameof(IsPointsSectionVisible));
        OnPropertyChanged(nameof(IsActiveDinoSectionVisible));
    }

    private bool FeatureOn(string name) => !_connection.Features.TryGetValue(name, out var v) || v; // fail open, same as PanelViewModelBase.ApplyFeatureState

    /// <summary>Twitch/Google chat-login section — part of ContentCreators (OAuth chat).</summary>
    public bool IsChatLoginsSectionVisible => FeatureOn("ContentCreators");
    /// <summary>Group VC join/leave section — needs ChannelRouting.</summary>
    public bool IsGroupChannelSectionVisible => FeatureOn("ChannelRouting");
    /// <summary>Points balance/playtime section — needs Points.</summary>
    public bool IsPointsSectionVisible => FeatureOn("Points");
    /// <summary>Active-dino summary section — needs SnapshotCapture.</summary>
    public bool IsActiveDinoSectionVisible => FeatureOn("SnapshotCapture");

    private void OnOAuthSessionChanged(OAuthProvider provider) => RefreshOAuthDisplay(provider);

    private void RefreshOAuthDisplay(OAuthProvider provider)
    {
        bool loggedIn = _oauthSession.IsLoggedIn(provider);
        string? name = _oauthSession.DisplayName(provider);
        string statusText = loggedIn
            ? "Logged in" + (string.IsNullOrEmpty(name) ? "." : $" as {name}.")
            : "Logged out.";

        if (provider == OAuthProvider.Twitch)
        {
            IsTwitchLoggedIn = loggedIn;
            TwitchLoginStatusText = statusText;
        }
        else
        {
            IsGoogleLoggedIn = loggedIn;
            GoogleLoginStatusText = statusText;
        }
    }

    /// <summary>Opens the system browser for an interactive Twitch login — see OAuthSessionService.LoginAsync.</summary>
    [RelayCommand]
    private async Task LoginTwitchAsync()
    {
        TwitchLoginStatusText = "Opening your browser…";
        var result = await _oauthSession.LoginAsync(OAuthProvider.Twitch, CancellationToken.None);
        if (!result.Success) TwitchLoginStatusText = $"Sign-in failed: {result.ErrorMessage}";
        // Success case: OnOAuthSessionChanged already updated the display.
    }

    [RelayCommand]
    private void LogoutTwitch() => _oauthSession.Logout(OAuthProvider.Twitch);

    /// <summary>Opens the system browser for an interactive Google login — see OAuthSessionService.LoginAsync.</summary>
    [RelayCommand]
    private async Task LoginGoogleAsync()
    {
        GoogleLoginStatusText = "Opening your browser…";
        var result = await _oauthSession.LoginAsync(OAuthProvider.Google, CancellationToken.None);
        if (!result.Success) GoogleLoginStatusText = $"Sign-in failed: {result.ErrorMessage}";
        // Success case: OnOAuthSessionChanged already updated the display.
    }

    [RelayCommand]
    private void LogoutGoogle() => _oauthSession.Logout(OAuthProvider.Google);

    /// <summary>Asks the server to route this player into their current group's Mumble channel — see mod_group_channel_prefs.h. Harmless no-op server-side if not currently grouped.</summary>
    [RelayCommand]
    private async Task JoinGroupChannelAsync()
    {
        IsTogglingGroupChannel = true;
        try
        {
            var resp = await _connection.JoinGroupChannelAsync();
            if (resp.Ok) IsInGroupChannel = true;
        }
        catch
        {
            // Connection dropped mid-request — same as every other command here.
        }
        finally
        {
            IsTogglingGroupChannel = false;
        }
    }

    /// <summary>Reverses JoinGroupChannelAsync — the plugin routes back to the plain alive channel next evaluation.</summary>
    [RelayCommand]
    private async Task LeaveGroupChannelAsync()
    {
        IsTogglingGroupChannel = true;
        try
        {
            var resp = await _connection.LeaveGroupChannelAsync();
            if (resp.Ok) IsInGroupChannel = false;
        }
        catch
        {
            // Same as above.
        }
        finally
        {
            IsTogglingGroupChannel = false;
        }
    }

    /// <summary>
    /// Live points/playtime updates. POINTS_UPDATE fires on a grant
    /// (see mod_companion_points.cpp's BuildPointsUpdatePush);
    /// PLAYTIME_UPDATE fires every accrual tick a player's playtime
    /// actually advanced, independent of whether a grant also happened
    /// that tick (BuildPlaytimeUpdatePush) — added specifically so the
    /// playtime number doesn't sit stale between grants or wait on
    /// PointsPollLoopAsync's 30s cadence. Push is the PRIMARY way both
    /// numbers stay current; the poll loop below exists only as a safety
    /// net for a push that arrives during a brief reconnect window and
    /// gets dropped.
    /// </summary>
    private void OnPushed(CompanionPush push)
    {
        switch (push.Push)
        {
            case "POINTS_UPDATE":
                var newBalance = push.Raw["points"]?.GetValue<long>();
                if (newBalance is not null) Points = newBalance.Value;
                break;

            case "PLAYTIME_UPDATE":
                var newPlaytime = push.Raw["playtimeSec"]?.GetValue<long>();
                if (newPlaytime is not null) PlaytimeSeconds = newPlaytime.Value;
                break;
        }
    }

    private void RefreshFromCredentialFile()
    {
        var c = _credentials.Current;
        SteamId64 = c.SteamId64;
        HasLinkedOnce = c.HasLinkedOnce;

        StatusText = HasLinkedOnce
            ? $"Linked as {LinkedLabel}"
            : "Waiting to link — join the game server once to establish identity.";
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        switch (state)
        {
            case ConnectionState.Authenticated:
                IsRejected = false;
                _ = RefreshFromServerAsync();
                _ = RefreshPointsAsync();
                StartPointsPolling();
                break;
            case ConnectionState.AuthRejected:
                IsRejected = true;
                StatusText = "Authentication rejected by server.";
                StopPointsPolling();
                break;
            case ConnectionState.Disconnected:
            case ConnectionState.Reconnecting:
                StatusText = HasLinkedOnce
                    ? $"Linked as {LinkedLabel} (offline)"
                    : "Waiting to link — not connected.";
                StopPointsPolling();

                // Clear the two session-status flags on the way
                // down. This is what makes them come back on the way up.
                //
                // MainWindowViewModel zeroes its OWN IsAdminSession /
                // IsCreatorSession here, but it derives them from THESE
                // properties via PropertyChanged. Leaving these at true
                // while the flags they drive went false meant the
                // reconnect's GET_ACCOUNT_INFO assigned the same true back
                // — no change, so no PropertyChanged, so the flag never
                // recovered and the panel stayed hidden until the app was
                // restarted.
                //
                // Admin escaped this only because AUTH's own response sets
                // IsAdminSession directly as a fast path. There is no such
                // path for creator status (AUTH never carried it), which is
                // exactly why Creator Self-Service was the panel that went
                // missing. Both are reset here so neither depends on that
                // asymmetry.
                IsAdmin = false;
                IsContentCreator = false;
                // [Group VC join/leave] Same reasoning — the server's own
                // copy of this preference is already gone (cleared on
                // disconnect, see mod_main.cpp's evict callback), so a
                // reconnect should start from "not asked" here too rather
                // than showing a Leave button for a state that no longer
                // exists server-side.
                IsInGroupChannel = false;
                break;
        }
    }

    private void StartPointsPolling()
    {
        StopPointsPolling(); // guard against a reconnect racing a still-running prior loop
        var cts = new CancellationTokenSource();
        _pointsPollCts = cts;
        _ = PointsPollLoopAsync(cts.Token);
    }

    private void StopPointsPolling()
    {
        _pointsPollCts?.Cancel();
        _pointsPollCts = null;
    }

    private async Task PointsPollLoopAsync(CancellationToken ct)
    {
        try
        {
            while (!ct.IsCancellationRequested)
            {
                await Task.Delay(PointsPollInterval, ct).ConfigureAwait(false);
                await RefreshPointsAsync().ConfigureAwait(false);
            }
        }
        catch (OperationCanceledException)
        {
            // normal — StopPointsPolling() was called (disconnect/reconnect/reject)
        }
    }

    [RelayCommand]
    private async Task RefreshFromServerAsync()
    {
        try
        {
            var resp = await _connection.GetSessionInfoAsync();
            if (!resp.Ok || resp.Data is null) return;

            var steamId = resp.Data["steamId"]?.GetValue<string>() ?? SteamId64;
            var isAdmin = resp.Data["isAdmin"]?.GetValue<bool>() ?? false;
            var name = resp.Data["displayName"]?.GetValue<string>() ?? string.Empty;
            var hashSourceStr = resp.Data["hashSource"]?.GetValue<string>() ?? "machine";
            var hashSource = hashSourceStr.Equals("mumble", StringComparison.OrdinalIgnoreCase)
                ? HashSource.Mumble
                : HashSource.Machine;

            IsAdmin = isAdmin;
            SteamId64 = steamId;
            // Only overwrite with a non-empty name — an empty response
            // (player not currently game-side present, per the server's own
            // handleGetSessionInfo comment) should keep whatever name we
            // last had rather than reverting the display to the raw
            // SteamID64 every time presence briefly drops.
            if (!string.IsNullOrWhiteSpace(name)) DisplayName = name;
            HasLinkedOnce = !string.IsNullOrWhiteSpace(steamId);
            StatusText = $"Linked as {LinkedLabel}";

            // Persisted for the AUTH handshake's own use (which hash to send
            // next time) — deliberately never surfaced in this panel's UI.
            _credentials.UpdateFromServer(steamId, mumbleHash: null, hashSource);

            // [New] — this is the EARLIEST point TwitchClientId/
            // GoogleClientId/etc. are actually known (they arrive in this
            // same GET_SESSION_INFO response — see ConnectionService's own
            // doc comment), so it's also the earliest point a saved
            // Twitch/Google session could possibly be restored. Guarded to
            // run only once per process — a reconnect/manual refresh
            // re-fetching the exact same still-current credentials has
            // nothing new to restore, and OAuthSessionService.Changed
            // already keeps this panel (and any open viewer) live after
            // that first restore regardless.
            if (!_oauthSessionInitialized)
            {
                _oauthSessionInitialized = true;
                _ = _oauthSession.InitializeAsync(CancellationToken.None);
            }
        }
        catch
        {
            // Connection dropped mid-request — StateChanged will already be
            // steering the UI back to a disconnected/reconnecting message.
        }

        // Points live behind a separate command (GET_ACCOUNT_INFO) —
        // see RefreshPointsAsync's own remarks for why. Folded in here too
        // so the single user-facing "Refresh from server" button actually
        // refreshes everything this panel shows, not just session info —
        // a prior revision left this call out, which meant the displayed
        // balance only ever reflected whatever it was at the moment of
        // authentication and never updated again from a manual refresh.
        await RefreshPointsAsync();
    }

    /// <summary>
    /// Separate command from RefreshFromServerAsync (GET_SESSION_INFO)
    /// since points/playtime live behind a different command
    /// (GET_ACCOUNT_INFO) that GET_SESSION_INFO was never extended to
    /// include — see mod_companion_server.h's own note on why the two
    /// commands stayed separate rather than folding this into
    /// GET_SESSION_INFO's payload. Both the auth-triggered refresh, the
    /// manual Refresh button (via RefreshFromServerAsync above), and the
    /// background PointsPollLoopAsync all call this — it's the single
    /// place that actually talks to GET_ACCOUNT_INFO. Named "Points" for
    /// historical reasons (it predates PlaytimeSeconds); it refreshes both.
    /// </summary>
    [RelayCommand]
    private async Task RefreshPointsAsync()
    {
        try
        {
            var resp = await _connection.GetAccountInfoAsync();
            if (!resp.Ok || resp.Data is null) return;

            Points = resp.Data["points"]?.GetValue<long>() ?? Points;
            PlaytimeSeconds = resp.Data["playtimeSec"]?.GetValue<long>() ?? PlaytimeSeconds;
            IsContentCreator = resp.Data["isContentCreator"]?.GetValue<bool>() ?? IsContentCreator;
        }
        catch
        {
            // Same "connection dropped mid-request" reasoning as RefreshFromServerAsync.
        }

        await RefreshActiveDinoSummaryAsync();
    }

    /// <summary>
    /// Refreshes BOTH the "simple" always-visible summary AND the full
    /// stat-detail breakdown (with Vitals) in one round trip — merged into
    /// a single GET_MY_LIVE_DINO call since both are now shown
    /// unconditionally on every poll rather than the detail being a
    /// separate on-demand fetch behind a button. GET_MY_LIVE_DINO
    /// returning "NO_ACTIVE_DINO" is the normal/expected case for a player
    /// not currently spawned in, not something to surface as an error.
    /// </summary>
    private async Task RefreshActiveDinoSummaryAsync()
    {
        IsLoadingActiveDinoDetail = true;
        try
        {
            var resp = await _connection.GetMyLiveDinoDetailAsync();
            if (!resp.Ok || resp.Data?["snapshot"]?.AsObject() is not { } snapshot)
            {
                HasActiveDino = false;
                ActiveDinoDetail = null;
                return;
            }
            HasActiveDino = true;
            ActiveDinoSpecies = ExtractSpeciesForDisplay(snapshot["classPath"]?.GetValue<string>() ?? string.Empty);
            ActiveDinoGrowth = TryGetDouble(snapshot, "growth");
            ActiveDinoHealth = TryGetDouble(snapshot, "health");
            ActiveDinoDetail = DinoDetailViewModel.FromSnapshot(snapshot, ActiveDinoSpecies, includeVitals: true);
        }
        catch
        {
            HasActiveDino = false;
            ActiveDinoDetail = null;
        }
        finally
        {
            IsLoadingActiveDinoDetail = false;
        }
    }

    /// <summary>
    /// Best-effort species label from a raw UE class path
    /// (e.g. "/Game/Dinosaurs/Rex/BP_Rex.BP_Rex_C" -> "Rex") — good enough
    /// for a display label; NOT a substitute for the server's own
    /// ExtractSpeciesName (mod_dino_folders.cpp), which this client has no
    /// equivalent of. Falls back to the raw classPath if the expected
    /// "BP_&lt;Species&gt;[_C]" shape isn't found, rather than guessing wrong.
    /// </summary>
    private static string ExtractSpeciesForDisplay(string classPath)
    {
        if (string.IsNullOrEmpty(classPath)) return "Unknown";
        string tail = classPath.Contains('.') ? classPath[(classPath.LastIndexOf('.') + 1)..] : classPath;
        if (tail.EndsWith("_C", StringComparison.Ordinal)) tail = tail[..^2];
        if (tail.StartsWith("BP_", StringComparison.OrdinalIgnoreCase)) tail = tail[3..];
        return string.IsNullOrEmpty(tail) ? classPath : tail;
    }

    private static double TryGetDouble(System.Text.Json.Nodes.JsonObject obj, string key)
    {
        try { return obj[key]?.GetValue<double>() ?? 0; } catch { return 0; }
    }
}