using System.Net;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using IsleCompanion.App.Models;

namespace IsleCompanion.App.Services;

/// <summary>
/// Replaces the old-step-2 "just open the creator's page in the
/// user's own browser and hope they sign in there" flow with a real OAuth
/// Authorization Code + PKCE login against the actual platform (Twitch or
/// Google/YouTube), for the login prompt shown from
/// ContentCreatorViewerViewModel.
///
/// PKCE for Google, but NOT Twitch — corrected. An earlier version of
/// this comment claimed Twitch's Authorization Code Grant Flow accepts a
/// PKCE exchange with no client secret, "same as Google." That was never
/// actually verified against Twitch's own docs and was wrong — confirmed
/// directly against dev.twitch.tv/docs/authentication/getting-tokens-oauth:
/// Twitch's Authorization Code Grant Flow lists client_secret as Required
/// for BOTH the initial code exchange and every subsequent refresh, with no
/// PKCE parameters accepted at all for that flow. The only Twitch flow that
/// is genuinely secretless for a "Public" client type is the Device Code
/// Grant Flow — a different, non-redirect flow entirely (shows the user a
/// code to enter on a separate page, no loopback listener involved) that
/// this app doesn't use. Since a real secret is unavoidable here either way
/// or Twitch sign-in stone-cold fails with "Invalid client credentials",
/// TwitchClientSecret below is a real value the same way GoogleClientSecret
/// already is — same "can't truly keep it confidential in a distributed
/// binary, but the platform requires it regardless" tradeoff Google's own
/// installed-app docs already describe (see below), just true for Twitch's
/// flow too now, not only Google's. PKCE (code_challenge/code_verifier) is
/// still real and still used for Google's exchange; it's just not a Twitch
/// concept for this flow, so BuildAuthorizeUrl's Twitch branch no longer
/// sends code_challenge, and ExchangeCodeAsync no longer sends
/// code_verifier for Twitch — see each of those for detail.
///
/// Why a loopback listener, not a fixed https redirect. Same reasoning
/// ContentCreatorViewerViewModel's own local wrapper server already uses for
/// Twitch's embed parent-domain check: an http://localhost:PORT/ redirect
/// needs no public hosting, no TLS cert, and no admin rights to bind
/// (verified — a different, unused port from that wrapper server's own
/// 58261, since the two can in principle be needed at the same moment).
/// Both Twitch and Google explicitly support loopback redirect URIs for
/// installed/native apps; "localhost" specifically (rather than the
/// literal 127.0.0.1) is what actually got accepted as a registered
/// redirect URI in testing — the redirect URI registered in each
/// provider's console MUST match this exact string, trailing slash
/// included: http://localhost:58270/callback/.
///
/// Why only one login at a time. Mirrors the existing
/// "never more than one ContentCreatorViewerViewModel alive at once" rule
/// this app already follows elsewhere (see that class's own doc comment) —
/// there is realistically only ever one login prompt visible at a time
/// anyway, but the semaphore below makes that an actual guarantee rather
/// than an assumption, since two overlapping logins would otherwise fight
/// over the same loopback port.
/// </summary>
public sealed class OAuthLoginService
{
    // ── Client IDs/secrets ──
    // Moved server-side, out of this app's own source. These
    // used to be hardcoded consts right here — which meant every copy of
    // this app (and every zip shared for troubleshooting help, this file
    // included) carried a real, working OAuth client secret in plain
    // sight, and every server operator who wanted Content Creator chat
    // sending had to obtain their own credentials and edit/recompile this
    // source themselves. Both are now server-operator-configured, in
    // companion.ini's own [oauth] section, and reach this app via
    // GET_SESSION_INFO the same way watch_heartbeat_interval_sec already
    // does — see ConnectionService's own doc comment on these four
    // properties, and mod_companion_config.h's doc comment on the
    // server-side trade-off (plaintext-on-this-protocol vs.
    // baked-into-distributed-source). Blank (ConnectionService's own
    // default) means that provider's chat-send is simply not configured
    // yet on this deployment — LoginAsync/TryRestoreSessionAsync fail
    // fast with a clear message rather than attempting a doomed OAuth
    // flow with an empty client_id.
    private string TwitchClientId => _connection.TwitchClientId;
    private string TwitchClientSecret => _connection.TwitchClientSecret;
    private string GoogleClientId => _connection.GoogleClientId;
    private string GoogleClientSecret => _connection.GoogleClientSecret;

    private bool IsConfigured(OAuthProvider provider) => provider == OAuthProvider.Twitch
        ? !string.IsNullOrEmpty(TwitchClientId) && !string.IsNullOrEmpty(TwitchClientSecret)
        : !string.IsNullOrEmpty(GoogleClientId) && !string.IsNullOrEmpty(GoogleClientSecret);

    // Arbitrary, high, loopback-only — deliberately different from
    // ContentCreatorViewerViewModel's own WrapperPort (58261) so a login
    // and an already-open embed wrapper never fight over the same port.
    private const int CallbackPort = 58270;
    private static readonly TimeSpan LoginTimeout = TimeSpan.FromMinutes(5);

    private readonly SemaphoreSlim _loginGate = new(1, 1);
    private readonly HttpClient _http = new();
    private readonly TokenStore _tokenStore;
    private readonly ConnectionService _connection;

    public OAuthLoginService(TokenStore tokenStore, ConnectionService connection)
    {
        _tokenStore = tokenStore;
        _connection = connection;
    }

    /// <summary>
    /// Drives one full login: opens the provider's real sign-in page in the
    /// user's own default browser (their actual credentials are only ever
    /// typed there, never inside this app — same guarantee the old
    /// browser-handoff flow made, just now with this app actually learning
    /// the outcome instead of firing-and-forgetting), waits for the
    /// redirect back, and exchanges the resulting code for a token.
    /// Never throws — every failure mode (user closes the browser tab
    /// without finishing, denies access, the exchange call fails, etc.)
    /// comes back as a non-Success OAuthLoginResult instead.
    /// </summary>
    public async Task<OAuthLoginResult> LoginAsync(OAuthProvider provider, CancellationToken ct)
    {
        if (!IsConfigured(provider))
        {
            return OAuthLoginResult.Failed(
                $"{(provider == OAuthProvider.Twitch ? "Twitch" : "Google")} sign-in isn't configured on this server yet " +
                "(ask the server operator to set companion.ini's [oauth] section).");
        }

        if (!await _loginGate.WaitAsync(TimeSpan.Zero, ct).ConfigureAwait(false))
            return OAuthLoginResult.Failed("A sign-in is already in progress.");

        HttpListener? listener = null;
        try
        {
            var codeVerifier = GenerateCodeVerifier();
            var codeChallenge = ComputeCodeChallenge(codeVerifier);
            var state = GenerateState();
            var redirectUri = $"http://localhost:{CallbackPort}/callback/";

            listener = new HttpListener();
            // "localhost" specifically (not the literal 127.0.0.1, and not
            // "+"/"*") — matches ContentCreatorViewerViewModel's own
            // WrapperPort listener, which already establishes that this
            // exact form needs no Windows URL-ACL/admin rights. Register
            // this SAME string (http://localhost:58270/callback/) as the
            // OAuth Redirect URL in both the Twitch and Google consoles —
            // it must match byte-for-byte, trailing slash included.
            listener.Prefixes.Add(redirectUri);
            listener.Start();

            var authorizeUrl = BuildAuthorizeUrl(provider, redirectUri, codeChallenge, state);

            try
            {
                System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(authorizeUrl) { UseShellExecute = true });
            }
            catch (Exception ex)
            {
                AppLogger.Warn("OAuthLoginService: could not open default browser for sign-in", ex);
                return OAuthLoginResult.Failed("Could not open your default browser.");
            }

            using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            timeoutCts.CancelAfter(LoginTimeout);

            var (code, error) = await WaitForCallbackAsync(listener, state, timeoutCts.Token).ConfigureAwait(false);
            if (error is not null) return OAuthLoginResult.Failed(error);
            if (code is null) return OAuthLoginResult.Failed("Sign-in timed out.");

            var exchanged = await ExchangeCodeAsync(provider, code, codeVerifier, redirectUri, ct).ConfigureAwait(false);
            if (exchanged is null) return OAuthLoginResult.Failed("Could not complete sign-in with the server.");

            // Best-effort only — see OAuthLoginResult's own doc comment for
            // why a failure here doesn't make the login itself a failure.
            string? displayName = null;
            string? accountId = null;
            try
            {
                (displayName, accountId) = await FetchAccountInfoAsync(provider, exchanged.AccessToken, ct).ConfigureAwait(false);
            }
            catch (Exception ex)
            {
                AppLogger.Warn("OAuthLoginService: signed in, but could not fetch account info", ex);
            }

            // Persist the refresh token (both providers give us one now —
            // see BuildAuthorizeUrl's Google branch/access_type=offline fix;
            // this null-check just stays defensive in case a provider ever
            // doesn't) so TryRestoreSessionAsync can silently sign back in
            // on the next launch instead of prompting again. Best-effort:
            // TokenStore itself never throws, so this can't turn a
            // successful login into a failed one.
            if (!string.IsNullOrEmpty(exchanged.RefreshToken))
                _tokenStore.Save(provider, exchanged.RefreshToken, accountId);

            return new OAuthLoginResult
            {
                Success = true,
                AccessToken = exchanged.AccessToken,
                RefreshToken = exchanged.RefreshToken,
                ExpiresAtUtc = exchanged.ExpiresIn is int secs ? DateTimeOffset.UtcNow.AddSeconds(secs) : null,
                DisplayName = displayName,
                AccountId = accountId,
            };
        }
        catch (OperationCanceledException)
        {
            return OAuthLoginResult.Failed("Sign-in was cancelled.");
        }
        catch (Exception ex)
        {
            AppLogger.Warn("OAuthLoginService.LoginAsync failed", ex);
            return OAuthLoginResult.Failed("Sign-in failed unexpectedly.");
        }
        finally
        {
            try { listener?.Stop(); listener?.Close(); } catch { /* already stopped/disposed */ }
            _loginGate.Release();
        }
    }

    private string BuildAuthorizeUrl(OAuthProvider provider, string redirectUri, string codeChallenge, string state)
    {
        string encodedRedirect = Uri.EscapeDataString(redirectUri);
        return provider switch
        {
            OAuthProvider.Twitch =>
                "https://id.twitch.tv/oauth2/authorize" +
                $"?client_id={TwitchClientId}" +
                $"&redirect_uri={encodedRedirect}" +
                "&response_type=code" +
                // user:write:chat added alongside the existing email scope —
                // required for the Helix "Send Chat Message" call used by
                // the embedded chat's send box (see ExchangeCodeAsync and
                // ContentCreatorViewerViewModel's SendChatMessageAsync).
                "&scope=" + Uri.EscapeDataString("user:read:email user:write:chat") +
                // Removed code_challenge/code_challenge_method. Twitch's
                // Authorization Code Grant Flow docs don't list PKCE
                // parameters as accepted for this endpoint at all — they
                // were silently ignored, not doing anything (the actual
                // required-but-missing piece was client_secret at the
                // TOKEN endpoint — see ExchangeCodeAsync). codeChallenge is
                // still computed/passed in for Google's sake, just unused
                // on this branch now.
                $"&state={state}",

            OAuthProvider.Google =>
                "https://accounts.google.com/o/oauth2/v2/auth" +
                $"?client_id={GoogleClientId}" +
                $"&redirect_uri={encodedRedirect}" +
                "&response_type=code" +
                // youtube.force-ssl added alongside the existing openid/
                // profile scopes — required for the Data API's
                // liveChatMessages.insert call used by the YouTube
                // Livestreams chat send box (see YoutubeChatService and
                // ContentCreatorViewerViewModel.HandleSendChatAsync).
                "&scope=" + Uri.EscapeDataString("openid profile https://www.googleapis.com/auth/youtube.force-ssl") +
                $"&state={state}" +
                $"&code_challenge={codeChallenge}" +
                "&code_challenge_method=S256" +
                // Google session never persisted. access_type
                // MUST be "offline" for Google to ever include a
                // refresh_token in the token response at all — "online"
                // (the previous value here) NEVER returns one, no matter
                // what else is set, which is exactly why TokenStore had
                // nothing to save and TryRestoreSessionAsync always failed
                // on the next launch. prompt=consent is additionally
                // required because Google only actually issues a
                // refresh_token on a user's FIRST-ever consent for this
                // client+scope combination; without forcing the consent
                // screen every time, anyone who had already granted consent
                // once before this fix shipped (or re-links after Logout)
                // would silently get a code exchange with no refresh_token
                // again, same broken symptom. Together these guarantee a
                // refresh_token comes back on every single login, not just
                // the very first one.
                "&access_type=offline" +
                "&prompt=consent",

            _ => throw new ArgumentOutOfRangeException(nameof(provider)),
        };
    }

    /// <summary>
    /// Blocks (asynchronously) until either a redirect with our expected
    /// state comes back, or timeoutToken fires. Returns (code, null) on
    /// success, (null, errorMessage) for anything else — a denied
    /// authorization, a state mismatch (possible CSRF / stale attempt,
    /// treated as a hard failure rather than silently accepted), or a
    /// malformed callback.
    /// </summary>
    private static async Task<(string? Code, string? Error)> WaitForCallbackAsync(HttpListener listener, string expectedState, CancellationToken timeoutToken)
    {
        HttpListenerContext context;
        try
        {
            var contextTask = listener.GetContextAsync();
            var completed = await Task.WhenAny(contextTask, Task.Delay(Timeout.Infinite, timeoutToken)).ConfigureAwait(false);
            if (completed != contextTask)
            {
                // Unobserved ObjectDisposedException. Timed out
                // or cancelled — contextTask itself is still pending (the
                // listener has no cancellable overload of GetContextAsync,
                // so there's no way to actually stop it here). LoginAsync's
                // finally block calls listener.Stop()/Close() right after
                // this method returns, which makes that still-pending
                // GetContextAsync fault with ObjectDisposedException once
                // it eventually unblocks. Nothing was ever awaiting/
                // observing contextTask past this point, so that fault
                // used to surface later as an unhandled
                // TaskScheduler.UnobservedTaskException from the GC
                // finalizer thread instead of here where it's expected and
                // harmless. Attaching a continuation that just touches
                // t.Exception marks it observed without blocking on it or
                // throwing — the real (null, null)/"timed out" result
                // below is unaffected either way.
                _ = contextTask.ContinueWith(
                    t => _ = t.Exception,
                    CancellationToken.None,
                    TaskContinuationOptions.OnlyOnFaulted | TaskContinuationOptions.ExecuteSynchronously,
                    TaskScheduler.Default);
                return (null, null); // timed out — caller reports "timed out"
            }
            context = await contextTask.ConfigureAwait(false);
        }
        catch (Exception) when (timeoutToken.IsCancellationRequested)
        {
            return (null, null);
        }

        var query = context.Request.QueryString;
        string? code = query["code"];
        string? state = query["state"];
        string? providerError = query["error"];
        string? providerErrorDescription = query["error_description"];

        bool ok = providerError is null && code is not null && state == expectedState;

        // Deliberately does NOT log the code itself (short-lived and
        // single-use, but still a credential-adjacent value) — everything
        // else here is safe, non-sensitive diagnostic detail, and this is
        // the only place that ever sees the raw callback query string.
        if (!ok)
        {
            AppLogger.Warn("OAuthLoginService: callback rejected — " +
                $"hasError={providerError is not null} error={providerError ?? "(none)"} " +
                $"errorDescription={providerErrorDescription ?? "(none)"} " +
                $"hasCode={code is not null} stateMatched={state == expectedState}");
        }

        string responseHtml = ok
            ? "<html><body style=\"font-family:sans-serif\">Signed in — you can close this window.</body></html>"
            : "<html><body style=\"font-family:sans-serif\">Sign-in did not complete — you can close this window and try again.</body></html>";

        try
        {
            var bytes = Encoding.UTF8.GetBytes(responseHtml);
            context.Response.ContentType = "text/html; charset=utf-8";
            context.Response.ContentLength64 = bytes.Length;
            await context.Response.OutputStream.WriteAsync(bytes).ConfigureAwait(false);
            context.Response.OutputStream.Close();
        }
        catch
        {
            // Browser tab closed before we could respond — the login
            // outcome below is unaffected either way.
        }

        if (providerError is not null)
        {
            return (null, string.IsNullOrEmpty(providerErrorDescription)
                ? $"Sign-in was denied ({providerError})."
                : $"Sign-in was denied ({providerError}: {providerErrorDescription}).");
        }
        if (code is null || state != expectedState) return (null, "Sign-in response was invalid.");
        return (code, null);
    }

    private sealed record ExchangedToken(string AccessToken, string? RefreshToken, int? ExpiresIn);

    private Task<ExchangedToken?> ExchangeCodeAsync(OAuthProvider provider, string code, string codeVerifier, string redirectUri, CancellationToken ct)
    {
        var form = new Dictionary<string, string>
        {
            ["client_id"] = provider == OAuthProvider.Twitch ? TwitchClientId : GoogleClientId,
            ["code"] = code,
            ["grant_type"] = "authorization_code",
            ["redirect_uri"] = redirectUri,
        };

        if (provider == OAuthProvider.Google)
        {
            // See this class's own doc comment — Google's installed-app
            // docs require a client_secret here even for a "public" desktop
            // client type; PKCE (code_verifier) is genuinely supported and
            // used alongside it.
            form["code_verifier"] = codeVerifier;
            if (!string.IsNullOrEmpty(GoogleClientSecret))
                form["client_secret"] = GoogleClientSecret;
        }
        else
        {
            // "Invalid client credentials" 400. Confirmed
            // against Twitch's own current docs
            // (dev.twitch.tv/docs/authentication/getting-tokens-oauth):
            // the Authorization Code Grant Flow's token exchange ALWAYS
            // requires client_secret — every parameter table for it lists
            // client_secret as Required, with no PKCE/secretless variant
            // documented anywhere for this flow. The "Public" vs
            // "Confidential" Client Type distinction in the dev console
            // only actually matters for the Device Code Grant Flow (a
            // completely different, non-redirect flow) — it does NOT make
            // Authorization Code Grant Flow secretless the way this code
            // previously assumed. code_verifier/code_challenge were
            // therefore never doing anything useful here either (Twitch's
            // docs don't list them as accepted parameters for this flow at
            // all) — dropped rather than kept as dead weight; see
            // BuildAuthorizeUrl's Twitch branch for the matching removal
            // of code_challenge from the /authorize request.
            //
            // TwitchClientSecret must be generated from the dev console:
            // Applications → Isle Companion → switch Client Type to
            // Confidential → New Secret → paste the value into the
            // constant above. Confidential is required to reveal that
            // button at all; Public apps have nowhere to generate one.
            if (string.IsNullOrEmpty(TwitchClientSecret))
            {
                AppLogger.Warn("OAuthLoginService: TwitchClientSecret is not set — Twitch sign-in will fail with \"Invalid client credentials\" until one is generated (Confidential client type) and added.");
            }
            form["client_secret"] = TwitchClientSecret;
        }

        return PostTokenRequestAsync(provider, form, ct);
    }

    /// <summary>
    /// Refresh-token grant — same token endpoint, no browser/PKCE needed.
    /// Used only by TryRestoreSessionAsync. Twitch rotates the refresh
    /// token on every use (the old one stops working), so the caller must
    /// always persist whatever RefreshToken comes back here, not reuse the
    /// one it started with.
    /// </summary>
    private Task<ExchangedToken?> RefreshTokenGrantAsync(OAuthProvider provider, string refreshToken, CancellationToken ct)
    {
        var form = new Dictionary<string, string>
        {
            ["client_id"] = provider == OAuthProvider.Twitch ? TwitchClientId : GoogleClientId,
            ["grant_type"] = "refresh_token",
            ["refresh_token"] = refreshToken,
        };
        if (provider == OAuthProvider.Google && !string.IsNullOrEmpty(GoogleClientSecret))
            form["client_secret"] = GoogleClientSecret;
        else if (provider == OAuthProvider.Twitch)
            form["client_secret"] = TwitchClientSecret; // see ExchangeCodeAsync's doc comment — required here too, per Twitch's own Refreshing Access Tokens docs

        return PostTokenRequestAsync(provider, form, ct);
    }

    private async Task<ExchangedToken?> PostTokenRequestAsync(OAuthProvider provider, Dictionary<string, string> form, CancellationToken ct)
    {
        string tokenEndpoint = provider == OAuthProvider.Twitch
            ? "https://id.twitch.tv/oauth2/token"
            : "https://oauth2.googleapis.com/token";

        using var response = await _http.PostAsync(tokenEndpoint, new FormUrlEncodedContent(form), ct).ConfigureAwait(false);
        var body = await response.Content.ReadAsStringAsync(ct).ConfigureAwait(false);
        if (!response.IsSuccessStatusCode)
        {
            AppLogger.Warn($"OAuthLoginService: token request failed for {provider} ({(int)response.StatusCode}) — {body}");
            return null;
        }

        using var doc = JsonDocument.Parse(body);
        var root = doc.RootElement;
        if (!root.TryGetProperty("access_token", out var tokenEl) || tokenEl.GetString() is not string accessToken)
            return null;

        string? refreshToken = root.TryGetProperty("refresh_token", out var rtEl) ? rtEl.GetString() : null;
        int? expiresIn = root.TryGetProperty("expires_in", out var expEl) && expEl.TryGetInt32(out var secs) ? secs : null;

        return new ExchangedToken(accessToken, refreshToken, expiresIn);
    }

    /// <summary>
    /// Best-effort only — see OAuthLoginResult's own doc comment. Twitch
    /// needs the Client-Id header on Helix calls in addition to the bearer
    /// token; Google's userinfo endpoint just needs the bearer token.
    /// </summary>
    private async Task<(string? DisplayName, string? AccountId)> FetchAccountInfoAsync(OAuthProvider provider, string accessToken, CancellationToken ct)
    {
        using var request = new HttpRequestMessage(HttpMethod.Get, provider == OAuthProvider.Twitch
            ? "https://api.twitch.tv/helix/users"
            : "https://openidconnect.googleapis.com/v1/userinfo");
        request.Headers.Authorization = new System.Net.Http.Headers.AuthenticationHeaderValue("Bearer", accessToken);
        if (provider == OAuthProvider.Twitch)
            request.Headers.Add("Client-Id", TwitchClientId);

        using var response = await _http.SendAsync(request, ct).ConfigureAwait(false);
        if (!response.IsSuccessStatusCode) return (null, null);

        var body = await response.Content.ReadAsStringAsync(ct).ConfigureAwait(false);
        using var doc = JsonDocument.Parse(body);

        if (provider == OAuthProvider.Twitch)
        {
            var data = doc.RootElement.TryGetProperty("data", out var arr) && arr.GetArrayLength() > 0 ? arr[0] : default;
            if (data.ValueKind != JsonValueKind.Object) return (null, null);
            string? name = data.TryGetProperty("display_name", out var n) ? n.GetString() : null;
            string? id = data.TryGetProperty("id", out var i) ? i.GetString() : null;
            return (name, id);
        }

        string? googleName = doc.RootElement.TryGetProperty("name", out var gn) ? gn.GetString() : null;
        // Unlike Twitch's Send Chat Message (which needs sender_id, the
        // signed-in user's own id), YouTube's liveChatMessages.insert only
        // needs the liveChatId (video-scoped) and the bearer token itself —
        // no per-user id is required, so Google's AccountId genuinely isn't
        // needed by anything today.
        return (googleName, null);
    }

    /// <summary>
    /// Called once at app/panel startup, before ever showing a login
    /// prompt. Looks for a refresh token TokenStore saved from a previous
    /// interactive login and, if found, exchanges it for a fresh access
    /// token with no browser involved. Returns a non-Success result (never
    /// throws) if there's nothing stored or the stored token no longer
    /// works (revoked by the user on Twitch's end, expired past its
    /// refresh window, etc.) — the caller's normal fallback is simply to
    /// show the interactive login prompt as it already does today.
    /// </summary>
    public async Task<OAuthLoginResult> TryRestoreSessionAsync(OAuthProvider provider, CancellationToken ct)
    {
        if (!IsConfigured(provider)) return OAuthLoginResult.Failed("Not configured on this server.");

        var stored = _tokenStore.TryLoad(provider);
        if (stored is null) return OAuthLoginResult.Failed("No saved session.");

        var exchanged = await RefreshTokenGrantAsync(provider, stored.Value.RefreshToken, ct).ConfigureAwait(false);
        if (exchanged is null)
        {
            // Stored token is dead (revoked/expired) — clear it so we don't
            // keep retrying a refresh that will never succeed.
            _tokenStore.Clear(provider);
            return OAuthLoginResult.Failed("Saved session could not be renewed.");
        }

        string? displayName = null;
        string? accountId = stored.Value.AccountId;
        try
        {
            (displayName, var freshAccountId) = await FetchAccountInfoAsync(provider, exchanged.AccessToken, ct).ConfigureAwait(false);
            if (!string.IsNullOrEmpty(freshAccountId)) accountId = freshAccountId;
        }
        catch (Exception ex)
        {
            AppLogger.Warn("OAuthLoginService: restored session, but could not refresh account info", ex);
        }

        // Twitch rotates refresh tokens on every use — persist whatever came
        // back (falling back to the one we started with if this provider
        // doesn't rotate) so the NEXT restore doesn't fail on a dead token.
        _tokenStore.Save(provider, exchanged.RefreshToken ?? stored.Value.RefreshToken, accountId);

        return new OAuthLoginResult
        {
            Success = true,
            AccessToken = exchanged.AccessToken,
            RefreshToken = exchanged.RefreshToken ?? stored.Value.RefreshToken,
            ExpiresAtUtc = exchanged.ExpiresIn is int secs ? DateTimeOffset.UtcNow.AddSeconds(secs) : null,
            DisplayName = displayName,
            AccountId = accountId,
            WasRestored = true,
        };
    }

    /// <summary>Forgets any saved session for this provider — call from a "sign out" action if/when one is added to the UI.</summary>
    public void Logout(OAuthProvider provider) => _tokenStore.Clear(provider);

    private static string GenerateCodeVerifier()
    {
        var bytes = RandomNumberGenerator.GetBytes(32);
        return Base64UrlEncode(bytes);
    }

    private static string ComputeCodeChallenge(string codeVerifier)
    {
        var hash = SHA256.HashData(Encoding.ASCII.GetBytes(codeVerifier));
        return Base64UrlEncode(hash);
    }

    private static string GenerateState() => Base64UrlEncode(RandomNumberGenerator.GetBytes(16));

    private static string Base64UrlEncode(byte[] bytes) =>
        Convert.ToBase64String(bytes).TrimEnd('=').Replace('+', '-').Replace('/', '_');
}
