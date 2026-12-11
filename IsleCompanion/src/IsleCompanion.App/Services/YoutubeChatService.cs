using System.Net.Http.Headers;
using System.Text;
using System.Text.Json;

namespace IsleCompanion.App.Services;

/// <summary>
/// Handles YouTube Data API v3 calls for Content Creator chat/playlists:
/// sending a message into a LIVESTREAM's live chat as the signed-in viewer
/// (liveChatMessages.insert — needs a real OAuth token, since it acts as a
/// specific person), and the two READ-ONLY lookups behind it — resolving a
/// livestream's live chat id (videos.list) and listing a playlist's own
/// videos for the playlist track-selection pane (playlistItems.list).
///
/// API key vs. OAuth — why both exist here. The two read-only lookups
/// don't need to act as any particular viewer at all — they're just public
/// data. Originally they reused the signed-in viewer's OAuth token purely
/// because that token happened to be sitting there already, which turned
/// out to be a real, confirmed problem in practice: it ties something that
/// should be a project-wide, no-login-required capability to a specific
/// viewer's OAuth app/project actually having the Data API enabled AND that
/// specific viewer having signed in at all — neither of which should be a
/// precondition for something as basic as "does this stream have a live
/// chat" or "what's in this playlist." A plain Google API key
/// (ConnectionService.YoutubeApiKey — server-operator-configured,
/// companion.ini's [oauth] section, same delivery mechanism as the OAuth
/// credentials) is now preferred for both lookups when configured — no
/// consent screen, no per-viewer sign-in, no dependency on the OAuth app's
/// own project having the right API enabled. Falls back to the viewer's
/// OAuth token when no API key is configured, so this keeps working exactly
/// as before for anyone who hasn't set one up yet. SendMessageAsync itself
/// is unaffected either way — posting as a specific person's identity is
/// simply not something an API key can ever do, OAuth is the only path
/// there regardless.
///
/// Mirrors TwitchChatService. Same shape/contract as TwitchChatService
/// deliberately — same callers (ContentCreatorViewerViewModel's
/// HandleSendChatAsync/HandlePlaylistItemsAsync), same "never throws"
/// rule, same "token/key never reaches the webview" guarantee (this only
/// ever runs on the C# side).
/// </summary>
public sealed class YoutubeChatService
{
    private readonly ConnectionService _connection;
    private readonly HttpClient _http = new();

    public YoutubeChatService(ConnectionService connection)
    {
        _connection = connection;
    }

    public sealed record SendResult(bool Success, string? ErrorMessage);

    /// <summary>
    /// Builds the auth piece of a Data API GET url + request: prefers the
    /// server-configured API key (as a plain query param — Google's own
    /// documented way to authenticate a key, no header involved) when
    /// available, otherwise falls back to the given OAuth token as a
    /// Bearer header. Returns the request with whichever was applied.
    /// </summary>
    private HttpRequestMessage BuildReadRequest(string urlWithoutAuth, string? oauthAccessToken)
    {
        string apiKey = _connection.YoutubeApiKey;
        if (!string.IsNullOrEmpty(apiKey))
        {
            var request = new HttpRequestMessage(HttpMethod.Get, urlWithoutAuth + "&key=" + Uri.EscapeDataString(apiKey));
            return request;
        }

        var fallback = new HttpRequestMessage(HttpMethod.Get, urlWithoutAuth);
        if (!string.IsNullOrEmpty(oauthAccessToken))
            fallback.Headers.Authorization = new AuthenticationHeaderValue("Bearer", oauthAccessToken);
        return fallback;
    }

    /// <summary>
    /// Resolves videoId to its active live chat id, then posts the message
    /// as the signed-in viewer. Never throws — failures come back as a
    /// non-Success SendResult so the UI can show an inline error instead of
    /// crashing the viewer panel.
    /// </summary>
    public async Task<SendResult> SendMessageAsync(string accessToken, string videoId, string message, CancellationToken ct)
    {
        try
        {
            if (string.IsNullOrEmpty(videoId))
                return new SendResult(false, "Could not identify this livestream's video.");

            // accessToken passed through here even though ResolveLiveChatIdAsync
            // now prefers the API key — see BuildReadRequest — kept as the
            // fallback for a deployment with no API key configured yet.
            string? liveChatId = await ResolveLiveChatIdAsync(accessToken, videoId, ct).ConfigureAwait(false);
            if (liveChatId is null)
                return new SendResult(false, "This stream's live chat could not be found (it may not be live anymore).");

            var payload = JsonSerializer.Serialize(new
            {
                snippet = new
                {
                    liveChatId,
                    type = "textMessageEvent",
                    textMessageDetails = new { messageText = message },
                },
            });

            // Actually SENDING is always OAuth, unconditionally — this acts
            // as a specific viewer's identity, which no API key can do.
            using var request = new HttpRequestMessage(HttpMethod.Post,
                "https://www.googleapis.com/youtube/v3/liveChat/messages?part=snippet")
            {
                Content = new StringContent(payload, Encoding.UTF8, "application/json"),
            };
            request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", accessToken);

            using var response = await _http.SendAsync(request, ct).ConfigureAwait(false);
            if (!response.IsSuccessStatusCode)
            {
                var body = await response.Content.ReadAsStringAsync(ct).ConfigureAwait(false);
                AppLogger.Warn($"YoutubeChatService: send failed ({(int)response.StatusCode}) — {body}");
                return new SendResult(false, BuildSendErrorMessage(body));
            }

            return new SendResult(true, null);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("YoutubeChatService.SendMessageAsync failed", ex);
            return new SendResult(false, "Message could not be sent.");
        }
    }

    private async Task<string?> ResolveLiveChatIdAsync(string? oauthAccessToken, string videoId, CancellationToken ct)
    {
        // This whole method used to be silent. Every failure
        // path below returned null with zero logging — which is exactly
        // why "This stream's live chat could not be found" gave nothing
        // to go on when it happened for a stream that was genuinely live.
        // Logging the actual videos.list response at each dead end now, so
        // a repeat occurrence is actually debuggable instead of a
        // one-line dead end (was this videoId wrong? not a livestream at
        // all? a real API error — quota, scope, auth? activeLiveChatId
        // simply absent despite being live? each of those needs a
        // different fix, and none of them were distinguishable before).
        using var request = BuildReadRequest(
            $"https://www.googleapis.com/youtube/v3/videos?part=liveStreamingDetails,snippet&id={Uri.EscapeDataString(videoId)}",
            oauthAccessToken);

        using var response = await _http.SendAsync(request, ct).ConfigureAwait(false);
        var body = await response.Content.ReadAsStringAsync(ct).ConfigureAwait(false);

        if (!response.IsSuccessStatusCode)
        {
            AppLogger.Warn($"YoutubeChatService: videos.list failed for videoId='{videoId}' ({(int)response.StatusCode}) — {body}");
            return null;
        }

        using var doc = JsonDocument.Parse(body);
        var items = doc.RootElement.TryGetProperty("items", out var arr) && arr.GetArrayLength() > 0 ? arr[0] : default;
        if (items.ValueKind != JsonValueKind.Object)
        {
            // videos.list succeeded but returned zero items for this id —
            // means YouTube doesn't recognize videoId as a video at all
            // (wrong/stale id extracted from the creator's link, most
            // likely culprit if this fires for a stream you're sure is
            // live — see ExtractYoutubeVideoId).
            AppLogger.Warn($"YoutubeChatService: videos.list returned no items for videoId='{videoId}' — likely a wrong/stale video id extracted from the creator's link, not an actual API failure.");
            return null;
        }

        string? liveBroadcastContent = items.TryGetProperty("snippet", out var snippet) && snippet.TryGetProperty("liveBroadcastContent", out var lbc) ? lbc.GetString() : null;

        if (!items.TryGetProperty("liveStreamingDetails", out var details))
        {
            // The video exists but has no liveStreamingDetails block at
            // all — this is what a plain, never-live regular video looks
            // like. liveBroadcastContent logged alongside for whichever
            // one of these turns out to be true: "none" means this
            // genuinely isn't/wasn't a livestream; "live" here would be
            // the surprising case (says it's live, but no
            // liveStreamingDetails at all) worth reporting back.
            AppLogger.Warn($"YoutubeChatService: videoId='{videoId}' has no liveStreamingDetails (liveBroadcastContent='{liveBroadcastContent}').");
            return null;
        }

        if (!details.TryGetProperty("activeLiveChatId", out var idEl) || idEl.ValueKind != JsonValueKind.String)
        {
            // Has liveStreamingDetails (so it IS/was a livestream) but no
            // activeLiveChatId specifically — either the stream has ended,
            // hasn't started yet, or the creator disabled chat for it.
            // liveBroadcastContent logged so "live" + no activeLiveChatId
            // (the genuinely confusing case — this is what to look for if
            // this fires again on a stream you're sure is live) is
            // distinguishable from "none"/"upcoming" (expected, not a bug).
            AppLogger.Warn($"YoutubeChatService: videoId='{videoId}' has liveStreamingDetails but no activeLiveChatId (liveBroadcastContent='{liveBroadcastContent}') — raw: {details.GetRawText()}");
            return null;
        }

        return idEl.GetString();
    }

    /// <summary>
    /// generic "message could not be sent" gave no clue this
    /// was a permissions thing at all YouTube's liveChat.forbidden reason
    /// specifically means the signed-in account isn't ALLOWED to post in
    /// THIS chat — most commonly because it's subscriber-only or
    /// members-only and the signed-in account doesn't qualify, or the
    /// broadcaster has that account blocked. Neither of those is something
    /// retrying or re-logging-in fixes, so calling it out by name (rather
    /// than a generic failure message) saves a lot of confused
    /// troubleshooting — this is exactly the confusion that prompted
    /// adding this in the first place.
    /// </summary>
    private static string BuildSendErrorMessage(string body)
    {
        try
        {
            using var doc = JsonDocument.Parse(body);
            if (doc.RootElement.TryGetProperty("error", out var err) &&
                err.TryGetProperty("errors", out var errs) &&
                errs.ValueKind == JsonValueKind.Array)
            {
                foreach (var e in errs.EnumerateArray())
                {
                    string? domain = e.TryGetProperty("domain", out var d) ? d.GetString() : null;
                    string? reason = e.TryGetProperty("reason", out var r) ? r.GetString() : null;
                    if (domain == "youtube.liveChat" && reason == "forbidden")
                    {
                        return "This chat likely has a restriction your account doesn't meet — subscriber-only or " +
                               "members-only mode, or the broadcaster may have blocked this account. Not something " +
                               "signing in again or retrying will fix.";
                    }
                }
            }
        }
        catch { /* fall through to the generic message below */ }

        return ExtractApiError(body) ?? "Message could not be sent.";
    }

    private static string? ExtractApiError(string body)
    {
        try
        {
            using var doc = JsonDocument.Parse(body);
            if (doc.RootElement.TryGetProperty("error", out var err) &&
                err.TryGetProperty("message", out var m))
                return m.GetString();
            return null;
        }
        catch { return null; }
    }

    /// <summary>
    /// Lists a playlist's own videos (id + title) via playlistItems.list,
    /// for the playlist track-selection pane — see
    /// ContentCreatorViewerViewModel.HandlePlaylistItemsAsync, the only
    /// caller. Never throws — a null Items list (with an ErrorMessage set)
    /// means the JS side shows that message inline instead of a blank pane.
    /// oauthAccessToken may be null now — see BuildReadRequest — meaning a
    /// server with the API key configured can list a playlist for a viewer
    /// who has never signed into Google at all.
    ///
    /// Single page only, for now. maxResults=50 is the Data API's own
    /// per-request cap; a playlist with more than 50 videos only shows its
    /// first 50 here — pagination (nextPageToken) isn't implemented yet.
    /// Fine for the common "creator's stream VODs" case this was built for;
    /// worth adding real pagination if this turns out to matter for bigger
    /// playlists.
    /// </summary>
    public async Task<(IReadOnlyList<(string Id, string Title)>? Items, string? ErrorMessage)> GetPlaylistItemsAsync(string? oauthAccessToken, string playlistId, CancellationToken ct)
    {
        try
        {
            using var request = BuildReadRequest(
                $"https://www.googleapis.com/youtube/v3/playlistItems?part=snippet&maxResults=50&playlistId={Uri.EscapeDataString(playlistId)}",
                oauthAccessToken);

            using var response = await _http.SendAsync(request, ct).ConfigureAwait(false);
            var body = await response.Content.ReadAsStringAsync(ct).ConfigureAwait(false);

            if (!response.IsSuccessStatusCode)
            {
                AppLogger.Warn($"YoutubeChatService: playlistItems.list failed for playlistId='{playlistId}' ({(int)response.StatusCode}) — {body}");
                return (null, ExtractApiError(body) ?? "Could not load playlist.");
            }

            using var doc = JsonDocument.Parse(body);
            if (!doc.RootElement.TryGetProperty("items", out var arr) || arr.ValueKind != JsonValueKind.Array)
                return (Array.Empty<(string, string)>(), null);

            var items = new List<(string Id, string Title)>();
            foreach (var item in arr.EnumerateArray())
            {
                if (!item.TryGetProperty("snippet", out var snippet)) continue;

                // A playlist can contain a private/deleted video — its
                // resourceId.videoId still exists, but there's nothing
                // watchable behind it; skip rather than show a dead entry
                // that would fail loadVideoById with no explanation.
                string? title = snippet.TryGetProperty("title", out var t) ? t.GetString() : null;
                if (string.Equals(title, "Private video", StringComparison.Ordinal) ||
                    string.Equals(title, "Deleted video", StringComparison.Ordinal))
                    continue;

                string? videoId = snippet.TryGetProperty("resourceId", out var resId) && resId.TryGetProperty("videoId", out var vid)
                    ? vid.GetString()
                    : null;
                if (string.IsNullOrEmpty(videoId) || string.IsNullOrEmpty(title)) continue;

                items.Add((videoId, title));
            }

            return (items, null);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("YoutubeChatService.GetPlaylistItemsAsync failed", ex);
            return (null, "Could not load playlist.");
        }
    }
}
