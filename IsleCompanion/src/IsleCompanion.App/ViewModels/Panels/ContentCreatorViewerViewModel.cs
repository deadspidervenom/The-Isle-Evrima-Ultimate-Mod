using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;
using System.Diagnostics;
using System.Linq;
using System.Net;
using System.Text;
using System.Text.Json;

// OAuth login swap. AcceptLogin used to just Process.Start the
// creator's raw platform page and hope the user signed in there, with no
// way for this app to ever know whether that actually happened. It now
// drives a real OAuth Authorization Code + PKCE login (via
// OAuthLoginService) against Twitch or Google/YouTube directly, so the
// login prompt can report a genuine success/failure back to the user
// instead of firing-and-forgetting. See OAuthLoginService's own doc
// comment for the full reasoning (PKCE/no secret, loopback redirect, etc).

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// hosts the embedded webview for ONE content creator and
/// drives WATCH_HEARTBEAT while (and only while) the player genuinely
/// appears to be actively playing. Created fresh each time
/// ContentCreatorsViewModel opens a creator; disposed (Close()) the moment
/// the viewer panel is closed or a different creator is opened — there is
/// deliberately never more than one of these alive/heartbeating at once.
///
/// Real play-state, not "window focused". An earlier revision
/// required the APP WINDOW itself to be focused, on the theory that
/// "focused" was a reasonable proxy for "actively watching". That was
/// wrong on two counts: it blocked legitimate background-listening (a lot
/// of viewers want audio-only while doing something else), AND it never
/// actually detected a PAUSED player at all — someone could pause a
/// focused, on-screen stream and keep earning points, which is exactly
/// the kind of thing that hurts a real streamer's actual view numbers.
/// The fix requires each platform's real player state, not a window-focus
/// proxy:
///   - YouTube (Videos AND Livestreams) — real PLAY/PAUSE state via the
///     YouTube IFrame Player API's onStateChange event.
///   - Twitch (Livestreams only — Videos must be YouTube) — real
///     PLAY/PAUSE state via Twitch's own Embed JS API
///     (Twitch.Embed -> VIDEO_READY -> getPlayer() ->
///     addEventListener(Twitch.Player.PLAY/PAUSE, ...)).
///   - Kick — DISABLED FOR NOW (see the "Kick compat disabled" note
///     further down, next to the commented-out constructor branch), even
///     though it's genuinely embeddable (https://player.kick.com/
///     {username}, no parent-domain check unlike Twitch) with a stable
///     per-channel URL. Falls back to RawPage, same as TikTok/X, until a
///     real play/pause signal exists for it.
///   - TikTok / X — DROPPED from the Platform enum entirely. TikTok
///     has no official embed for live content at all (only unofficial
///     reverse-engineered chat/gift feeds, not a real player — not
///     something to build on). X's official embed needs per-stream
///     Live Studio-generated code (no fixed reusable URL), its oEmbed API
///     is explicitly weaker for "pure live" than for posts, and neither
///     path documents any playback-state event API either — strictly
///     worse than Kick on every axis that matters here, so not worth
///     keeping as a third no-play-state-signal option.
///
/// Local wrapper server, not a data: URI. YouTube's IFrame API works
/// fine from a data: URI, but Twitch's Embed API validates a `parent`
/// hostname for security, and a data: URI has no real hostname to offer —
/// it will never pass that check. Both wrappers are instead served from a
/// tiny loopback-only HTTP listener (System.Net.HttpListener,
/// http://localhost:PORT/), with parent:["localhost"] for Twitch. Loopback
/// bindings don't need Windows URL-ACL/admin rights, consistent with this
/// app never running elevated.
///
/// YouTube Livestreams chat. Added alongside Twitch's existing chat
/// pane, same restriction (Livestreams only — a "Videos" YouTube entry is a
/// playlist with no associated live chat). Display uses YouTube's own
/// official live_chat iframe embed, its own native composer strip cropped
/// off (see BuildYoutubeWrapperHtml — that composer can't complete a login
/// inside this isolated wrapper anyway); sending goes through the Data
/// API's liveChatMessages.insert via the new YoutubeChatService, using a
/// signed-in Google session's access token — see YoutubeChatService's own
/// doc comment and HandleSendChatAsync.
///
/// Isolated embeds also fix the "login tries to happen in-house" bug. 
/// Loading a creator's RAW page (the old approach for all Livestreams)
/// shows that platform's own full site chrome, including ITS OWN login
/// button — clicking that tries to log in inside our embedded webview,
/// because that's literally what was clicked, nothing to do with our own
/// login-prompt overlay. Official embed endpoints have no such chrome at
/// all. TikTok/X still load the raw page (no isolated embed exists for
/// them), so this specific issue can still occur there — inherent to
/// those two platforms lacking an embeddable player, not something this
/// app can route around.
///
/// "only at the link provided" fix. All paths additionally require
/// IsOnCorrectPage — for Twitch/YouTube this stays true by construction
/// (the wrapper page we serve never itself navigates away); for TikTok/X
/// (raw page loaded directly), OnNavigationCompleted compares the
/// webview's current host against the creator's own link host every time
/// navigation completes, and heartbeats stop the moment the user follows
/// an in-page link elsewhere. Enforced CLIENT-SIDE only (the server can't
/// observe actual webview navigation) — same trust boundary
/// WATCH_HEARTBEAT already has for "is this creatorId legitimate".
/// </summary>
public sealed partial class ContentCreatorViewerViewModel : ViewModelBase
{
    private readonly ConnectionService _connection;
    private readonly OAuthSessionService _oauthSession;
    private readonly TwitchChatService _twitchChat;
    private readonly YoutubeChatService _youtubeChat;
    private readonly CancellationTokenSource _cts = new();

    private HttpListener? _wrapperServer;
    private Task? _wrapperServerTask;

    // Which provider (if any) this specific viewer's chat maps to — null for
    // RawPage (TikTok/X/Kick-while-disabled), which has no OAuth client at
    // all. Resolved once in the constructor; every login-state read/action
    // below goes through _oauthSession using this, rather than each viewer
    // instance tracking its own token fields the way an earlier revision
    // did — see OAuthSessionService's own doc comment for why that changed.
    private readonly OAuthProvider? _chatProvider;

    // Resolved once in the constructor (same extraction the player itself
    // uses) rather than re-parsed on every send — see HandleSendChatAsync.
    private readonly string? _youtubeVideoId;

    // Resolved once in the constructor from the URL's own list= param — see
    // HandlePlaylistItemsAsync and this constructor's own playlist-track-
    // selection remarks.
    private readonly string? _youtubePlaylistId;

    private enum PlaybackKind { YoutubeEmbed, TwitchEmbed, /* KickEmbed — disabled, see the "Kick compat disabled" note in the constructor */ RawPage }
    private readonly PlaybackKind _kind;

    public AffiliateInfo Creator { get; }
    public Uri PlaybackSource { get; }

    [ObservableProperty] private bool _showLoginPrompt = true;
    [ObservableProperty] private bool _isOnCorrectPage = true;

    // Set once AcceptLoginAsync's OAuth attempt resolves (success or
    // failure) — empty until then.
    [ObservableProperty] private string _loginStatusText = string.Empty;

    public bool HasLoginStatus => !string.IsNullOrEmpty(LoginStatusText);

    partial void OnLoginStatusTextChanged(string value) => OnPropertyChanged(nameof(HasLoginStatus));

    // Real play/pause state, populated via the platform's own JS player
    // API (YouTube or Twitch) — see OnWebMessage. Stays false (never
    // eligible) for RawPage playback (TikTok/X), since there's no signal
    // to ever set it true from; those two rely on IsOnCorrectPage alone.
    [ObservableProperty] private bool _isActuallyPlaying;

    private readonly string _expectedNavigationHost;

    public ContentCreatorViewerViewModel(AffiliateInfo creator, ConnectionService connection, OAuthSessionService oauthSession, TwitchChatService twitchChat, YoutubeChatService youtubeChat)
    {
        Creator = creator;
        _connection = connection;
        _oauthSession = oauthSession;
        _twitchChat = twitchChat;
        _youtubeChat = youtubeChat;

        bool isVideos = string.Equals(creator.ContentType, "Videos", StringComparison.OrdinalIgnoreCase);
        bool isYoutube = string.Equals(creator.Platform, "Youtube", StringComparison.OrdinalIgnoreCase);
        bool isTwitch = string.Equals(creator.Platform, "Twitch", StringComparison.OrdinalIgnoreCase);
        // bool isKick = string.Equals(creator.Platform, "Kick", StringComparison.OrdinalIgnoreCase); // unused while Kick compat is disabled — see "Kick compat disabled" below

        // Chat (Livestreams) vs. playlist track selection (Videos) are
        // mutually exclusive by construction (isLivestream == !isVideos) —
        // see BuildYoutubeWrapperHtml, which renders at most one side pane.
        //
        // Playlist track selection. hasListParam is the "extra layer"
        // requested on top of ContentType=="Videos" alone: an entry can be
        // tagged Videos in the affiliate file but still be a single,
        // non-playlist video link (no list= at all) — showPlaylistPane
        // only turns on when the URL itself actually carries a playlist id,
        // which is also exactly what GetPlaylistItemsAsync needs to fetch
        // its contents. A Videos entry with no list= gets the plain single
        // -video player, no selector pane, same as before this feature.
        bool isLivestream = isYoutube && !isVideos;
        string? playlistId = isYoutube && isVideos ? ExtractYoutubeQueryParam(creator.Link, "list") : null;
        bool showPlaylistPane = !string.IsNullOrEmpty(playlistId);
        _youtubePlaylistId = playlistId;

        Uri.TryCreate(creator.Link, UriKind.Absolute, out var rawUri);

        if (isYoutube)
        {
            _kind = PlaybackKind.YoutubeEmbed;
            // Chat (§ new: YouTube Livestreams chat) is Livestreams-only,
            // same restriction Twitch already has — a "Videos" entry is a
            // playlist (see isVideos/BuildYoutubeWrapperHtml's playerVars),
            // which has no associated live chat at all.
            _youtubeVideoId = isLivestream ? ExtractYoutubeVideoId(creator.Link) : null;
            PlaybackSource = StartWrapperServer(BuildYoutubeWrapperHtml(creator.Link, isVideos, showPlaylistPane));
            _expectedNavigationHost = string.Empty; // never checked — see OnNavigationCompleted
        }
        else if (isTwitch && !isVideos) // Twitch can only ever be Livestreams — Videos must be YouTube
        {
            _kind = PlaybackKind.TwitchEmbed;
            PlaybackSource = StartWrapperServer(BuildTwitchWrapperHtml(creator.Link));
            _expectedNavigationHost = string.Empty; // never checked — see OnNavigationCompleted
        }
        // Kick compat disabled. Deliberately commented out, not
        // deleted. Kick's embed has no documented player event API, so
        // IsActuallyPlaying could never be set true for it — the old
        // eligibility fallback ("open and on the correct page" alone,
        // no play/pause check at all) meant a player could sit on a
        // paused or long-ended Kick stream and keep quietly earning watch
        // credit forever, with nothing here ever able to notice. That's
        // not an acceptable trade-off to ship, so Kick is disabled here
        // until there's a real way to tell whether someone is actually
        // watching. The only concrete idea for that so far: watch the
        // embed's own network traffic and treat a long-enough dip in
        // throughput as "stream paused or ended" — nothing else about
        // Kick's embed currently exposes that signal directly. Re-enable
        // this branch (and its PlaybackKind.KickEmbed case in the
        // eligibility check in HeartbeatLoopAsync below) once that — or
        // some other real signal — is actually implemented and verified.
        // Until then, any affiliate configured with Platform="Kick" falls
        // through to the RawPage branch below, same as TikTok/X.
        //
        // else if (isKick && !isVideos) // Kick, same restriction as Twitch — no such thing as a Kick "Videos" playlist
        // {
        //     // No wrapper/local server needed at all — Kick's embed is a
        //     // plain iframe endpoint with no parent-domain check (unlike
        //     // Twitch) and no JS to inject (Kick has no documented player
        //     // event API — see this class's own doc comment on why
        //     // IsActuallyPlaying can never be set true for this kind).
        //     // Navigate straight to it.
        //     _kind = PlaybackKind.KickEmbed;
        //     string username = ExtractPathSegment(creator.Link, 0);
        //     PlaybackSource = new Uri($"https://player.kick.com/{username}");
        //     _expectedNavigationHost = "player.kick.com";
        // }
        else
        {
            // Any other/misconfigured Platform value ( no longer
            // lists TikTok or X — see this class's own doc comment for
            // why both were dropped) falls back to loading the raw link
            // directly rather than crashing on a bad affiliate file.
            _kind = PlaybackKind.RawPage;
            PlaybackSource = rawUri ?? new Uri("about:blank");
            _expectedNavigationHost = rawUri?.Host ?? string.Empty;
        }

        // no longer forces a sign-in prompt just to browse a
        // playlist when an API key is configured Playlist browsing no
        // longer strictly needs a signed-in viewer at all once
        // ConnectionService.YoutubeApiKey is set — see
        // HandlePlaylistItemsAsync and YoutubeChatService's own doc
        // comment. Livestream chat is unaffected: SENDING a message still
        // always needs a real signed-in viewer's identity regardless of
        // any API key, so that half of the prompt stays exactly as before.
        bool needsGoogleLoginPrompt = isLivestream || (showPlaylistPane && string.IsNullOrEmpty(_connection.YoutubeApiKey));
        _chatProvider = _kind switch
        {
            PlaybackKind.TwitchEmbed => OAuthProvider.Twitch,
            PlaybackKind.YoutubeEmbed when needsGoogleLoginPrompt => OAuthProvider.Google,
            _ => null,
        };

        // "login prompt still appears after connecting". Read
        // straight from the shared, already-initialized session — no async
        // call, no default-true-then-flip-later race. If the app hasn't
        // finished its one-time startup restore yet (see
        // OAuthSessionService.InitializeAsync / App.axaml.cs), this briefly
        // reads as "logged out" and the Changed subscription below corrects
        // it the moment that finishes, same as a real login/logout
        // happening while this viewer is already open.
        ShowLoginPrompt = _chatProvider is { } p0 && !_oauthSession.IsLoggedIn(p0);
        if (_chatProvider is { } p1 && _oauthSession.IsLoggedIn(p1))
            LoginStatusText = BuildSignedInStatusText(p1);
        _oauthSession.Changed += OnOAuthSessionChanged;

        _ = HeartbeatLoopAsync(_cts.Token);
    }

    private static string BuildSignedInStatusText(OAuthProvider provider) =>
        $"Signed in with {(provider == OAuthProvider.Twitch ? "Twitch" : "Google")}.";

    /// <summary>
    /// Fires whenever ANY viewer's login/logout, or the app-startup
    /// restore, changes a provider's state — including from a totally
    /// different viewer or the Account Info panel's login/logout buttons.
    /// Only reacts if it's this viewer's own _chatProvider that changed;
    /// otherwise a YouTube viewer would flicker every time someone logged
    /// into/out of Twitch elsewhere, and vice versa.
    /// </summary>
    private void OnOAuthSessionChanged(OAuthProvider provider)
    {
        if (_chatProvider != provider) return;
        bool loggedIn = _oauthSession.IsLoggedIn(provider);
        ShowLoginPrompt = !loggedIn;
        LoginStatusText = loggedIn ? BuildSignedInStatusText(provider) : string.Empty;
    }

    /// <summary>
    /// Call from the view's NavigationCompleted handler with the webview's
    /// OWN Source after navigation (read the control's Source property
    /// directly rather than trusting an event-args field, since the exact
    /// shape of WebViewNavigationCompletedEventArgs beyond IsSuccess isn't
    /// something this was written against a confirmed API surface for).
    /// </summary>
    public void OnNavigationCompleted(Uri? currentSource)
    {
        if (_kind is PlaybackKind.YoutubeEmbed or PlaybackKind.TwitchEmbed)
        {
            // Our own served wrapper page (localhost) never itself
            // navigates away — the YouTube/Twitch iframe inside it
            // navigating internally is a nested frame and doesn't fire
            // THIS webview's own NavigationCompleted.
            IsOnCorrectPage = true;
            return;
        }

        // RawPage (TikTok/X/anything unrecognized — currently including
        // Kick, see "Kick compat disabled" in the constructor) needs
        // real host-tracking — it could plausibly navigate elsewhere via
        // an in-page link.
        IsOnCorrectPage = currentSource is not null &&
            string.Equals(currentSource.Host, _expectedNavigationHost, StringComparison.OrdinalIgnoreCase);
    }

    /// <summary>Call from the view's WebMessageReceived handler with e.Body (YouTube/Twitch wrappers only).</summary>
    public void OnWebMessage(string json)
    {
        // Expected shape: {"playing": true|false} — both wrapper pages
        // normalize their own platform-specific event names down to this
        // one shared boolean before calling invokeCSharpAction, so this
        // parsing code doesn't need to know which platform sent it.
        var idx = json.IndexOf("\"playing\"", StringComparison.Ordinal);
        if (idx < 0) return;
        idx = json.IndexOf(':', idx);
        if (idx < 0) return;
        idx++;
        while (idx < json.Length && json[idx] == ' ') idx++;

        if (json.AsSpan(idx).StartsWith("true")) IsActuallyPlaying = true;
        else if (json.AsSpan(idx).StartsWith("false")) IsActuallyPlaying = false;
    }

    [RelayCommand]
    private void DeclineLogin() => ShowLoginPrompt = false;

    /// <summary>
    /// now OAuth-backed — see this file's own top-of-file
    /// OAuth login swap. note and OAuthLoginService's doc comment.
    /// Still hands off to the user's own default system browser to
    /// actually sign in (their credentials are never entered anywhere
    /// inside this app), but this app now learns the real outcome instead
    /// of firing-and-forgetting a raw page open.
    /// </summary>
    [RelayCommand]
    private async Task AcceptLoginAsync()
    {
        ShowLoginPrompt = false;

        // RawPage (TikTok/X, and Kick while its embed compat is disabled —
        // see this class's own doc comment) has no OAuth client registered
        // at all — _chatProvider is null for it.
        if (_chatProvider is null)
        {
            // Original behavior, unchanged, for anything with no OAuth
            // client registered yet: opens the real page (Creator.Link),
            // not the isolated embed wrapper — the embed has no login UI
            // of its own to complete a login flow with.
            try
            {
                Process.Start(new ProcessStartInfo(Creator.Link) { UseShellExecute = true });
            }
            catch
            {
                // No default browser resolvable, or the link is malformed —
                // non-fatal, the embedded view keeps working either way.
            }
            return;
        }

        var provider = _chatProvider.Value;
        string providerName = provider == OAuthProvider.Twitch ? "Twitch" : "Google";
        LoginStatusText = $"Opening your browser to sign in with {providerName}…";

        var result = await _oauthSession.LoginAsync(provider, _cts.Token).ConfigureAwait(false);

        // ShowLoginPrompt/LoginStatusText for the success case are already
        // handled by OnOAuthSessionChanged (LoginAsync raises Changed) —
        // only the failure case needs setting here, since a failure leaves
        // the session state unchanged (nothing to react to).
        if (!result.Success)
            LoginStatusText = $"{providerName} sign-in failed: {result.ErrorMessage}";
    }

    /// <summary>Stops the heartbeat loop and the local wrapper server, if one was started. Call when this creator's viewer is closed or replaced.</summary>
    public void Close()
    {
        _cts.Cancel();
        _oauthSession.Changed -= OnOAuthSessionChanged;
        try { _wrapperServer?.Stop(); _wrapperServer?.Close(); } catch { /* already stopped/disposed */ }
    }

    private async Task HeartbeatLoopAsync(CancellationToken ct)
    {
        try
        {
            while (!ct.IsCancellationRequested)
            {
                var interval = TimeSpan.FromSeconds(_connection.WatchHeartbeatIntervalSec);
                await Task.Delay(interval, ct).ConfigureAwait(false);

                // TikTok/X-style RawPage has no play-state signal at all —
                // see this class's own doc comment for why that's an
                // accepted, disclosed limitation rather than an oversight.
                // Kick used to share this same no-play-state fallback; see
                // Kick compat disabled. in the constructor for why
                // that was removed rather than left as-is. Every other
                // path requires IsActuallyPlaying == true.
                bool eligible = IsOnCorrectPage &&
                    (_kind is PlaybackKind.RawPage || IsActuallyPlaying);
                if (!eligible) continue;

                try
                {
                    // Keyed by Name (Content_Creator_Name), not FileName —
                    // deliberate per a since-made decision, even though it
                    // means CreatorWatchTimeCache/PointTotalsCache's
                    // persisted totals for this creator start over if an
                    // admin later renames them (FileName would have
                    // survived a rename; Name doesn't). Server-side
                    // validation already accepted either (see
                    // handleWatchHeartbeat's own fileName-or-name check),
                    // so no server change was needed to make this switch.
                    await _connection.WatchHeartbeatAsync(Creator.Name, ct).ConfigureAwait(false);
                }
                catch
                {
                    // Connection hiccup — just skip this beat, the loop
                    // keeps going and tries again next interval.
                }
            }
        }
        catch (OperationCanceledException)
        {
            // normal — Close() was called
        }
    }

    // ── Local wrapper hosting ─────────────────────────────────────────────

    private const int WrapperPort = 58261; // arbitrary, high, loopback-only — never more than one viewer open at once, so a fixed port is fine

    private Uri StartWrapperServer(string html)
    {
        var bytes = Encoding.UTF8.GetBytes(html);

        _wrapperServer = new HttpListener();
        _wrapperServer.Prefixes.Add($"http://localhost:{WrapperPort}/");
        _wrapperServer.Start();
        _wrapperServerTask = ServeWrapperAsync(_wrapperServer, bytes, _cts.Token);

        return new Uri($"http://localhost:{WrapperPort}/viewer.html");
    }

    /// <summary>
    /// Instance method now, not static. Needed access to _twitchChat/
    /// _youtubeChat and _oauthSession's current tokens to handle
    /// POST /send-chat, which the previous static version had no way to
    /// reach. Everything else about the loop (serve the wrapper page on
    /// any GET) is unchanged.
    /// </summary>
    private async Task ServeWrapperAsync(HttpListener listener, byte[] htmlBytes, CancellationToken ct)
    {
        try
        {
            while (!ct.IsCancellationRequested)
            {
                HttpListenerContext context;
                try
                {
                    context = await listener.GetContextAsync().ConfigureAwait(false);
                }
                catch (Exception) when (ct.IsCancellationRequested || !listener.IsListening)
                {
                    break; // Stop()/Close() called from Close() above
                }

                if (context.Request.HttpMethod == "POST" && context.Request.Url?.AbsolutePath == "/send-chat")
                {
                    await HandleSendChatAsync(context, ct).ConfigureAwait(false);
                    continue;
                }

                if (context.Request.HttpMethod == "GET" && context.Request.Url?.AbsolutePath == "/playlist-items")
                {
                    await HandlePlaylistItemsAsync(context, ct).ConfigureAwait(false);
                    continue;
                }

                context.Response.ContentType = "text/html; charset=utf-8";
                context.Response.ContentLength64 = htmlBytes.Length;
                await context.Response.OutputStream.WriteAsync(htmlBytes, ct).ConfigureAwait(false);
                context.Response.OutputStream.Close();
            }
        }
        catch
        {
            // Listener torn down mid-request — not actionable, the whole
            // viewer is going away anyway when this happens.
        }
    }

    /// <summary>
    /// Reads the chat wrapper's plain-text POST body, sends it via
    /// TwitchChatService using whichever token is currently held
    /// (interactive login or a silently restored one — HandleSendChatAsync
    /// doesn't care which), and replies with a small JSON status the
    /// wrapper page's own JS uses to show an inline error if needed.
    /// Never lets an exception escape — a malformed request or a dead
    /// connection here must not take down the whole wrapper server.
    /// </summary>
    private async Task HandleSendChatAsync(HttpListenerContext context, CancellationToken ct)
    {
        string ResponseJson(bool ok, string? error) =>
            $$"""{"ok":{{(ok ? "true" : "false")}},"error":{{(error is null ? "null" : JsonEscape(error))}}}""";

        try
        {
            string message;
            using (var reader = new StreamReader(context.Request.InputStream, Encoding.UTF8))
                message = (await reader.ReadToEndAsync(ct).ConfigureAwait(false)).Trim();

            string? result;
            if (string.IsNullOrEmpty(message))
            {
                result = ResponseJson(false, "Message was empty.");
            }
            else if (_kind == PlaybackKind.TwitchEmbed)
            {
                string? twitchToken = _oauthSession.AccessToken(OAuthProvider.Twitch);
                string? twitchSenderId = _oauthSession.AccountId(OAuthProvider.Twitch);
                if (twitchToken is null || twitchSenderId is null)
                {
                    result = ResponseJson(false, "Sign in with Twitch to chat.");
                }
                else
                {
                    string channel = ExtractTwitchChannel(Creator.Link);
                    var sendResult = await _twitchChat.SendMessageAsync(twitchToken, channel, twitchSenderId, message, ct).ConfigureAwait(false);
                    result = ResponseJson(sendResult.Success, sendResult.Success ? null : sendResult.ErrorMessage);
                }
            }
            else if (_kind == PlaybackKind.YoutubeEmbed && _youtubeVideoId is not null)
            {
                // _youtubeVideoId is only ever set for Livestreams (see the
                // constructor) — a Videos/playlist viewer never serves the
                // chat pane's HTML at all, so this route is unreachable for
                // that case in practice, but the null-check keeps it a safe
                // no-op rather than an assumption either way.
                string? youtubeToken = _oauthSession.AccessToken(OAuthProvider.Google);
                if (youtubeToken is null)
                {
                    result = ResponseJson(false, "Sign in with Google to chat.");
                }
                else
                {
                    var sendResult = await _youtubeChat.SendMessageAsync(youtubeToken, _youtubeVideoId, message, ct).ConfigureAwait(false);
                    result = ResponseJson(sendResult.Success, sendResult.Success ? null : sendResult.ErrorMessage);
                }
            }
            else
            {
                result = ResponseJson(false, "Chat is not available for this stream.");
            }

            var bytes = Encoding.UTF8.GetBytes(result);
            context.Response.ContentType = "application/json; charset=utf-8";
            context.Response.ContentLength64 = bytes.Length;
            await context.Response.OutputStream.WriteAsync(bytes, ct).ConfigureAwait(false);
            context.Response.OutputStream.Close();
        }
        catch
        {
            // Best-effort — the request either got its answer or didn't;
            // either way the wrapper server itself must keep running.
        }
    }

    private static string JsonEscape(string s) => JsonSerializer.Serialize(s);

    /// <summary>
    /// Serves the playlist's own video list to the wrapper page's JS (see
    /// BuildYoutubeWrapperHtml's showPlaylistPane branch), fetched via the
    /// Data API using the signed-in viewer's Google token. Same "never
    /// throws, wrapper server keeps running regardless" contract as
    /// HandleSendChatAsync. Only ever reachable when _youtubePlaylistId is
    /// set, which only happens for a Videos entry whose URL actually
    /// carries a list= param — see the constructor.
    /// </summary>
    private async Task HandlePlaylistItemsAsync(HttpListenerContext context, CancellationToken ct)
    {
        string ResponseJson(bool ok, string? error, IReadOnlyList<(string Id, string Title)>? items) =>
            $$"""
            {"ok":{{(ok ? "true" : "false")}},"error":{{(error is null ? "null" : JsonEscape(error))}},"items":[{{
                string.Join(",", (items ?? Array.Empty<(string, string)>()).Select(i =>
                    $$"""{"id":{{JsonEscape(i.Id)}},"title":{{JsonEscape(i.Title)}}}"""))
            }}]}
            """;

        try
        {
            string? result;
            if (_youtubePlaylistId is null)
            {
                result = ResponseJson(false, "This isn't a playlist.", null);
            }
            else
            {
                // no longer requires Google sign-in when an API
                // key is configured GetPlaylistItemsAsync prefers
                // ConnectionService.YoutubeApiKey over this token entirely
                // when one's set server-side — see its own doc comment.
                // token is passed through regardless as the fallback for a
                // deployment with no API key configured yet, in which case
                // this null-check still applies exactly as before.
                string? token = _oauthSession.AccessToken(OAuthProvider.Google);
                bool hasApiKey = !string.IsNullOrEmpty(_connection.YoutubeApiKey);
                if (token is null && !hasApiKey)
                {
                    result = ResponseJson(false, "Sign in with Google to see playlist videos.", null);
                }
                else
                {
                    var (items, error) = await _youtubeChat.GetPlaylistItemsAsync(token, _youtubePlaylistId, ct).ConfigureAwait(false);
                    result = items is null
                        ? ResponseJson(false, error ?? "Could not load playlist.", null)
                        : ResponseJson(true, null, items);
                }
            }

            var bytes = Encoding.UTF8.GetBytes(result);
            context.Response.ContentType = "application/json; charset=utf-8";
            context.Response.ContentLength64 = bytes.Length;
            await context.Response.OutputStream.WriteAsync(bytes, ct).ConfigureAwait(false);
            context.Response.OutputStream.Close();
        }
        catch
        {
            // Best-effort — same reasoning as HandleSendChatAsync's own catch.
        }
    }

    // ── Wrapper HTML builders ─────────────────────────────────────────────

    private static string BuildYoutubeWrapperHtml(string link, bool isPlaylist, bool showPlaylistPane)
    {
        string playerVarsJs = isPlaylist
            ? $"{{ listType: 'playlist', list: '{ExtractYoutubeQueryParam(link, "list")}', autoplay: 1 }}"
            : $"{{ autoplay: 1 }}";
        string videoId = ExtractYoutubeVideoId(link);
        string createArgsJs = isPlaylist
            ? $"height: '100%', width: '100%', playerVars: {playerVarsJs}"
            // Livestreams: need an explicit videoId — extract from ?v=ID or /live/ID.
            // If neither pattern matches (e.g. a channel handle's "/live"
            // page, which YouTube resolves dynamically server-side and
            // can't be turned into a fixed video ID client-side without
            // the YouTube Data API), the IFrame API has nothing to load;
            // the player will simply fail to initialize and no heartbeats
            // will ever fire (safe failure, not a crash).
            : $"height: '100%', width: '100%', videoId: '{videoId}', playerVars: {playerVarsJs}";

        // Chat only for Livestreams. A "Videos" entry is a playlist —
        // there's no live chat associated with one, so the whole chat pane
        // (both the display iframe and the send box) is omitted entirely
        // rather than shown empty/broken. Mirrors Twitch's own
        // Livestreams-only chat restriction and
        // ContentCreatorViewerViewModel's constructor, which only ever
        // resolves _youtubeVideoId (and therefore only ever makes chat
        // sends reachable) for the non-playlist case.
        if (isPlaylist && !showPlaylistPane)
        {
            return $$"""
                <!DOCTYPE html><html><head><style>
                html,body{margin:0;padding:0;background:#000;height:100%;overflow:hidden;}
                #player{position:absolute;inset:0;width:100%;height:100%;}
                </style></head>
                <body>
                <div id="player"></div>
                <script>
                  var tag = document.createElement('script');
                  tag.src = "https://www.youtube.com/iframe_api";
                  var firstScriptTag = document.getElementsByTagName('script')[0];
                  firstScriptTag.parentNode.insertBefore(tag, firstScriptTag);
                  var player;
                  function onYouTubeIframeAPIReady() {
                    player = new YT.Player('player', { {{createArgsJs}}, events: { 'onStateChange': onPlayerStateChange } });
                  }
                  function onPlayerStateChange(event) {
                    // YT.PlayerState: 1 = PLAYING, everything else (paused,
                    // buffering, ended, cued, unstarted) is "not playing".
                    var playing = (event.data === 1);
                    try { invokeCSharpAction(JSON.stringify({ playing: playing })); } catch (e) {}
                  }
                </script>
                </body></html>
                """;
        }

        // Playlist track selection. Requested on top of the plain
        // playlist player above: a selectable list of the playlist's own
        // videos, fetched from this same wrapper server's own
        // GET /playlist-items route (see HandlePlaylistItemsAsync), which
        // calls the Data API's playlistItems.list using the signed-in
        // viewer's Google token — same "token never reaches the webview"
        // guarantee the chat send box already has; the page only ever
        // gets back plain {id, title} JSON, never the token itself.
        // Clicking a row calls the SAME player instance's loadVideoById —
        // switches the video in place, no navigation, no new heartbeat
        // handshake needed. No composer-crop hack needed here at all
        // (unlike the chat panes) since this side isn't embedding any
        // cross-origin iframe of anyone else's — it's plain HTML/JS this
        // app renders itself.
        if (isPlaylist && showPlaylistPane)
        {
            return $$"""
                <!DOCTYPE html><html><head><style>
                html,body{margin:0;padding:0;background:#000;height:100%;overflow:hidden;}
                #layout{position:absolute;inset:0;display:flex;height:100%;}
                #player{flex:1 1 auto;min-width:0;height:100%;}
                #playlist-pane{flex:0 0 320px;display:flex;flex-direction:column;height:100%;background:#0f0f0f;border-left:1px solid #272727;}
                #playlist-header{flex:0 0 auto;padding:10px 12px;font:600 13px sans-serif;color:#f1f1f1;border-bottom:1px solid #272727;}
                #playlist-list{flex:1 1 auto;overflow-y:auto;}
                .playlist-item{padding:8px 12px;font:13px sans-serif;color:#d1d1d1;cursor:pointer;border-bottom:1px solid #1c1c1c;}
                .playlist-item:hover{background:#1f1f1f;}
                .playlist-item.active{background:#272727;color:#fff;font-weight:600;}
                #playlist-status{padding:10px 12px;font:12px sans-serif;color:#909090;}
                </style></head>
                <body>
                <div id="layout">
                  <div id="player"></div>
                  <div id="playlist-pane">
                    <div id="playlist-header">Playlist</div>
                    <div id="playlist-list"><div id="playlist-status">Loading playlist…</div></div>
                  </div>
                </div>
                <script>
                  var tag = document.createElement('script');
                  tag.src = "https://www.youtube.com/iframe_api";
                  var firstScriptTag = document.getElementsByTagName('script')[0];
                  firstScriptTag.parentNode.insertBefore(tag, firstScriptTag);
                  var player;
                  function onYouTubeIframeAPIReady() {
                    player = new YT.Player('player', { {{createArgsJs}}, events: { 'onStateChange': onPlayerStateChange } });
                  }
                  function onPlayerStateChange(event) {
                    var playing = (event.data === 1);
                    try { invokeCSharpAction(JSON.stringify({ playing: playing })); } catch (e) {}
                  }

                  (function () {
                    var list = document.getElementById('playlist-list');
                    fetch('/playlist-items')
                      .then(function (r) { return r.json(); })
                      .then(function (r) {
                        if (!r.ok) {
                          list.innerHTML = '<div id="playlist-status">' + (r.error || 'Could not load playlist.') + '</div>';
                          return;
                        }
                        list.innerHTML = '';
                        r.items.forEach(function (item) {
                          var row = document.createElement('div');
                          row.className = 'playlist-item';
                          row.textContent = item.title;
                          row.addEventListener('click', function () {
                            if (!player || !player.loadVideoById) return;
                            player.loadVideoById(item.id);
                            document.querySelectorAll('.playlist-item.active').forEach(function (el) { el.classList.remove('active'); });
                            row.classList.add('active');
                          });
                          list.appendChild(row);
                        });
                        if (r.items.length === 0) {
                          list.innerHTML = '<div id="playlist-status">This playlist has no videos.</div>';
                        }
                      })
                      .catch(function () {
                        list.innerHTML = '<div id="playlist-status">Could not load playlist.</div>';
                      });
                  })();
                </script>
                </body></html>
                """;
        }

        // Two composers, neither worked. Same correction as
        // BuildTwitchWrapperHtml's matching note: YouTube's live_chat
        // iframe renders its own composer regardless of session state (the
        // earlier claim that it "never usably appears" here was never
        // actually verified and was wrong) — it just can't complete a login
        // inside this wrapper's isolated, cookie-less iframe. That produced
        // the same two-stacked-composers problem Twitch had. Same
        // cross-origin-crop fix: #chat-frame-clip clips a fixed-height
        // box, the iframe inside renders taller by roughly YouTube's own
        // composer-strip height so that strip lands off the visible area.
        // YoutubeComposerCropPx is a best-effort constant, not a
        // pixel-exact measurement — worst case (if YouTube changes that
        // layout later) the crop is slightly off rather than broken.
        // Only crop the composer bar itself. Banners (e.g.
        // "Welcome to live chat!") are fine to show — only the actual
        // input/send row at the very bottom needs hiding. No longer
        // padding this for banner height, which was cropping off wanted
        // content above the composer.
        // Nudged back up a bit. 64px undercorrected — the
        // previous change (110px, which was itself over-cropping banners)
        // swung too far down in one go. Moving partway back up rather than
        // guessing at either extreme again.
        const int YoutubeComposerCropPx = 82;

        return $$"""
            <!DOCTYPE html><html><head><style>
            html,body{margin:0;padding:0;background:#000;height:100%;overflow:hidden;}
            #layout{position:absolute;inset:0;display:flex;height:100%;}
            #player{flex:1 1 auto;min-width:0;height:100%;}
            #chat-pane{flex:0 0 320px;display:flex;flex-direction:column;height:100%;background:#0f0f0f;border-left:1px solid #272727;}
            #chat-frame-clip{flex:1 1 auto;overflow:hidden;position:relative;}
            #chat-frame{border:0;position:absolute;top:0;left:0;width:100%;height:calc(100% + {{YoutubeComposerCropPx}}px);}
            #chat-send{display:flex;flex:0 0 auto;padding:8px;gap:6px;background:#0f0f0f;}
            #chat-input{flex:1 1 auto;min-width:0;padding:8px;border-radius:4px;border:1px solid #3f3f3f;background:#1f1f1f;color:#f1f1f1;font:14px sans-serif;}
            #chat-input::placeholder{color:#909090;}
            #chat-send-btn{padding:8px 14px;border-radius:4px;border:0;background:#f00;color:#fff;font:600 14px sans-serif;cursor:pointer;}
            #chat-send-btn:disabled{background:#3f3f3f;cursor:default;}
            #chat-status{flex:0 0 auto;padding:0 8px 8px;font:12px sans-serif;color:#f43f5e;min-height:14px;}
            </style></head>
            <body>
            <div id="layout">
              <div id="player"></div>
              <div id="chat-pane">
                <div id="chat-frame-clip">
                  <!-- Light-background chat regardless of app theme. The
                       live_chat iframe is a separate, cross-origin document — this
                       wrapper's own dark CSS below has no effect on its content.
                       dark_theme=1 is YouTube's own parameter for this. -->
                  <iframe id="chat-frame" src="https://www.youtube.com/live_chat?v={{videoId}}&embed_domain=localhost&dark_theme=1"></iframe>
                </div>
                <div id="chat-status"></div>
                <div id="chat-send">
                  <input id="chat-input" type="text" maxlength="200" placeholder="Send a message…" />
                  <button id="chat-send-btn">Chat</button>
                </div>
              </div>
            </div>

            <script>
              var tag = document.createElement('script');
              tag.src = "https://www.youtube.com/iframe_api";
              var firstScriptTag = document.getElementsByTagName('script')[0];
              firstScriptTag.parentNode.insertBefore(tag, firstScriptTag);
              var player;
              function onYouTubeIframeAPIReady() {
                player = new YT.Player('player', { {{createArgsJs}}, events: { 'onStateChange': onPlayerStateChange } });
              }
              function onPlayerStateChange(event) {
                // YT.PlayerState: 1 = PLAYING, everything else (paused,
                // buffering, ended, cued, unstarted) is "not playing".
                var playing = (event.data === 1);
                try { invokeCSharpAction(JSON.stringify({ playing: playing })); } catch (e) {}
              }

              (function () {
                var input = document.getElementById('chat-input');
                var btn = document.getElementById('chat-send-btn');
                var status = document.getElementById('chat-status');

                function send() {
                  var text = input.value.trim();
                  if (!text) return;
                  btn.disabled = true;
                  status.textContent = '';
                  fetch('/send-chat', { method: 'POST', body: text })
                    .then(function (r) { return r.json(); })
                    .then(function (r) {
                      if (r.ok) { input.value = ''; }
                      else { status.textContent = r.error || 'Message could not be sent.'; }
                    })
                    .catch(function () { status.textContent = 'Message could not be sent.'; })
                    .finally(function () { btn.disabled = false; input.focus(); });
                }

                btn.addEventListener('click', send);
                input.addEventListener('keydown', function (e) { if (e.key === 'Enter') send(); });
              })();
            </script>
            </body></html>
            """;
    }

    private static string BuildTwitchWrapperHtml(string channelLink)
    {
        string channel = ExtractTwitchChannel(channelLink);

        // Two composers, neither worked. The doc comment this
        // replaces claimed Twitch's chat embed "has no session here, so its
        // built-in input box never appears" — that was never actually
        // verified and was wrong: Twitch's chat iframe renders its own
        // composer regardless of session state (it just can't complete a
        // login inside it, since this wrapper has no real twitch.tv
        // cookies). That gave two stacked, visually near-identical
        // composers — Twitch's own (dead weight, clicking it can only try
        // to open a pointless login inside an isolated iframe) sitting
        // directly above ours (the one that's actually wired to
        // POST /send-chat -> Helix). Since the iframe is cross-origin,
        // there's no CSS/JS access into it to hide just the composer — the
        // standard workaround (used by real-world Twitch chat overlays for
        // exactly this reason) is cropping: #chat-frame-clip has a fixed
        // height and overflow:hidden, while the iframe INSIDE it is
        // rendered taller by roughly Twitch's own composer-strip height, so
        // that strip lands below the visible area instead of appearing at
        // all. TwitchComposerCropPx is a best-effort constant, not a
        // pixel-exact measurement of Twitch's own layout — if Twitch
        // changes that layout later, worst case the crop is slightly off
        // rather than broken.
        // Only crop the composer bar itself. Banners (e.g.
        // "Emote Only Chat") are fine to show — only the actual
        // input/send row and its scroll-to-bottom control at the very
        // bottom need hiding. No longer padding this for banner height,
        // which was cropping off wanted content (chat history) above the
        // composer.
        // Nudged back up a bit. 68px undercorrected — the
        // previous change (160px, which was itself over-cropping banners
        // and chat history) swung too far down in one go. Moving partway
        // back up rather than guessing at either extreme again.
        const int TwitchComposerCropPx = 92;

        return $$"""
            <!DOCTYPE html><html><head><style>
            html,body{margin:0;padding:0;background:#000;height:100%;overflow:hidden;}
            #layout{position:absolute;inset:0;display:flex;height:100%;}
            #twitch-embed{flex:1 1 auto;min-width:0;height:100%;}
            #chat-pane{flex:0 0 320px;display:flex;flex-direction:column;height:100%;background:#18181b;border-left:1px solid #2f2f35;}
            #chat-frame-clip{flex:1 1 auto;overflow:hidden;position:relative;}
            #chat-frame{border:0;position:absolute;top:0;left:0;width:100%;height:calc(100% + {{TwitchComposerCropPx}}px);}
            #chat-send{display:flex;flex:0 0 auto;padding:8px;gap:6px;background:#0e0e10;}
            #chat-input{flex:1 1 auto;min-width:0;padding:8px;border-radius:4px;border:1px solid #3a3a3d;background:#18181b;color:#efeff1;font:14px sans-serif;}
            #chat-input::placeholder{color:#848494;}
            #chat-send-btn{padding:8px 14px;border-radius:4px;border:0;background:#9147ff;color:#fff;font:600 14px sans-serif;cursor:pointer;}
            #chat-send-btn:disabled{background:#3a3a3d;cursor:default;}
            #chat-status{flex:0 0 auto;padding:0 8px 8px;font:12px sans-serif;color:#f43f5e;min-height:14px;}
            </style></head>
            <body>
            <div id="layout">
              <div id="twitch-embed"></div>
              <div id="chat-pane">
                <div id="chat-frame-clip">
                  <iframe id="chat-frame" src="https://www.twitch.tv/embed/{{channel}}/chat?parent=localhost&darkpopout"></iframe>
                </div>
                <div id="chat-status"></div>
                <div id="chat-send">
                  <input id="chat-input" type="text" maxlength="500" placeholder="Send a message…" />
                  <button id="chat-send-btn">Chat</button>
                </div>
              </div>
            </div>
            <script src="https://embed.twitch.tv/embed/v1.js"></script>
            <script>
              // parent:["localhost"] matches this wrapper's own hosting

              // origin (http://localhost:{{WrapperPort}}/) — Twitch's embed
              // validates this for security and rejects anything not
              // explicitly listed here. Same reasoning applies to the
              // chat iframe's own ?parent=localhost above.
              var embed = new Twitch.Embed("twitch-embed", {
                width: "100%", height: "100%",
                channel: "{{channel}}",
                layout: "video",
                autoplay: true,
                parent: ["localhost"]
              });
              embed.addEventListener(Twitch.Embed.VIDEO_READY, function () {
                var player = embed.getPlayer();
                player.addEventListener(Twitch.Player.PLAY, function () {
                  try { invokeCSharpAction(JSON.stringify({ playing: true })); } catch (e) {}
                });
                player.addEventListener(Twitch.Player.PAUSE, function () {
                  try { invokeCSharpAction(JSON.stringify({ playing: false })); } catch (e) {}
                });
                player.addEventListener(Twitch.Player.ENDED, function () {
                  try { invokeCSharpAction(JSON.stringify({ playing: false })); } catch (e) {}
                });
              });

              (function () {
                var input = document.getElementById('chat-input');
                var btn = document.getElementById('chat-send-btn');
                var status = document.getElementById('chat-status');

                function send() {
                  var text = input.value.trim();
                  if (!text) return;
                  btn.disabled = true;
                  status.textContent = '';
                  fetch('/send-chat', { method: 'POST', body: text })
                    .then(function (r) { return r.json(); })
                    .then(function (r) {
                      if (r.ok) { input.value = ''; }
                      else { status.textContent = r.error || 'Message could not be sent.'; }
                    })
                    .catch(function () { status.textContent = 'Message could not be sent.'; })
                    .finally(function () { btn.disabled = false; input.focus(); });
                }

                btn.addEventListener('click', send);
                input.addEventListener('keydown', function (e) { if (e.key === 'Enter') send(); });
              })();
            </script>
            </body></html>
            """;
    }

    /// <summary>
    /// Pulls a single named query-string parameter (e.g. list=PLxxxx) out
    /// of a URL. Manual parsing rather than System.Web.HttpUtility — that
    /// type isn't available to a WinExe/.NET 8 desktop app without an
    /// extra reference this project has no other use for.
    /// </summary>
    private static string ExtractYoutubeQueryParam(string url, string paramName)
    {
        if (Uri.TryCreate(url, UriKind.Absolute, out var uri))
        {
            var query = uri.Query.TrimStart('?');
            foreach (var pair in query.Split('&', StringSplitOptions.RemoveEmptyEntries))
            {
                var kv = pair.Split('=', 2);
                if (kv.Length == 2 && kv[0] == paramName)
                    return Uri.UnescapeDataString(kv[1]);
            }
        }
        return string.Empty;
    }

    /// <summary>
    /// Extracts a YouTube video ID for Livestreams from either a
    /// `?v=VIDEOID` watch URL or a `/live/VIDEOID` URL. Does NOT resolve a
    /// channel handle's dynamic "/live" page to a concrete video ID — that
    /// needs the YouTube Data API (API key, quota), out of scope here. See
    /// BuildYoutubeWrapperHtml's own comment for what happens if this
    /// can't find an ID (safe failure, not a crash).
    /// </summary>
    private static string ExtractYoutubeVideoId(string url)
    {
        var byQuery = ExtractYoutubeQueryParam(url, "v");
        if (!string.IsNullOrEmpty(byQuery)) return byQuery;

        if (Uri.TryCreate(url, UriKind.Absolute, out var uri))
        {
            var segments = uri.AbsolutePath.Split('/', StringSplitOptions.RemoveEmptyEntries);
            for (int i = 0; i < segments.Length - 1; i++)
            {
                if (segments[i] == "live") return segments[i + 1];
            }
        }
        return string.Empty;
    }

    /// <summary>Extracts the channel name from a twitch.tv/CHANNEL URL.</summary>
    private static string ExtractTwitchChannel(string url)
    {
        if (Uri.TryCreate(url, UriKind.Absolute, out var uri))
        {
            var segments = uri.AbsolutePath.Split('/', StringSplitOptions.RemoveEmptyEntries);
            if (segments.Length > 0) return segments[0];
        }
        return string.Empty;
    }

    // Only caller (the Kick branch above) is currently commented out — see
    // Kick compat disabled. in the constructor. Left here, commented,
    // rather than deleted, since it's exactly what re-enabling that branch
    // will need again.
    // /// <summary>Extracts a positional path segment (e.g. the username from kick.com/USERNAME) from a URL.</summary>
    // private static string ExtractPathSegment(string url, int index)
    // {
    //     if (Uri.TryCreate(url, UriKind.Absolute, out var uri))
    //     {
    //         var segments = uri.AbsolutePath.Split('/', StringSplitOptions.RemoveEmptyEntries);
    //         if (index < segments.Length) return segments[index];
    //     }
    //     return string.Empty;
    // }
}
