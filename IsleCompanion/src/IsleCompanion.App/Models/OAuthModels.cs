namespace IsleCompanion.App.Models;

/// <summary>
/// Platforms this app can actually drive a real OAuth login for. Deliberately
/// NOT the same set as AffiliateInfo.Platform (which is a free-text server
/// field covering every embeddable platform, including ones with no OAuth
/// client registered at all, e.g. Kick/TikTok/X) — see
/// ContentCreatorViewerViewModel's AcceptLoginAsync for how a creator's
/// Platform string maps (or doesn't) onto one of these.
/// </summary>
public enum OAuthProvider
{
    Twitch,
    Google,
}

/// <summary>
/// Outcome of one OAuthLoginService.LoginAsync/TryRestoreSessionAsync call.
/// DisplayName/AccountId are best-effort only (a follow-up profile-lookup
/// call against the provider's own API, using the token this same login
/// just obtained) — a failure to fetch either does not make the login
/// itself a failure, they just stay null. See OAuthLoginService for why.
///
/// Refresh/expiry additions. RefreshToken and ExpiresAtUtc exist so a
/// caller (TokenStore, via OAuthLoginService) can persist enough to restore
/// a session on the next launch without re-prompting — see
/// OAuthLoginService.TryRestoreSessionAsync. RefreshToken is never surfaced
/// to the UI layer; it flows straight from ExchangeCodeAsync/RefreshAsync
/// into TokenStore and nowhere else.
/// </summary>
public sealed class OAuthLoginResult
{
    public required bool Success { get; init; }
    public string? AccessToken { get; init; }
    public string? RefreshToken { get; init; }
    public DateTimeOffset? ExpiresAtUtc { get; init; }
    public string? DisplayName { get; init; }
    /// <summary>Provider-native user id (Twitch: numeric user id as a string). Needed as the "sender_id" for Send Chat Message; null for Google or on lookup failure.</summary>
    public string? AccountId { get; init; }
    public string? ErrorMessage { get; init; }

    /// <summary>True when this result came from a silent refresh (TryRestoreSessionAsync) rather than an interactive browser login.</summary>
    public bool WasRestored { get; init; }

    public static OAuthLoginResult Failed(string message) => new() { Success = false, ErrorMessage = message };
}
