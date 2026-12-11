using System.Net.Http.Headers;
using System.Text;
using System.Text.Json;

namespace IsleCompanion.App.Services;

/// <summary>
/// Sends a chat message into a Twitch channel's live chat on behalf of the
/// currently signed-in viewer, using Helix's Send Chat Message endpoint
/// (requires a user access token with the user:write:chat scope — see
/// OAuthLoginService's Twitch scope list).
///
/// Why Helix, not IRC. Twitch chat can also be driven over IRC
/// (irc-ws.chat.twitch.tv), which is what most bots historically used, but
/// Send Chat Message is Twitch's current first-party REST endpoint for
/// exactly this "post one message as this user" case — no persistent
/// socket to keep alive just to send, and it's the path Twitch's own docs
/// point new integrations at.
///
/// Token never reaches the webview. The wrapper page's chat box posts
/// the plaintext message to this app's own loopback wrapper server
/// (POST /send-chat), which calls this service. The Twitch access token
/// itself lives only in this process's memory (never serialized into the
/// HTML/JS served to the embedded webview), so it can't be read by
/// anything the webview's JS does.
/// </summary>
public sealed class TwitchChatService
{
    // Moved server-side. Previously either a locally hardcoded
    // copy of the Twitch Client ID, or (after the first fix for that) a
    // const referencing OAuthLoginService.TwitchClientId directly. Both are
    // gone now — Client ID/Secret are server-operator-configured
    // (companion.ini's [oauth] section, delivered via GET_SESSION_INFO —
    // see ConnectionService's own doc comment), so this reads the live
    // value from ConnectionService the same way OAuthLoginService itself
    // now does, rather than keeping any copy of its own that could go
    // stale again.
    private readonly ConnectionService _connection;
    private readonly HttpClient _http = new();

    public TwitchChatService(ConnectionService connection)
    {
        _connection = connection;
    }

    public sealed record SendResult(bool Success, string? ErrorMessage);

    /// <summary>
    /// Resolves broadcasterLogin (the channel name, e.g. from the creator's
    /// twitch.tv/CHANNEL link) to a broadcaster id, then posts the message
    /// as senderId (the signed-in viewer's own Twitch user id, from
    /// OAuthLoginResult.AccountId). Never throws — failures come back as a
    /// non-Success SendResult so the UI can show an inline error instead of
    /// crashing the viewer panel.
    /// </summary>
    public async Task<SendResult> SendMessageAsync(string accessToken, string broadcasterLogin, string senderId, string message, CancellationToken ct)
    {
        try
        {
            string? broadcasterId = await ResolveUserIdAsync(accessToken, broadcasterLogin, ct).ConfigureAwait(false);
            if (broadcasterId is null)
                return new SendResult(false, $"Could not resolve Twitch channel '{broadcasterLogin}'.");

            var payload = JsonSerializer.Serialize(new
            {
                broadcaster_id = broadcasterId,
                sender_id = senderId,
                message,
            });

            using var request = new HttpRequestMessage(HttpMethod.Post, "https://api.twitch.tv/helix/chat/messages")
            {
                Content = new StringContent(payload, Encoding.UTF8, "application/json"),
            };
            request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", accessToken);
            request.Headers.Add("Client-Id", _connection.TwitchClientId);

            using var response = await _http.SendAsync(request, ct).ConfigureAwait(false);
            var body = await response.Content.ReadAsStringAsync(ct).ConfigureAwait(false);

            if (!response.IsSuccessStatusCode)
            {
                AppLogger.Warn($"TwitchChatService: send failed ({(int)response.StatusCode}) — {body}");
                return new SendResult(false, ExtractHelixError(body) ?? "Message could not be sent.");
            }

            // Helix additionally reports per-message moderation outcomes
            // (e.g. dropped for AutoMod) inside a 200 response body rather
            // than as an HTTP error — surface that instead of a false "sent".
            using var doc = JsonDocument.Parse(body);
            if (doc.RootElement.TryGetProperty("data", out var arr) && arr.GetArrayLength() > 0)
            {
                var entry = arr[0];
                bool dropped = entry.TryGetProperty("is_sent", out var sentEl) && sentEl.ValueKind == JsonValueKind.False;
                if (dropped)
                {
                    string? reason = entry.TryGetProperty("drop_reason", out var dr) && dr.TryGetProperty("message", out var dm) ? dm.GetString() : null;
                    return new SendResult(false, reason ?? "Message was not delivered (moderation).");
                }
            }

            return new SendResult(true, null);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("TwitchChatService.SendMessageAsync failed", ex);
            return new SendResult(false, "Message could not be sent.");
        }
    }

    private async Task<string?> ResolveUserIdAsync(string accessToken, string login, CancellationToken ct)
    {
        using var request = new HttpRequestMessage(HttpMethod.Get, $"https://api.twitch.tv/helix/users?login={Uri.EscapeDataString(login)}");
        request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", accessToken);
        request.Headers.Add("Client-Id", _connection.TwitchClientId);

        using var response = await _http.SendAsync(request, ct).ConfigureAwait(false);
        if (!response.IsSuccessStatusCode) return null;

        var body = await response.Content.ReadAsStringAsync(ct).ConfigureAwait(false);
        using var doc = JsonDocument.Parse(body);
        var data = doc.RootElement.TryGetProperty("data", out var arr) && arr.GetArrayLength() > 0 ? arr[0] : default;
        return data.ValueKind == JsonValueKind.Object && data.TryGetProperty("id", out var id) ? id.GetString() : null;
    }

    private static string? ExtractHelixError(string body)
    {
        try
        {
            using var doc = JsonDocument.Parse(body);
            return doc.RootElement.TryGetProperty("message", out var m) ? m.GetString() : null;
        }
        catch { return null; }
    }
}
