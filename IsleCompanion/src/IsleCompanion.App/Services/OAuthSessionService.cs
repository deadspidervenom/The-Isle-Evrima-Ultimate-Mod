using System.Collections.Concurrent;
using IsleCompanion.App.Models;

namespace IsleCompanion.App.Services;

/// <summary>
/// App-wide, single-source-of-truth login state for the Twitch/Google OAuth
/// logins used by Content Creator chat (see ContentCreatorViewerViewModel
/// and AccountInfoViewModel's new "Chat Logins" section).
///
/// fixes "login prompt still appears after
/// connecting" Before this, each ContentCreatorViewerViewModel instance (a
/// NEW one is created every single time a creator is opened — see
/// ContentCreatorsViewModel.OpenCreator, which throws the previous one away
/// entirely) independently called OAuthLoginService.TryRestoreSessionAsync
/// in its own constructor, starting from ShowLoginPrompt = true every time.
/// That meant: (1) a real network round-trip to refresh the token EVERY
/// time ANY creator was opened, even seconds after the last one worked
/// fine, (2) the prompt could visibly flash before that async call
/// resolved, and (3) if that ONE attempt hit any transient hiccup, the
/// prompt would show again despite a perfectly good session existing —
/// exactly the reported symptom. This service instead restores each
/// provider's session ONCE, at app startup (see InitializeAsync, called
/// from the composition root), keeps the result in memory, and gives every
/// viewer a synchronous IsLoggedIn check plus a Changed event so an
/// already-open viewer reacts immediately to a login/logout that happened
/// elsewhere (e.g. from the Account Info panel) — nothing re-derives "am I
/// logged in" from scratch per viewer anymore.
/// </summary>
public sealed class OAuthSessionService
{
    private readonly OAuthLoginService _oauth;
    private readonly ConcurrentDictionary<OAuthProvider, OAuthLoginResult> _sessions = new();

    /// <summary>
    /// Fires after a login/logout/startup-restore changes a provider's
    /// state (including a restore that ended in failure — see
    /// InitializeAsync — so anything that rendered "checking…" before init
    /// finished has a definite signal either way). May be raised from a
    /// background thread; subscribers that touch bound UI properties must
    /// only do so through an ObservableProperty setter (Avalonia marshals
    /// that automatically) rather than assuming this fires on the UI thread.
    /// </summary>
    public event Action<OAuthProvider>? Changed;

    public OAuthSessionService(OAuthLoginService oauth)
    {
        _oauth = oauth;
    }

    /// <summary>
    /// Call once, from the composition root, right after construction.
    /// Best-effort per provider — a failed/never-logged-in restore just
    /// leaves that provider logged out, same as not calling this at all.
    /// </summary>
    public async Task InitializeAsync(CancellationToken ct)
    {
        foreach (var provider in Enum.GetValues<OAuthProvider>())
        {
            try
            {
                var result = await _oauth.TryRestoreSessionAsync(provider, ct).ConfigureAwait(false);
                if (result.Success) _sessions[provider] = result;
            }
            catch (Exception ex)
            {
                AppLogger.Warn($"OAuthSessionService: startup restore failed for {provider}", ex);
            }
            finally
            {
                Changed?.Invoke(provider);
            }
        }
    }

    public bool IsLoggedIn(OAuthProvider provider) => _sessions.TryGetValue(provider, out var r) && r.Success;

    public string? AccessToken(OAuthProvider provider) => _sessions.TryGetValue(provider, out var r) ? r.AccessToken : null;

    public string? AccountId(OAuthProvider provider) => _sessions.TryGetValue(provider, out var r) ? r.AccountId : null;

    public string? DisplayName(OAuthProvider provider) => _sessions.TryGetValue(provider, out var r) ? r.DisplayName : null;

    /// <summary>Interactive login — opens the system browser, waits on the loopback callback. See OAuthLoginService.LoginAsync for the full flow.</summary>
    public async Task<OAuthLoginResult> LoginAsync(OAuthProvider provider, CancellationToken ct)
    {
        var result = await _oauth.LoginAsync(provider, ct).ConfigureAwait(false);
        if (result.Success) _sessions[provider] = result;
        else _sessions.TryRemove(provider, out _);
        Changed?.Invoke(provider);
        return result;
    }

    /// <summary>Clears the in-memory session AND the persisted refresh token (OAuthLoginService.Logout -> TokenStore.Clear), so a restart won't silently sign back in either.</summary>
    public void Logout(OAuthProvider provider)
    {
        _oauth.Logout(provider);
        _sessions.TryRemove(provider, out _);
        Changed?.Invoke(provider);
    }
}
