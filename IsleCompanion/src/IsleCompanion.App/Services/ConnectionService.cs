using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Net.Sockets;
using System.Text;
using System.Text.Encodings.Web;
using System.Text.Json;
using System.Text.Json.Nodes;
using IsleCompanion.App.Models;

namespace IsleCompanion.App.Services;

/// <summary>
/// Owns the single persistent TCP connection to version.dll's Companion
/// server (mod_companion_server.cpp), speaking the NDJSON protocol
/// described: one JSON object per line, "\n"-delimited,
/// commands carry "cmd"+"reqId", responses echo "reqId", pushes carry
/// "push" instead.
///
/// Connects to <see cref="CompanionEndpoint"/> — hardcoded, never read from
/// settings.ini or any UI field.
///
/// Reconnect loop with backoff, request/response correlation via reqId,
/// and a Pushed event for server-initiated lines (live log/chat, etc).
/// Mirrors plg_tcp_client.cpp's threading model in spirit (background
/// task owns the socket; callers never touch Sockets directly) but
/// implemented with async/await instead of a dedicated OS thread, since
/// this is C#/Avalonia rather than the native plugin.
/// </summary>
public sealed class ConnectionService : IAsyncDisposable
{
    // See SendAsync's own remarks — avoids JsonNode's default HTML-safe
    // \uXXXX escaping of '&', '<', '>', etc. for this private wire
    // protocol, since the C++ server's own JSON parser doesn't decode
    // those escapes back.
    private static readonly JsonSerializerOptions RelaxedJsonOptions = new()
    {
        Encoder = JavaScriptEncoder.UnsafeRelaxedJsonEscaping,
    };

    private readonly CancellationTokenSource _lifetimeCts = new();
    private readonly ConcurrentDictionary<string, TaskCompletionSource<CompanionResponse>> _pending = new();

    private TcpClient? _tcp;
    private StreamWriter? _writer;
    private Task? _loopTask;

    private int _reconnectDelayMs = 1000;
    private const int MaxReconnectDelayMs = 15000;

    public ConnectionState State { get; private set; } = ConnectionState.Disconnected;

    public event Action<ConnectionState>? StateChanged;
    public event Action<CompanionPush>? Pushed;
    // Fired at the end of every successful GetSessionInfoAsync
    // call, after Features has been updated (whether or not any individual
    // value actually changed — a bool-dictionary comparison isn't worth
    // it here, and PanelViewModelBase.ApplyFeatureState is cheap).
    // MainWindowViewModel subscribes to re-apply every panel's visibility.
    // Deliberately its own event rather than piggybacking on
    // AccountInfoViewModel's IsAdmin PropertyChanged (which MainWindowViewModel
    // already subscribes to for a similar purpose) — that event only
    // fires when IsAdmin's VALUE changes, so a feature toggled server-side
    // without touching admin status would never trigger it.
    public event Action? FeaturesChanged;

    /// <summary>Starts the background connect/reconnect loop. Safe to call once.</summary>
    public void Start()
    {
        if (_loopTask is not null) return;
        AppLogger.Info($"ConnectionService starting — target {CompanionEndpoint.Host}:{CompanionEndpoint.Port}");
        _loopTask = Task.Run(() => RunLoopAsync(_lifetimeCts.Token));
    }

    /// <summary>
    /// Cancels the connect/reconnect loop and closes the socket immediately,
    /// synchronously, with no awaiting. This exists specifically so app
    /// shutdown (App.axaml.cs's ShutdownRequested handler) never blocks the
    /// UI thread waiting on this — see DisposeAsync's remarks for why that
    /// previously left the process running invisibly after the window
    /// closed.
    /// </summary>
    public void Stop()
    {
        _lifetimeCts.Cancel();
        try { _tcp?.Close(); } catch { /* already closing/closed */ }
    }

    private void SetState(ConnectionState s)
    {
        if (State != s)
            AppLogger.Info($"Connection state: {State} -> {s}");
        State = s;
        StateChanged?.Invoke(s);
    }

    private async Task RunLoopAsync(CancellationToken ct)
    {
        while (!ct.IsCancellationRequested)
        {
            try
            {
                SetState(ConnectionState.Connecting);

                using var tcp = new TcpClient();
                var connectTask = tcp.ConnectAsync(CompanionEndpoint.Host, CompanionEndpoint.Port, ct).AsTask();
                var timeoutTask = Task.Delay(5000, ct);
                var completed = await Task.WhenAny(connectTask, timeoutTask).ConfigureAwait(false);

                // Observe connectTask's exception rather than stepping
                // over it.
                //
                // WhenAny returns as soon as the connect FAULTS — a refused
                // connection completes it immediately — and the old code
                // then threw its own TimeoutException without ever touching
                // connectTask.Exception. That left a faulted task nobody had
                // observed, so the finalizer rethrew it later as
                // TaskScheduler.UnobservedTaskException: a SocketException
                // 10061 appearing minutes after the fact, attached to
                // nothing, while the real event was just "the server is
                // down".
                //
                // Awaiting it rethrows the real SocketException here, where
                // the retry loop already handles it and logs it against the
                // attempt that caused it.
                if (completed == connectTask)
                {
                    await connectTask.ConfigureAwait(false);   // rethrows the actual failure
                    if (!tcp.Connected) throw new IOException("Connect completed but the socket isn't open");
                }
                else
                {
                    // Genuine timeout. connectTask is still running and may
                    // fault later with nobody waiting, so its exception is
                    // discarded explicitly instead of being left to the
                    // finalizer.
                    _ = connectTask.ContinueWith(static t => _ = t.Exception,
                        TaskContinuationOptions.OnlyOnFaulted);
                    throw new TimeoutException("Connect timed out");
                }

                _tcp = tcp;
                _reconnectDelayMs = 1000; // reset backoff on success
                AppLogger.Info($"Connected to {CompanionEndpoint.Host}:{CompanionEndpoint.Port}");

                using var stream = tcp.GetStream();
                using var reader = new StreamReader(stream, Encoding.UTF8);
                using var writer = new StreamWriter(stream, new UTF8Encoding(false)) { AutoFlush = true, NewLine = "\n" };
                _writer = writer;

                SetState(ConnectionState.Connected);

                var heartbeatTask = HeartbeatLoopAsync(ct);

                while (!ct.IsCancellationRequested)
                {
                    var line = await reader.ReadLineAsync(ct).ConfigureAwait(false);
                    if (line is null) break; // peer closed
                    if (line.Length == 0) continue;

                    HandleIncomingLine(line);
                }

                await heartbeatTask.WaitAsync(TimeSpan.FromMilliseconds(500)).ContinueWith(_ => { }).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                break;
            }
            catch (Exception ex)
            {
                // Any socket/protocol error — fall through to reconnect
                // below. Not fatal (the reconnect loop handles it), but
                // worth a WARN line so a persistently-failing connection is
                // visible in the log instead of just "stuck reconnecting".
                AppLogger.Warn("Connection loop error — will retry", ex);
            }
            finally
            {
                _writer = null;
                _tcp = null;
                FailAllPending("connection lost");
            }

            if (ct.IsCancellationRequested) break;

            SetState(ConnectionState.Reconnecting);
            try
            {
                await Task.Delay(_reconnectDelayMs, ct).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                break;
            }
            _reconnectDelayMs = Math.Min(_reconnectDelayMs * 2, MaxReconnectDelayMs);
        }

        SetState(ConnectionState.Disconnected);
    }

    private async Task HeartbeatLoopAsync(CancellationToken ct)
    {
        try
        {
            while (!ct.IsCancellationRequested && _writer is not null)
            {
                await Task.Delay(10_000, ct).ConfigureAwait(false);
                try
                {
                    await SendAsync("HEARTBEAT", null, ct).WaitAsync(TimeSpan.FromSeconds(5), ct).ConfigureAwait(false);
                }
                catch
                {
                    // A failed heartbeat will surface via the main read loop
                    // throwing/closing shortly after — nothing extra to do here.
                }
            }
        }
        catch (OperationCanceledException)
        {
            // normal shutdown
        }
    }

    private void HandleIncomingLine(string line)
    {
        JsonNode? node;
        try
        {
            node = JsonNode.Parse(line);
        }
        catch (JsonException)
        {
            return; // malformed line — matches server's own "drop silently" convention
        }

        if (node is not JsonObject obj) return;

        var rawReqId = obj["reqId"]?.GetValue<string>();
        var pushType = obj["push"]?.GetValue<string>();

        if (!string.IsNullOrEmpty(rawReqId) && obj.ContainsKey("ok"))
        {
            var resp = new CompanionResponse
            {
                ReqId = rawReqId,
                Ok = obj["ok"]!.GetValue<bool>(),
                Error = obj["error"]?.GetValue<string>(),
                Data = obj["data"] as JsonObject,
            };

            if (_pending.TryRemove(rawReqId, out var tcs))
                tcs.TrySetResult(resp);
            return;
        }

        if (!string.IsNullOrEmpty(pushType))
        {
            Pushed?.Invoke(new CompanionPush { Push = pushType, Raw = obj });
        }
    }

    private void FailAllPending(string reason)
    {
        foreach (var kv in _pending)
        {
            if (_pending.TryRemove(kv.Key, out var tcs))
                tcs.TrySetException(new IOException(reason));
        }
    }

    /// <summary>
    /// Sends a command and returns the eventual correlated response. Throws
    /// if the socket isn't currently writable or the request times out.
    /// </summary>
    /// <summary>Serialises socket writes. See the comment in SendAsync.</summary>
    private readonly SemaphoreSlim _writeGate = new(1, 1);

    public async Task<CompanionResponse> SendAsync(string cmd, JsonObject? args, CancellationToken ct = default, TimeSpan? timeout = null)
    {
        var writer = _writer ?? throw new InvalidOperationException("Not connected");

        var reqId = Guid.NewGuid().ToString("N")[..12];
        var payload = args is null ? new JsonObject() : (JsonObject)args.DeepClone();
        payload["cmd"] = cmd;
        payload["reqId"] = reqId;

        var tcs = new TaskCompletionSource<CompanionResponse>(TaskCreationOptions.RunContinuationsAsynchronously);
        _pending[reqId] = tcs;

        // Relaxed escaping: JsonNode.ToJsonString()'s default encoder
        // HTML/XSS-escapes '&', '<', '>', quotes, etc. as \uXXXX — sensible
        // for JSON headed into a browser, meaningless for this private TCP
        // line protocol between our own client and server. Left on
        // default, every YouTube playlist link (which routinely contains
        // '&list=...') gets sent as "...\u0026list=..." — and the C++
        // server's hand-rolled parser (mod_companion_json.h's
        // ParseStringLiteral) only handles \" \\ \/ \n \t, passing any
        // \uXXXX straight through as literal backslash-u-0-0-2-6 text
        // instead of decoding it, so it lands in the saved .ini file
        // exactly like that. UnsafeRelaxedJsonEscaping only leaves the
        // JSON-structural characters (", \, control chars) escaped, which
        // is all this protocol's own parser understands anyway — "Unsafe"
        // here refers to browser/HTML embedding, not applicable to a raw
        // socket line.
        var json = payload.ToJsonString(RelaxedJsonOptions);

        // StreamWriter.WriteLineAsync is not thread-safe, and this is
        // called from several places at once — the heartbeat timer, panel
        // refreshes, and user actions all share one socket. Two overlapping
        // writes interleave mid-string and the server receives spliced
        // garbage: it logged `malformed NDJSON line (len=27, starts:
        // NS","reqId":"...")`, which is the tail of a GET_MAP_ZONES line
        // that another write cut in half.
        //
        // The gate covers the WRITE ONLY, not the wait for the response.
        // Holding it across the round trip would serialise every request
        // behind the slowest one and deadlock the moment a handler waited
        // on another call. The pending-response entry is registered above,
        // before the write, so a reply cannot arrive unmatched.
        await _writeGate.WaitAsync(ct).ConfigureAwait(false);
        try
        {
            await writer.WriteLineAsync(json.AsMemory(), ct).ConfigureAwait(false);
        }
        finally
        {
            _writeGate.Release();
        }

        using var timeoutCts = new CancellationTokenSource(timeout ?? TimeSpan.FromSeconds(10));
        using var linked = CancellationTokenSource.CreateLinkedTokenSource(ct, timeoutCts.Token);
        await using var reg = linked.Token.Register(() => tcs.TrySetCanceled());

        return await tcs.Task.ConfigureAwait(false);
    }

    /// <summary>
    /// Called once the correlated AUTH response arrives, so connection
    /// state (and thus every panel bound to it) reflects
    /// Authenticated/AuthRejected rather than staying stuck on the generic
    /// "Connected" state after the handshake completes.
    /// </summary>
    public void ReportAuthResult(bool ok)
    {
        AppLogger.Info(ok ? "AUTH accepted by server." : "AUTH rejected by server.");
        SetState(ok ? ConnectionState.Authenticated : ConnectionState.AuthRejected);
    }

    /// <summary>
    /// AUTH with whichever hash the credential file currently
    /// designates as active, plus the other hash if present,
    /// so the server can accept via either without the client needing to
    /// guess which one is authoritative server-side. Only ever called with
    /// a resolved (non-empty) steamId64 — see MainWindowViewModel's link
    /// sequencing, which resolves identity via GetMyHashAsync first for a
    /// brand-new install rather than calling this blind.
    /// </summary>
    public async Task<CompanionResponse> AuthAsync(string steamId64, string mumbleHash, string machineHash, CancellationToken ct = default)
    {
        var args = new JsonObject
        {
            ["steamId"] = steamId64,
            ["mumbleHash"] = mumbleHash,
            ["machineHash"] = machineHash,
        };
        var resp = await SendAsync("AUTH", args, ct).ConfigureAwait(false);
        ReportAuthResult(resp.Ok);
        return resp;
    }

    /// <summary>
    /// The "IP link -> trade credentials" step: hands the server our own
    /// always-computed machine hash so it can bootstrap a credential
    /// record the moment it resolves our SteamID via IP (see
    /// mod_companion_server.cpp's handleGetMyHash /
    /// CompanionCredentialStore::BootstrapFromIpLink). The response tells
    /// us our steamId (if resolved yet), our mumble hash (if the server
    /// already has one on file), and which of the two hashes is currently
    /// authoritative — never guessed client-side.
    /// </summary>
    public Task<CompanionResponse> GetMyHashAsync(string machineHash, CancellationToken ct = default) =>
        SendAsync("GET_MY_HASH", new JsonObject { ["machineHash"] = machineHash }, ct);

    /// <summary>
    /// The server's actual configured WATCH_HEARTBEAT cadence
    /// (companion.ini's [points].watch_heartbeat_interval_sec), learned
    /// from the most recent GET_SESSION_INFO response. Defaults to 60
    /// (matching that setting's own server-side default) until the first
    /// successful response updates it, so a viewer opened before the
    /// first GET_SESSION_INFO call still uses a sane value. Kept here
    /// (connection-level) rather than on any one ViewModel — multiple
    /// Content Creator viewers over a session's lifetime should all see
    /// the same, currently-known value without each needing their own
    /// copy, and this is naturally refreshed by the same GET_SESSION_INFO
    /// call AccountInfoViewModel already makes on every (re)authentication.
    /// </summary>
    public int WatchHeartbeatIntervalSec { get; private set; } = 60;

    /// <summary>
    /// [New] — Twitch/Google OAuth app credentials, now owned by the
    /// SERVER OPERATOR's own companion.ini ([oauth] section) rather than
    /// hardcoded in this app's own source — see
    /// mod_companion_config.h's doc comment for the full reasoning
    /// (mainly: a real secret sitting in distributed/shared source is a
    /// meaningfully worse exposure than one scoped to players who connect
    /// to one specific operator's server, and rotatable by that operator
    /// without a new app build). Empty strings (this property's default,
    /// and companion.ini's own default) mean that provider's chat-send
    /// simply isn't configured yet — see OAuthLoginService/TwitchChatService
    /// for how each one treats a blank client id as "unavailable" rather
    /// than an error.
    /// </summary>
    public string TwitchClientId { get; private set; } = string.Empty;
    public string TwitchClientSecret { get; private set; } = string.Empty;
    public string GoogleClientId { get; private set; } = string.Empty;
    public string GoogleClientSecret { get; private set; } = string.Empty;

    /// <summary>
    /// [New] A plain Google API key — NOT the OAuth app above, a much
    /// simpler credential needing no consent screen or per-viewer sign-in.
    /// Used for the Data API's read-only lookups (resolving a livestream's
    /// live chat id, listing a playlist's videos) that don't need to act as
    /// any particular viewer — see YoutubeChatService's own doc comment.
    /// Sending an actual chat message still needs a real signed-in
    /// viewer's OAuth token regardless; this key can't do that. Empty
    /// (this property's default) means those two lookups fall back to
    /// using the viewer's own OAuth token instead, same as before this
    /// existed.
    /// </summary>
    public string YoutubeApiKey { get; private set; } = string.Empty;

    /// <summary>
    /// [Correction] — "show" (party/species) is a
    /// server-side decision, not the client's to make. MapViewModel hides
    /// whichever mode a server has turned off, but GET_LIVE_MAP_POSITIONS
    /// enforces this independently regardless of what gets sent — these
    /// two properties only drive what the UI *offers*, same "learned from
    /// GET_SESSION_INFO, defaults true until the first response" shape as
    /// WatchHeartbeatIntervalSec above.
    /// </summary>
    public bool MapPartyModeEnabled { get; private set; } = true;
    public bool MapSpeciesModeEnabled { get; private set; } = true;

    // Every server FeatureId's resolved on/off state, keyed
    // by name (mod_features.h's FeatureName(), e.g. "DinoStorage") — from
    // GET_SESSION_INFO's "features" object (mod_features.h's
    // BuildFeaturesJson). PanelViewModelBase.ApplyFeatureState reads this
    // to decide panel visibility; see MainWindowViewModel for where that
    // gets called after each GetSessionInfoAsync. Empty (not null) until
    // the first successful response, so an early ApplyFeatureState call
    // against an empty dictionary fails OPEN (TryGetValue misses ->
    // defaults enabled) rather than hiding everything before the first
    // session-info round trip completes.
    public IReadOnlyDictionary<string, bool> Features { get; private set; } =
        new Dictionary<string, bool>();

    /// <summary>
    /// How often the map panel should re-request positions, in milliseconds,
    /// from the server's [map] refresh_interval_ms. 0 means the server didn't
    /// send it (older build) and the client's own default applies.
    /// </summary>
    public int MapRefreshIntervalMs { get; private set; }

    /// <summary>
    /// Whether the linked account is a server admin. Set by
    /// MainWindowViewModel from the same AUTH/account-info result that
    /// drives IsAdminSession there, and mirrored here so panel view models
    /// can read it without taking a dependency on the main window.
    /// Presentation only — nothing security-relevant keys off it.
    /// </summary>
    public bool IsAdminSession { get; set; }

    // [Map calibration] Server-authoritative bounds, refreshed from
    // GET_SESSION_INFO. MapCalRevision is what the client compares against
    // its cached copy to decide whether to re-download; the values are only
    // meaningful once MapCalRevision has been seen at least once.
    public double MapCalMinX { get; private set; }
    public double MapCalMaxX { get; private set; }
    public double MapCalMinY { get; private set; }
    public double MapCalMaxY { get; private set; }
    public int MapCalRevision { get; private set; } = -1; // -1 = never received
    /// <summary>[Multi-point] The server's full affine, or null when its calibration is bounds-only (older server, or after a reset).</summary>
    public MapAffine? MapCalAffine { get; private set; }
    /// <summary>[Multi-point] The readings behind that affine (admin tooling).</summary>
    public IReadOnlyList<MapCalPoint> MapCalPoints { get; private set; } = Array.Empty<MapCalPoint>();

    /// <summary>The server's custom prime condition 6, refreshed with every session info.</summary>
    public CustomPrimeInfo CustomPrime { get; private set; } = CustomPrimeInfo.Disabled;

    /// <summary>
    /// Admin: replaces the server's Custom Zones. <paramref name="zonesJson"/> is a JSON array text;
    /// <paramref name="required"/> is how many a player must visit (0 = all).
    /// </summary>
    public Task<CompanionResponse> SetCustomZonesAsync(string zonesJson, int required, CancellationToken ct = default) =>
        SendAsync("ADMIN_SET_CUSTOM_ZONES", new JsonObject { ["zones"] = zonesJson, ["required"] = required }, ct);

    public async Task<CompanionResponse> GetSessionInfoAsync(CancellationToken ct = default)
    {
        var resp = await SendAsync("GET_SESSION_INFO", null, ct).ConfigureAwait(false);
        var interval = resp.Data?["watchHeartbeatIntervalSec"]?.GetValue<int>();
        if (interval is > 0) WatchHeartbeatIntervalSec = interval.Value;

        // Each field individually, not all-or-nothing — an operator may
        // have only set up one provider (e.g. Twitch but not YouTube yet).
        TwitchClientId = resp.Data?["twitchClientId"]?.GetValue<string>() ?? TwitchClientId;
        TwitchClientSecret = resp.Data?["twitchClientSecret"]?.GetValue<string>() ?? TwitchClientSecret;
        GoogleClientId = resp.Data?["googleClientId"]?.GetValue<string>() ?? GoogleClientId;
        GoogleClientSecret = resp.Data?["googleClientSecret"]?.GetValue<string>() ?? GoogleClientSecret;
        YoutubeApiKey = resp.Data?["youtubeApiKey"]?.GetValue<string>() ?? YoutubeApiKey;
        MapPartyModeEnabled = resp.Data?["mapPartyModeEnabled"]?.GetValue<bool>() ?? MapPartyModeEnabled;
        MapSpeciesModeEnabled = resp.Data?["mapSpeciesModeEnabled"]?.GetValue<bool>() ?? MapSpeciesModeEnabled;
        MapRefreshIntervalMs = resp.Data?["mapRefreshIntervalMs"]?.GetValue<int>() ?? MapRefreshIntervalMs;

        if (resp.Data?["features"] is JsonObject featuresObj)
        {
            var features = new Dictionary<string, bool>(featuresObj.Count);
            foreach (var kv in featuresObj)
            {
                if (kv.Value is not null) features[kv.Key] = kv.Value.GetValue<bool>();
            }
            Features = features;
        }
        // else: older server build that predates this field — Features
        // stays whatever it already was (empty on the very first call),
        // and PanelViewModelBase.ApplyFeatureState's own fail-open
        // TryGetValue miss means every panel just stays visible, same as
        // before this feature existed.

        if (resp.Data?["mapCal"] is JsonObject cal)
        {
            MapCalMinX = cal["minX"]?.GetValue<double>() ?? MapCalMinX;
            MapCalMaxX = cal["maxX"]?.GetValue<double>() ?? MapCalMaxX;
            MapCalMinY = cal["minY"]?.GetValue<double>() ?? MapCalMinY;
            MapCalMaxY = cal["maxY"]?.GetValue<double>() ?? MapCalMaxY;
            MapCalRevision = cal["revision"]?.GetValue<int>() ?? MapCalRevision;

            // Always re-read (absent = bounds only), so a reset on the server clears the affine here too.
            MapCalAffine = null;
            if (cal["affine"] is JsonArray aff && aff.Count == 6)
            {
                try { MapCalAffine = new MapAffine(aff[0]!.GetValue<double>(), aff[1]!.GetValue<double>(), aff[2]!.GetValue<double>(),
                                                   aff[3]!.GetValue<double>(), aff[4]!.GetValue<double>(), aff[5]!.GetValue<double>()); }
                catch { MapCalAffine = null; }
            }
            MapCalPoints = MapCalibrationMath.FromJson(cal["points"]);
        }

        // Absent on an older server build, which means no custom condition.
        CustomPrime = CustomPrimeInfo.Parse(resp.Data?["customPrime"]);
        DinoReference.CustomPrime = CustomPrime;

        FeaturesChanged?.Invoke();

        return resp;
    }

    // ── Points and creators ────────────────────────────────────────

    /// <summary>Real account summary — steamId/isAdmin/points balance.</summary>
    public Task<CompanionResponse> GetAccountInfoAsync(CancellationToken ct = default) =>
        SendAsync("GET_ACCOUNT_INFO", null, ct);

    /// <summary>
    /// backs the admin Points Management dropdown. "Known"
    /// means every player who has ever connected (has a players\ folder
    /// server-side), not just currently-online ones — see
    /// handleAdminListPlayers's own remarks.
    /// </summary>
    public Task<CompanionResponse> AdminListPlayersAsync(CancellationToken ct = default) =>
        SendAsync("ADMIN_LIST_PLAYERS", null, ct);

    // ── RCON admin panel ────────────────────────────────────────────
    /// <summary>Relayed RCON 0x40 GetPlayerList, cross-referenced against BanRegistry server-side.</summary>
    public Task<CompanionResponse> AdminRconGetPlayerListAsync(CancellationToken ct = default) =>
        SendAsync("ADMIN_RCON_GET_PLAYERLIST", null, ct);

    /// <summary>Relayed RCON 0x30 KickPlayer — immediate, no ban record created.</summary>
    public Task<CompanionResponse> AdminRconKickPlayerAsync(string targetSteamId64, string reason,
        CancellationToken ct = default) =>
        SendAsync("ADMIN_RCON_KICK_PLAYER", new JsonObject
        {
            ["targetSteamId"] = targetSteamId64,
            ["reason"] = reason,
        }, ct);


    /// <summary>
    /// Adds a persisted ban record (server-side BanRegistry) AND kicks the
    /// target now via RCON if they're currently online. durationMinutes
    /// &lt;= 0 means permanent.
    /// </summary>
    public Task<CompanionResponse> AdminRconBanPlayerAsync(string targetSteamId64, string reason,
        long durationMinutes, CancellationToken ct = default) =>
        SendAsync("ADMIN_RCON_BAN_PLAYER", new JsonObject
        {
            ["targetSteamId"] = targetSteamId64,
            ["reason"] = reason,
            ["durationMinutes"] = durationMinutes,
        }, ct);

    public Task<CompanionResponse> AdminRconUnbanPlayerAsync(string targetSteamId64, CancellationToken ct = default) =>
        SendAsync("ADMIN_RCON_UNBAN_PLAYER", new JsonObject { ["targetSteamId"] = targetSteamId64 }, ct);

    public Task<CompanionResponse> AdminRconListBansAsync(CancellationToken ct = default) =>
        SendAsync("ADMIN_RCON_LIST_BANS", null, ct);

    /// <summary>Relayed RCON 0x10 Announce — broadcasts to every connected player.</summary>
    public Task<CompanionResponse> AdminRconAnnounceAsync(string message, CancellationToken ct = default) =>
        SendAsync("ADMIN_RCON_ANNOUNCE", new JsonObject { ["message"] = message }, ct);

    /// <summary>Relayed RCON 0x11 DirectMessage — private message to one player.</summary>
    public Task<CompanionResponse> AdminRconDirectMessageAsync(string targetSteamId64, string message,
        CancellationToken ct = default) =>
        SendAsync("ADMIN_RCON_DM", new JsonObject
        {
            ["targetSteamId"] = targetSteamId64,
            ["message"] = message,
        }, ct);

    /// <summary>
    /// Advanced/raw passthrough — sends
    /// opcode+args exactly as given. Response comes back as a raw string
    /// in Data["raw"], not parsed. Never send opcode 0x60 (Pause) —
    /// confirmed broken server-side; the server rejects it before even
    /// trying, per handleAdminRconExec's own guard.
    /// </summary>
    public Task<CompanionResponse> AdminRconExecAsync(byte opcode, string args, CancellationToken ct = default) =>
        SendAsync("ADMIN_RCON_EXEC", new JsonObject
        {
            ["opcode"] = opcode,
            ["args"] = args,
        }, ct);

    /// <summary> — admin-only manual grant/deduct. delta may be negative.</summary>
    public Task<CompanionResponse> AdminAdjustPointsAsync(string targetSteamId64, long delta, string reason,
        CancellationToken ct = default) =>
        SendAsync("ADMIN_ADJUST_POINTS", new JsonObject
        {
            ["targetSteamId"] = targetSteamId64,
            ["delta"] = delta,
            ["reason"] = reason,
        }, ct);

    // ── Admin Overrides — free grants ────────────
    //
    // These bypass points entirely rather than charging zero. Server-side
    // they call PlayerSkinsCache directly without SpendPoints, which is a
    // supported use — that cache documents the CALLER as owning the
    // charging decision.

    /// <summary>
    /// One command, both directions. `revoke` flips it — the server shares
    /// every step except the cache call, so splitting grant and revoke into
    /// two commands would mean two places to keep auth and validation in
    /// step.
    ///
    /// grant is one of: "preset", "customUnlock", "customSlot",
    /// "storageSlot".
    /// </summary>
    private Task<CompanionResponse> AdminGrantAsync(string grant, string targetSteamId64,
        bool revoke, string? presetId = null, CancellationToken ct = default)
    {
        var args = new JsonObject
        {
            ["grant"] = grant,
            ["targetSteamId"] = targetSteamId64,
            ["revoke"] = revoke,
        };
        if (presetId is not null) args["presetId"] = presetId;
        return SendAsync("ADMIN_GRANT", args, ct);
    }

    /// <summary>Gives or takes a skin preset. Retired presets can be granted too.</summary>
    public Task<CompanionResponse> AdminGrantPresetAsync(string targetSteamId64, string presetId,
        bool revoke = false, CancellationToken ct = default) =>
        AdminGrantAsync("preset", targetSteamId64, revoke, presetId, ct);

    /// <summary>
    /// Unlocks or re-locks custom skins. Revoking keeps their saved
    /// palettes on disk — they just can't reach them while locked.
    /// </summary>
    public Task<CompanionResponse> AdminGrantCustomUnlockAsync(string targetSteamId64,
        bool revoke = false, CancellationToken ct = default) =>
        AdminGrantAsync("customUnlock", targetSteamId64, revoke, null, ct);

    /// <summary>Adds or removes one extra custom-skin slot.</summary>
    public Task<CompanionResponse> AdminGrantCustomSlotAsync(string targetSteamId64,
        bool revoke = false, CancellationToken ct = default) =>
        AdminGrantAsync("customSlot", targetSteamId64, revoke, null, ct);

    /// <summary>Adds or removes one purchased dino storage slot.</summary>
    public Task<CompanionResponse> AdminGrantStorageSlotAsync(string targetSteamId64,
        bool revoke = false, CancellationToken ct = default) =>
        AdminGrantAsync("storageSlot", targetSteamId64, revoke, null, ct);

    // ── — mass grant/revoke ───────────────────────────
    //
    // steamIdsJson carries the list as a serialized JSON array inside one
    // string field, not a native JsonObject array member — matches how
    // colorsJson already does this elsewhere. FlatObject on the server
    // side (mod_companion_json.h) is plain string->string with no array
    // member at all, so this convention isn't a style choice, it's the
    // only shape the wire format supports.

    /// <summary>
    /// Resolves a selector into the exact list of players it matches,
    /// without applying anything. selector is "all", "online", or
    /// "filtered" (steamIds required only for "filtered").
    /// </summary>
    public Task<CompanionResponse> AdminMassGrantPreviewAsync(string selector,
        IReadOnlyList<string>? steamIds = null, CancellationToken ct = default)
    {
        var args = new JsonObject { ["selector"] = selector };
        if (steamIds is { Count: > 0 })
            args["steamIdsJson"] = JsonSerializer.Serialize(steamIds);
        return SendAsync("ADMIN_MASS_GRANT_PREVIEW", args, ct);
    }

    /// <summary>
    /// Applies what/revoke/presetId/delta/reason across EXACTLY the given
    /// steamIds — the list a prior <see cref="AdminMassGrantPreviewAsync"/>
    /// returned, not the selector again. Re-resolving "online" fresh at
    /// commit time could silently touch someone who connected after the
    /// admin reviewed the preview — the reviewed list is what has to run.
    /// what is "points", "preset", "customUnlock", "customSlot" or
    /// "storageSlot"; delta only applies to "points", presetId only to
    /// "preset", revoke is ignored for "points" (sign is in delta).
    /// </summary>
    public Task<CompanionResponse> AdminMassGrantCommitAsync(IReadOnlyList<string> steamIds, string what,
        bool revoke = false, string? presetId = null, long delta = 0, string reason = "mass grant",
        CancellationToken ct = default)
    {
        var args = new JsonObject
        {
            ["steamIdsJson"] = JsonSerializer.Serialize(steamIds),
            ["what"] = what,
            ["revoke"] = revoke,
            ["reason"] = reason,
        };
        if (presetId is not null) args["presetId"] = presetId;
        if (what == "points") args["delta"] = delta;
        return SendAsync("ADMIN_MASS_GRANT_COMMIT", args, ct);
    }

    /// <summary>
    /// Dino Creation. destination is "apply" (straight
    /// onto their live pawn) or "assign" (into storage as an admin gift,
    /// which doesn't consume one of their slots).
    ///
    /// snapshotJson is a whole DinoFullSnapshot — the client patches an
    /// imported one rather than composing from nothing, so fields this app
    /// doesn't model survive the round trip.
    /// </summary>
    public Task<CompanionResponse> AdminCreateDinoAsync(string targetSteamId64, string snapshotJson,
        string destination, CancellationToken ct = default) =>
        SendAsync("ADMIN_CREATE_DINO", new JsonObject
        {
            ["targetSteamId"] = targetSteamId64,
            ["snapshotJson"] = snapshotJson,
            ["destination"] = destination,
        }, ct);

    // ── Dino Restore admin panel ─────────────────────────────────────
    /// <summary>Combined dead+stored dino folder list for one player (mod_companion_server.cpp's handleAdminListRestorableDinos).</summary>
    public Task<CompanionResponse> AdminListRestorableDinosAsync(string targetSteamId64, CancellationToken ct = default) =>
        SendAsync("ADMIN_LIST_RESTORABLE_DINOS", new JsonObject { ["targetSteamId"] = targetSteamId64 }, ct);

    /// <summary>
    /// Every individual timestamped snapshot (Data["timestampsMs"], oldest
    /// first) within one dino-life folder — lets the admin pick an EARLIER
    /// point in that dino's life instead of always getting the death/store
    /// moment. See mod_companion_server.cpp's handleAdminListDinoSnapshots.
    /// </summary>
    public Task<CompanionResponse> AdminListDinoSnapshotsAsync(string targetSteamId64, string category, string baseName,
        CancellationToken ct = default) =>
        SendAsync("ADMIN_LIST_DINO_SNAPSHOTS", new JsonObject
        {
            ["targetSteamId"] = targetSteamId64,
            ["category"] = category,
            ["baseName"] = baseName,
        }, ct);

    /// <summary>
    /// Full raw snapshot JSON (Data["snapshot"]) for one dead/stored dino —
    /// what the edit form populates from. timestampMs: pass a specific
    /// snapshot's timestamp (from AdminListDinoSnapshotsAsync) to fetch
    /// exactly that one, or null/0 for the newest snapshot in the folder.
    /// </summary>
    public Task<CompanionResponse> AdminGetDinoSnapshotAsync(string targetSteamId64, string category, string baseName,
        long timestampMs = 0, CancellationToken ct = default) =>
        SendAsync("ADMIN_GET_DINO_SNAPSHOT", new JsonObject
        {
            ["targetSteamId"] = targetSteamId64,
            ["category"] = category,
            ["baseName"] = baseName,
            ["timestampMs"] = timestampMs > 0 ? timestampMs.ToString() : string.Empty,
        }, ct);

    /// <summary>
    /// Session-derived supplementary list of mutation names actually seen
    /// this session — the panel's dropdowns primarily use a hardcoded
    /// reference list now (see AdminDinoRestoreViewModel) so they're never
    /// empty on a freshly-started server; this remains available if needed.
    /// </summary>
    public Task<CompanionResponse> AdminListKnownMutationNamesAsync(CancellationToken ct = default) =>
        SendAsync("ADMIN_LIST_KNOWN_MUTATION_NAMES", null, ct);

    /// <summary>
    /// timestampMs: which snapshot to restore from when snapshotJson isn't
    /// supplied (0 = newest in the folder). snapshotJson: optional — pass
    /// null/empty to restore straight from the on-disk snapshot (server
    /// reads it itself), or pass a full snapshot JSON string
    /// (AdminGetDinoSnapshotAsync's fetched object, re-serialized after the
    /// admin's field edits) to restore that edited version instead. Sent
    /// as a plain string field, not a nested JSON value — see
    /// mod_companion_json.h's own note on why the wire protocol's
    /// incoming-request parser is deliberately flat-only.
    /// </summary>
    public Task<CompanionResponse> AdminRestoreDinoAsync(string targetSteamId64, string category, string baseName,
        long timestampMs = 0, string? snapshotJson = null, CancellationToken ct = default) =>
        SendAsync("ADMIN_RESTORE_DINO", new JsonObject
        {
            ["targetSteamId"] = targetSteamId64,
            ["category"] = category,
            ["baseName"] = baseName,
            ["timestampMs"] = timestampMs > 0 ? timestampMs.ToString() : string.Empty,
            ["snapshotJson"] = snapshotJson ?? string.Empty,
        }, ct);

    /// <summary>
    /// The caller's own points history, newest first
    /// (Data["entries"]). Self-only — the server uses the session's steam
    /// id and ignores any id in the request. limit is clamped server-side.
    /// </summary>
    public Task<CompanionResponse> GetMyPointsHistoryAsync(int limit = 100, CancellationToken ct = default) =>
        SendAsync("GET_MY_POINTS_HISTORY", new JsonObject { ["limit"] = limit }, ct);

    // ── Kill feed (admin griefer lookup) ────────────────────────────────
    /// <summary>
    /// Server-wide kill log (Data["kills"], newest first). Admin-gated —
    /// fails with "NOT_ADMIN", or "DISABLED" when the operator has turned
    /// the kill feed off in companion.ini.
    ///
    /// targetSteamId may be empty, which means "most recent deaths on the
    /// server" — the useful default before an admin has a suspect. role is
    /// "killer", "victim" or "any"; the server treats anything else as
    /// "any", so an unexpected value widens the search rather than
    /// erroring. limit is clamped server-side (killfeed_query_max_rows),
    /// so asking for more than the server allows quietly returns the cap
    /// rather than failing.
    /// </summary>
    public Task<CompanionResponse> AdminQueryKillfeedAsync(string targetSteamId64, string role,
        int limit = 100, CancellationToken ct = default) =>
        SendAsync("ADMIN_QUERY_KILLFEED", new JsonObject
        {
            ["targetSteamId"] = targetSteamId64,
            ["role"] = role,
            ["limit"] = limit,
        }, ct);

    // ── Dead Dinos (player-facing, self-only — NOT the admin panel above) ────
    /// <summary>The logged-in player's own dead-dino list (Data["dinos"]), one row per death. See mod_companion_server.cpp's handleListMyDeadDinos.</summary>
    public Task<CompanionResponse> ListMyDeadDinosAsync(CancellationToken ct = default) =>
        SendAsync("LIST_MY_DEAD_DINOS", null, ct);

    /// <summary>Sets or clears (pass empty string) a custom display name for one of the player's own dead dinos.</summary>
    public Task<CompanionResponse> RenameDeadDinoAsync(string baseName, string customName, CancellationToken ct = default) =>
        SendAsync("RENAME_DEAD_DINO", new JsonObject { ["baseName"] = baseName, ["customName"] = customName }, ct);

    /// <summary>
    /// Favorites/unfavorites one of the player's own dead dinos, protecting
    /// it from the server's dead-dino auto-wipe (EnforceDeadCapShared).
    /// Server enforces the 10-favorite cap (error "FAVORITE_CAP_REACHED");
    /// this call can fail for that reason even though the request itself
    /// was well-formed.
    /// </summary>
    public Task<CompanionResponse> SetDeadDinoFavoriteAsync(string baseName, bool favorited, CancellationToken ct = default) =>
        SendAsync("SET_DEAD_DINO_FAVORITE", new JsonObject { ["baseName"] = baseName, ["favorited"] = favorited }, ct);

    // ── Dino detail view (self-only — full snapshot JSON, shared by the Dead
    // Dinos row-click popup and the Account Info active-dino card) ──────────
    /// <summary>Full DinoFullSnapshot JSON (Data["snapshot"]) for one of the player's own dead dinos.</summary>
    public Task<CompanionResponse> GetMyDeadDinoDetailAsync(string baseName, CancellationToken ct = default) =>
        SendAsync("GET_MY_DEAD_DINO_DETAIL", new JsonObject { ["baseName"] = baseName }, ct);

    /// <summary>Full DinoFullSnapshot JSON (Data["snapshot"]) for the player's CURRENTLY alive dino. Fails with "NO_ACTIVE_DINO" if they have none right now — not an error state to alarm the user over.</summary>
    public Task<CompanionResponse> GetMyLiveDinoDetailAsync(CancellationToken ct = default) =>
        SendAsync("GET_MY_LIVE_DINO", null, ct);

    /// <summary>
    /// Session-derived supplementary list of mutation names actually seen
    /// this session — NOT used by DinoDetailViewModel's Mutation
    /// Requirements group (that now uses a real curated reference list,
    /// see that class's own KnownUnlockableMutations comment) or by
    /// anything else client-side at the moment. Self-accessible twin of
    /// AdminListKnownMutationNamesAsync above, kept available for a future
    /// feature that might want "every mutation name this server has ever
    /// actually observed" (e.g. inspecting real equipped-slot values across
    /// players) rather than the curated unlockable-only list.
    /// </summary>
    public Task<CompanionResponse> ListKnownMutationNamesAsync(CancellationToken ct = default) =>
        SendAsync("LIST_KNOWN_MUTATION_NAMES", null, ct);

    // ── Dino Storage (player-facing, self-only) ──────────────────────────────
    /// <summary>The player's own stored dinos (Data["dinos"]) plus Data["usedSlots"]/Data["totalSlots"].</summary>
    public Task<CompanionResponse> ListMyStoredDinosAsync(CancellationToken ct = default) =>
        SendAsync("LIST_MY_STORED_DINOS", null, ct);

    /// <summary>
    /// Stores the player's CURRENTLY alive dino (kills it, no new spawn —
    /// see mod_dino_apply.h's KillCurrentDinoForStorage). Fails with
    /// "NO_ACTIVE_DINO" if they have no live dino right now, or
    /// "STORAGE_FULL" if they're already at their slot limit. On success,
    /// Data["usedSlots"]/Data["totalSlots"] reflect the post-store counts —
    /// no need for a separate LIST_MY_STORED_DINOS round trip just to
    /// refresh the slot counter (the dino list itself still needs a
    /// separate refresh to show the new entry).
    /// </summary>
    public Task<CompanionResponse> StoreDinoAsync(CancellationToken ct = default) =>
        SendAsync("STORE_DINO", null, ct);

    /// <summary>
    /// Restores a stored dino by baseName. Fails with
    /// "ALREADY_HAVE_ACTIVE_DINO" if the player currently has a different
    /// living dino — deliberate; see mod_companion_server.cpp's
    /// handleLoadStoredDino comment for why this doesn't silently replace
    /// it the way an admin restore would.
    /// </summary>
    public Task<CompanionResponse> LoadStoredDinoAsync(string baseName, CancellationToken ct = default) =>
        SendAsync("LOAD_STORED_DINO", new JsonObject { ["baseName"] = baseName }, ct);

    /// <summary>
    /// Store the dino you're currently on AND load a stored one, as a
    /// single operation. Works with storage full: the load frees the slot
    /// the store then fills, staged through a "tempstore" state that
    /// occupies no slot, so the cap is never exceeded even transiently.
    /// </summary>
    public Task<CompanionResponse> StoreAndLoadDinoAsync(string baseName, CancellationToken ct = default) =>
        SendAsync("STORE_AND_LOAD_DINO", new JsonObject { ["baseName"] = baseName }, ct);

    /// <summary>Sets or clears (pass empty string) a custom display name for one of the player's own stored dinos. No favorite equivalent — stored dinos aren't auto-wiped, so there's nothing to protect.</summary>
    public Task<CompanionResponse> RenameStoredDinoAsync(string baseName, string customName, CancellationToken ct = default) =>
        SendAsync("RENAME_STORED_DINO", new JsonObject { ["baseName"] = baseName, ["customName"] = customName }, ct);

    /// <summary>Full DinoFullSnapshot JSON (Data["snapshot"]) for one of the player's own stored dinos — same shared detail view GET_MY_DEAD_DINO_DETAIL feeds.</summary>
    public Task<CompanionResponse> GetMyStoredDinoDetailAsync(string baseName, CancellationToken ct = default) =>
        SendAsync("GET_MY_STORED_DINO_DETAIL", new JsonObject { ["baseName"] = baseName }, ct);

    /// <summary>Deletes a stored dino — server-side this just marks it dead (moves it into the dead-dino bucket, keeping its custom name if any), not a true erase. Confirmation is a client-side concern; this call performs the deletion unconditionally once sent.</summary>
    public Task<CompanionResponse> DeleteStoredDinoAsync(string baseName, CancellationToken ct = default) =>
        SendAsync("DELETE_STORED_DINO", new JsonObject { ["baseName"] = baseName }, ct);

    // ── Point Shop (player-facing, self-only) ─────────────────────────────
    /// <summary>
    /// Buys one extra Dino Storage slot for companion.ini's configured
    /// [dino_storage] points_per_slot. Fails with "INSUFFICIENT_POINTS"
    /// (Data["points"]/Data["cost"] still included so the UI can show the
    /// shortfall) or "MAX_SLOTS_REACHED". On success, Data["points"] is the
    /// new balance and Data["totalSlots"] is the new slot ceiling — a
    /// POINTS_UPDATE push also arrives separately (see AccountInfoViewModel's
    /// own OnPushed) so other open panels stay in sync too.
    /// </summary>
    public Task<CompanionResponse> BuyStorageSlotAsync(CancellationToken ct = default) =>
        SendAsync("BUY_STORAGE_SLOT", null, ct);

    // ── Point Shop Skins (player-facing, self-only) ────────────────────────
    /// <summary>Admin-defined presets + this player's own ownership flag per preset. Each preset's Data["colors"] is the full 10-color object, used for a per-preset swatch grid on both the buy-only Skin Shop page and the owned-only Skins page — the app never offers a "start my custom skin from this" action (see server-side SkinPresetRegistry's own doc comment on "can't be copied").</summary>
    public Task<CompanionResponse> ListSkinPresetsAsync(CancellationToken ct = default) =>
        SendAsync("LIST_SKIN_PRESETS", null, ct);

    /// <summary>This player's custom-skin unlock/slot state (Data["customSkinsUnlocked"], Data["customSlots"] each with "index"/"saved"/"colors"/"shareCode") plus the server's current customSkinsEnabled/customSkinUnlockPointsCost/customSkinSlotCount so the UI can grey out "Unlock" and "Save" correctly without guessing at companion.ini's values.</summary>
    public Task<CompanionResponse> GetMySkinsAsync(CancellationToken ct = default) =>
        SendAsync("GET_MY_SKINS", null, ct);

    /// <summary>Fails with "PRESET_NOT_FOUND", "ALREADY_OWNED", or "INSUFFICIENT_POINTS" (Data["points"]/Data["cost"] included). On success Data["points"] is the new balance.</summary>
    public Task<CompanionResponse> BuySkinPresetAsync(string presetId, CancellationToken ct = default) =>
        SendAsync("BUY_SKIN_PRESET", new JsonObject { ["presetId"] = presetId }, ct);

    /// <summary>One-time unlock for the whole custom-skin system — grants Data["customSkinSlotCount"] save slots initially (more buyable afterward, see BuyCustomSkinSlotAsync). Fails with "ALREADY_UNLOCKED", "CUSTOM_SKINS_DISABLED", or "INSUFFICIENT_POINTS" (Data["points"]/Data["cost"] included). On success Data["points"] is the new balance.</summary>
    public Task<CompanionResponse> UnlockCustomSkinsAsync(CancellationToken ct = default) =>
        SendAsync("UNLOCK_CUSTOM_SKINS", null, ct);

    /// <summary>One-time, separate unlock — without it an animated preset still applies, just static. Fails with "ALREADY_UNLOCKED" (also returned to admins, who need no unlock), "INSUFFICIENT_POINTS" (Data["points"]/Data["cost"] included). On success Data["points"] is the new balance.</summary>
    public Task<CompanionResponse> UnlockAnimatedSkinsAsync(CancellationToken ct = default) =>
        SendAsync("UNLOCK_ANIMATED_SKINS", null, ct);

    /// <summary>The player's own on/off. Turning it off puts the static colours back on the live dino at once. Fails with "ANIMATED_SKINS_NOT_UNLOCKED".</summary>
    public Task<CompanionResponse> SetAnimationEnabledAsync(bool enabled, CancellationToken ct = default) =>
        SendAsync("SET_ANIMATION_ENABLED", new JsonObject { ["enabled"] = enabled }, ct);

    /// <summary>Buys one more custom-skin save slot beyond the initial unlock grant, up to GET_MY_SKINS' maxCustomSlots. Must already be unlocked. Fails with "CUSTOM_SKINS_DISABLED", "CUSTOM_SKINS_NOT_UNLOCKED", "MAX_SLOTS_REACHED", or "INSUFFICIENT_POINTS" (Data["points"]/Data["cost"] included). On success Data["points"] is the new balance and Data["totalCustomSlots"] is the new slot count.</summary>
    public Task<CompanionResponse> BuyCustomSkinSlotAsync(CancellationToken ct = default) =>
        SendAsync("BUY_CUSTOM_SKIN_SLOT", null, ct);

    /// <summary>Resets a slot back to empty (saved=false). Fails with "SLOT_OUT_OF_RANGE".</summary>
    public Task<CompanionResponse> ClearCustomSkinAsync(int slotIndex, CancellationToken ct = default) =>
        SendAsync("CLEAR_CUSTOM_SKIN", new JsonObject { ["slotIndex"] = slotIndex }, ct);

    /// <summary>Sets the two auto-reapply toggles — see mod_dino_skins.h for the underlying mechanism (piggybacks on the server's existing heartbeat poll, not a new loop). Either toggle only does anything once the player has an "active skin" (their most recently applied one, tracked automatically by APPLY_SKIN) to reapply.</summary>
    public Task<CompanionResponse> SetSkinReapplyPrefsAsync(bool reapplyOnLogin, bool reapplyOnRespawn, CancellationToken ct = default) =>
        SendAsync("SET_SKIN_REAPPLY_PREFS", new JsonObject { ["reapplyOnLogin"] = reapplyOnLogin, ["reapplyOnRespawn"] = reapplyOnRespawn }, ct);

    /// <summary>
    /// Asks to be routed into the current group's Mumble channel next time
    /// the plugin's ChannelRouter re-evaluates (rides the existing GETPOS
    /// STATE line — see mod_group_channel_prefs.h). Session-only: this
    /// preference is NOT remembered across a relog. A no-op on the server
    /// if the player isn't currently in a group (groupId==0) — nothing to
    /// route into either way, so this always returns ok:true regardless.
    /// </summary>
    public Task<CompanionResponse> JoinGroupChannelAsync(CancellationToken ct = default) =>
        SendAsync("JOIN_GROUP_CHANNEL", null, ct);

    /// <summary>Reverses JoinGroupChannelAsync — the plugin routes back to the plain alive channel next evaluation, same as a player who's never asked.</summary>
    public Task<CompanionResponse> LeaveGroupChannelAsync(CancellationToken ct = default) =>
        SendAsync("LEAVE_GROUP_CHANNEL", null, ct);

    /// <summary>
    /// colorsJson is the 10-key {"maleDisplayColor":{"r":..,"g":..,"b":..,"a":..},...} object, JSON-serialized to a string and smuggled through this one flat field — same "nested JSON as an escaped string" convention mod_dino_restore.cpp's snapshotJsonOverride already established, since the wire protocol's top-level parser can't handle a genuinely nested value.
    /// slotIndex must be an already-granted slot (0-based, see GET_MY_SKINS' totalCustomSlots) — always saves the SAME shared editor's current colors into whichever slot the player picked; there is no per-slot editor anymore. On success Data["shareCode"] is a short color-layout code the player can hand to someone else. Fails with "CUSTOM_SKINS_DISABLED", "CUSTOM_SKINS_NOT_UNLOCKED", "SLOT_OUT_OF_RANGE", or "BAD_REQUEST" (malformed colorsJson). [Note — 2026-09] The palette-similarity guard this doc comment used to mention (TOO_SIMILAR_TO_PRESET/TOO_SIMILAR_TO_AFFILIATE_SKIN) was removed server-side; a custom skin can now match a known preset/affiliate skin exactly.
    /// </summary>
    /// <summary>
    /// animationJson (optional): the slot's per-field animation, same string-in-a-flat-field trick as
    /// colorsJson. null = leave the slot's animation as it is (also what to send when the player hasn't unlocked animated
    /// skins); "" = remove it; otherwise the server needs the animated unlock (admins exempt) and holds it to this player's
    /// colour limit. Errors: ANIMATED_SKINS_NOT_UNLOCKED, ANIMATED_SKINS_DISABLED, ANIMATION_COLORS / _TYPE / _DURATION / _FIELD, BAD_ANIMATION.
    /// </summary>
    public Task<CompanionResponse> SaveCustomSkinAsync(int slotIndex, string colorsJson, string? animationJson = null, CancellationToken ct = default)
    {
        var args = new JsonObject { ["slotIndex"] = slotIndex, ["colorsJson"] = colorsJson };
        if (animationJson is not null) args["animationJson"] = animationJson;
        return SendAsync("SAVE_CUSTOM_SKIN", args, ct);
    }

    /// <summary>
    /// Writes a skin onto the player's CURRENTLY LIVE dino in place — no respawn. On success this also becomes the player's "active skin" server-side, which the two reapply toggles (SetSkinReapplyPrefsAsync) use to bring it back automatically on a future login/respawn without the player re-applying manually — see mod_dino_skins.h. skinType is "custom" (slotIndex required) or "preset" (presetId required). Fails with "PLAYER_OFFLINE"/"NO_ACTIVE_DINO" (no live dino to paint), "NOT_OWNED", "CUSTOM_SKINS_DISABLED", "CUSTOM_SKINS_NOT_UNLOCKED", "PRESET_NOT_FOUND", or "NOT_CONFIGURED" (server operator hasn't set up the live-write offset).
    /// </summary>
    public Task<CompanionResponse> ApplySkinAsync(string skinType, string presetId = "", int slotIndex = -1, CancellationToken ct = default) =>
        SendAsync("APPLY_SKIN", new JsonObject { ["skinType"] = skinType, ["presetId"] = presetId, ["slotIndex"] = slotIndex }, ct);

    /// <summary>
    /// call on a timer (companion.ini's watch_heartbeat_interval_sec,
    /// default 60s) while a content-creator stream/video panel is open.
    /// Always returns ok:true; check response.Data["accepted"] for whether
    /// this particular heartbeat actually counted toward watch-time credit.
    /// </summary>
    public Task<CompanionResponse> WatchHeartbeatAsync(string creatorId, CancellationToken ct = default) =>
        SendAsync("WATCH_HEARTBEAT", new JsonObject { ["creatorId"] = creatorId }, ct);

    /// <summary> — player-facing affiliate directory.</summary>
    public Task<CompanionResponse> ListAffiliatesAsync(CancellationToken ct = default) =>
        SendAsync("LIST_AFFILIATES", null, ct);

    /// <summary>
    /// items 1-2 — this session's OWN per-creator watch-time hours,
    /// points earned from each, and skin-unlocked state (server-computed
    /// against each affiliate's SkinUnlockWatchHours — see
    /// handleGetMyCreatorStats's own remarks). Sparse: only returns
    /// entries for creators this player has SOME data for, not the full
    /// roster — merge against ListAffiliatesAsync's result by FileName,
    /// same as ContentCreatorsViewModel.RefreshAsync does.
    /// </summary>
    public Task<CompanionResponse> GetMyCreatorStatsAsync(CancellationToken ct = default) =>
        SendAsync("GET_MY_CREATOR_STATS", null, ct);

    /// <summary>
    /// admin-only full-field list. LIST_AFFILIATES above deliberately
    /// omits SteamId/PointsPerHour/PointsMultiplier and the seeded "example"
    /// row (player-facing response) — those are exactly the fields
    /// the admin editor form needs to actually edit an existing creator's
    /// SteamID gate or economy tier, so it uses this endpoint instead, not
    /// ListAffiliatesAsync.
    /// </summary>
    public Task<CompanionResponse> AdminListAffiliatesAsync(CancellationToken ct = default) =>
        SendAsync("ADMIN_LIST_AFFILIATES", null, ct);

    /// <summary> admin CRUD — create. Fails if fileName already exists.</summary>
    public Task<CompanionResponse> AdminCreateAffiliateAsync(AffiliateEditFields fields, CancellationToken ct = default) =>
        SendAsync("ADMIN_CREATE_AFFILIATE", fields.ToArgs(), ct);

    /// <summary> admin CRUD — update (partial; omitted fields left unchanged).</summary>
    public Task<CompanionResponse> AdminUpdateAffiliateAsync(AffiliateEditFields fields, CancellationToken ct = default) =>
        SendAsync("ADMIN_UPDATE_AFFILIATE", fields.ToArgs(), ct);

    /// <summary> admin CRUD — delete by on-disk fileName.</summary>
    /// <summary>
    /// admin CRUD — delete by on-disk fileName.
    ///
    /// preserveSkin copies the creator's inline palette into
    /// `skin_presets\legacy\` first, so removing an affiliate for policy
    /// reasons doesn't have to destroy the colours somebody made. The
    /// server aborts the delete if the copy fails, rather than losing the
    /// palette with no way back.
    /// </summary>
    public Task<CompanionResponse> AdminDeleteAffiliateAsync(string fileName, bool preserveSkin = false,
                                                             CancellationToken ct = default) =>
        SendAsync("ADMIN_DELETE_AFFILIATE",
            new JsonObject { ["fileName"] = fileName, ["preserveSkin"] = preserveSkin }, ct);

    // ── MySQL Transfer page ──────────────────
    // The app is UI only: the server (mod_data_transfer.cpp) does every read,
    // merge and write. All three are admin-only and gated on the server's
    // MySQLMirroring feature ("NOT_ADMIN" / "FEATURE_DISABLED").

    /// <summary>
    /// One entry per data group: id, label, description, fileCount, mysqlCount
    /// (-1 = could not be determined, e.g. MySQL unreachable).
    /// </summary>
    public Task<CompanionResponse> AdminListDataGroupsAsync(CancellationToken ct = default) =>
        SendAsync("ADMIN_LIST_DATA_GROUPS", null, ct);

    /// <summary>
    /// Runs one group's transfer. direction is "file_to_mysql" or "mysql_to_file".
    /// Nothing is ever overwritten server-side; a source delete is a separate,
    /// second step (<see cref="AdminConfirmDeleteSourceAsync"/>). The 10-minute
    /// timeout is deliberate: the default 10 s is fine for the small groups but
    /// not for something like dino snapshots, and the server runs the transfer
    /// to completion on this session's receive thread (so nothing else on this
    /// session is answered until it finishes).
    /// </summary>
    public Task<CompanionResponse> AdminTransferDataGroupAsync(string group, string direction,
                                                                CancellationToken ct = default) =>
        SendAsync("ADMIN_TRANSFER_DATA_GROUP",
            new JsonObject { ["group"] = group, ["direction"] = direction }, ct, TimeSpan.FromMinutes(10));

    /// <summary>
    /// Answers the "delete the transferred items from the source?" prompt for a
    /// group's last transfer. confirm=false just discards the pending delete.
    /// "NOTHING_PENDING" if there is no unanswered prompt for that group.
    /// </summary>
    public Task<CompanionResponse> AdminConfirmDeleteSourceAsync(string group, bool confirm,
                                                                  CancellationToken ct = default) =>
        SendAsync("ADMIN_CONFIRM_DELETE_SOURCE",
            new JsonObject { ["group"] = group, ["confirm"] = confirm }, ct, TimeSpan.FromMinutes(5));

    // ── Shop Editor ──────────────────────────────
    //
    // Listing used to reuse ListSkinPresetsAsync on the claim that
    // "LIST_SKIN_PRESETS already returns everything an editor needs". It
    // does not — that endpoint is PLAYER-facing and includes a retired
    // preset only when the CALLER owns it, so any retired preset the admin
    // didn't personally own was invisible in the Shop Editor and
    // ungrantable in Admin Overrides. See handleAdminListSkinPresets.
    /// <summary>Full preset registry, retired ones included, with no ownership filter. Admin-gated ("NOT_ADMIN").</summary>
    public Task<CompanionResponse> AdminListSkinPresetsAsync(CancellationToken ct = default) =>
        SendAsync("ADMIN_LIST_SKIN_PRESETS", new JsonObject(), ct);

    /// <summary>
    /// Grants or revokes a content creator's skin for a player.
    ///
    /// A creator skin isn't a preset — it's a palette in the affiliate's
    /// own ini — so the server resolves it to one: the preset the creator
    /// names if that exists, otherwise a legacy preset minted from their
    /// colours. The player ends up owning a real, wearable preset either
    /// way. Errors: "CREATOR_NOT_FOUND", "CREATOR_HAS_NO_SKIN" (no named
    /// preset and no colours of their own), "MINT_FAILED",
    /// "NOTHING_TO_REVOKE".
    /// </summary>
    public Task<CompanionResponse> AdminGrantCreatorSkinAsync(string targetSteamId64, string creatorId,
        bool revoke, CancellationToken ct = default) =>
        SendAsync("ADMIN_GRANT_CREATOR_SKIN", new JsonObject
        {
            ["targetSteamId"] = targetSteamId64,
            ["creatorId"] = creatorId,
            ["revoke"] = revoke,
        }, ct);

    /// <summary>
    /// [Self-hosting] Uploads an image to the server in 36 KB base64 chunks (the protocol's lines are capped near 64 KB).
    /// Returns the "etum:&lt;sha256&gt;.&lt;ext&gt;" reference to put in a preset's screenshot field, or the server's error code.
    /// </summary>
    public async Task<(string? Reference, string? Error)> UploadSkinImageAsync(byte[] bytes, CancellationToken ct = default)
    {
        const int chunkSize = 36 * 1024;
        if (bytes.Length == 0) return (null, "BAD_REQUEST");
        int total = (bytes.Length + chunkSize - 1) / chunkSize;
        var uploadId = Guid.NewGuid().ToString("N");
        CompanionResponse? last = null;
        for (int i = 0; i < total; i++)
        {
            int offset = i * chunkSize, len = Math.Min(chunkSize, bytes.Length - offset);
            last = await SendAsync("ADMIN_UPLOAD_SKIN_IMAGE_CHUNK", new JsonObject
            {
                ["uploadId"] = uploadId,
                ["index"] = i,
                ["total"] = total,
                ["data"] = Convert.ToBase64String(bytes, offset, len),
            }, ct).ConfigureAwait(false);
            if (!last.Ok) return (null, last.Error);
        }
        var reference = last?.Data?["ref"]?.GetValue<string>();
        return reference is null ? (null, "BAD_REQUEST") : (reference, null);
    }

    /// <summary>[Self-hosting] Downloads a server-hosted image ("etum:..." reference) chunk by chunk. Null when it isn't there or the link drops.</summary>
    public async Task<byte[]?> FetchSkinImageAsync(string reference, CancellationToken ct = default)
    {
        const long maxBytes = 8L * 1024 * 1024;
        using var ms = new System.IO.MemoryStream();
        long offset = 0;
        while (true)
        {
            var resp = await SendAsync("GET_SKIN_IMAGE", new JsonObject { ["ref"] = reference, ["offset"] = offset }, ct).ConfigureAwait(false);
            if (!resp.Ok || resp.Data is null) return null;
            var b64 = resp.Data["data"]?.GetValue<string>();
            if (string.IsNullOrEmpty(b64)) return null;
            var chunk = Convert.FromBase64String(b64);
            ms.Write(chunk, 0, chunk.Length);
            offset += chunk.Length;
            if (offset > maxBytes) return null;
            var size = resp.Data["size"]?.GetValue<long>() ?? -1;
            if ((resp.Data["done"]?.GetValue<bool>() ?? false) || (size >= 0 && offset >= size)) break;
        }
        return ms.ToArray();
    }

    public Task<CompanionResponse> AdminCreateSkinPresetAsync(SkinPresetEditFields fields, CancellationToken ct = default) =>
        SendAsync("ADMIN_CREATE_SKIN_PRESET", fields.ToArgs(), ct);

    /// <summary>Partial — omitted fields keep whatever is on disk.</summary>
    public Task<CompanionResponse> AdminUpdateSkinPresetAsync(SkinPresetEditFields fields, CancellationToken ct = default) =>
        SendAsync("ADMIN_UPDATE_SKIN_PRESET", fields.ToArgs(), ct);

    /// <summary>
    /// Retires a preset — moves it to `skin_presets\legacy\`. Off the shop,
    /// still on disk, still resolvable for players who own it. Ownership is
    /// recorded by file name, so actually unlinking the file is what would
    /// take the skin away from them.
    /// </summary>
    public Task<CompanionResponse> AdminDeleteSkinPresetAsync(string fileName, CancellationToken ct = default) =>
        SendAsync("ADMIN_DELETE_SKIN_PRESET", new JsonObject { ["fileName"] = fileName }, ct);

    /// <summary>Brings a retired preset back into the shop.</summary>
    public Task<CompanionResponse> AdminRestoreSkinPresetAsync(string fileName, CancellationToken ct = default) =>
        SendAsync("ADMIN_DELETE_SKIN_PRESET",
            new JsonObject { ["fileName"] = fileName, ["restore"] = true }, ct);

    /// <summary>
    /// the Map page's own poll. mode is "party",
    /// "species", or "self" (see MapViewModel.AvailableModes' own
    /// comment). [Correction] No client-sent species name anymore — the
    /// server derives species mode's target from the CALLER's own
    /// current, alive species (see handleGetLiveMapPositions), so a
    /// player can't pick an arbitrary species to scout for prey/threats.
    /// Filtering (GroupId/party-code match, or same-species-and-alive
    /// match) all happens server-side either way — see MapViewModel's own
    /// remarks for why the client never has to reason about who's
    /// entitled to see whom.
    /// </summary>
    public Task<CompanionResponse> GetLiveMapPositionsAsync(string mode, CancellationToken ct = default) =>
        SendAsync("GET_LIVE_MAP_POSITIONS", new JsonObject { ["mode"] = mode }, ct);

    /// <summary> — sets the caller's own optional party code (self only, no target field).</summary>
    public Task<CompanionResponse> SetPartyCodeAsync(string code, CancellationToken ct = default) =>
        SendAsync("SET_PARTY_CODE", new JsonObject { ["code"] = code }, ct);

    /// <summary> — clears the caller's own party code.</summary>
    public Task<CompanionResponse> ClearPartyCodeAsync(CancellationToken ct = default) =>
        SendAsync("CLEAR_PARTY_CODE", null, ct);

    /// <summary>
    /// Saves a waypoint at a raw WORLD coordinate — not a map
    /// pixel. The pixel mapping depends on the client's MAP_BOUNDS
    /// calibration, which has already been re-derived once; storing pixels
    /// would silently invalidate every saved waypoint if it changed again.
    /// The owner is taken from the authenticated session, never sent.
    /// </summary>
    public Task<CompanionResponse> AddWaypointAsync(string label, double worldX, double worldY, bool shared, CancellationToken ct = default) =>
        SendAsync("ADD_WAYPOINT", new JsonObject { ["label"] = label, ["worldX"] = worldX, ["worldY"] = worldY, ["shared"] = shared }, ct);

    /// <summary>
    /// Turns party sharing on or off for one of the caller's
    /// OWN waypoints. Un-sharing is always accepted; sharing is refused
    /// with SHARING_DISABLED if the server has it switched off.
    /// </summary>
    public Task<CompanionResponse> SetWaypointSharedAsync(ulong id, bool shared, CancellationToken ct = default) =>
        SendAsync("SET_WAYPOINT_SHARED", new JsonObject { ["id"] = id, ["shared"] = shared }, ct);

    /// <summary>Deletes one of the caller's OWN waypoints; a party member's id simply won't be found.</summary>
    public Task<CompanionResponse> DeleteWaypointAsync(ulong id, CancellationToken ct = default) =>
        SendAsync("DELETE_WAYPOINT", new JsonObject { ["id"] = id }, ct);

    /// <summary>
    /// Returns the caller's own waypoints plus those of anyone
    /// currently in their party. Visibility is resolved server-side against
    /// the LIVE party relationship, so the client never reasons about who is
    /// entitled to see whom — same posture as GetLiveMapPositionsAsync.
    /// </summary>
    public Task<CompanionResponse> GetWaypointsAsync(CancellationToken ct = default) =>
        SendAsync("GET_WAYPOINTS", null, ct);

    /// <summary>
    /// [Map zones] Live migration, mass-migration and sanctuary
    /// zones. Returns an empty list (not an error) when the server has the
    /// overlay disabled, so the client shows nothing rather than surfacing
    /// a failure the player can't act on.
    /// </summary>
    public Task<CompanionResponse> GetMapZonesAsync(CancellationToken ct = default) =>
        SendAsync("GET_MAP_ZONES", null, ct);

    /// <summary>
    /// Player-density heatmap cells. Fails with HEATMAP_DISABLED or
    /// HEATMAP_ADMIN_ONLY when the server declines — both are server-side
    /// gates that withhold the data itself rather than sending it with a
    /// flag, so there is nothing here for the client to override.
    /// </summary>
    public Task<CompanionResponse> GetMapHeatmapAsync(CancellationToken ct = default) =>
        SendAsync("GET_MAP_HEATMAP", null, ct);


    /// <summary>
    /// [Map calibration] Publishes a new calibration for the whole server.
    /// Admin only, enforced server-side — this changes every player's map,
    /// so it is a real permission boundary rather than a UI convenience.
    /// </summary>
    /// <summary>
    /// [Multi-point] Publishes a calibration solved from several readings: the affine, plus the readings themselves (so
    /// any admin can open the calibration later and keep adding points). The server validates and derives the four
    /// legacy bounds from it for older apps.
    /// </summary>
    public Task<CompanionResponse> SetMapCalibrationAffineAsync(MapAffine affine, string pointsJson, CancellationToken ct = default) =>
        SendAsync("SET_MAP_CALIBRATION", new JsonObject
        {
            ["affineA"] = affine.A, ["affineB"] = affine.B, ["affineC"] = affine.C,
            ["affineD"] = affine.D, ["affineE"] = affine.E, ["affineF"] = affine.F,
            ["pointsJson"] = pointsJson,
        }, ct);

    public Task<CompanionResponse> SetMapCalibrationAsync(double minX, double maxX, double minY, double maxY,
        CancellationToken ct = default) =>
        SendAsync("SET_MAP_CALIBRATION", new JsonObject
        {
            ["minX"] = minX, ["maxX"] = maxX, ["minY"] = minY, ["maxY"] = maxY,
        }, ct);

    /// <summary>
    /// creator self-service, query side. Only usable by a session
    /// whose own SteamID already matches an existing affiliate record
    /// (server-side gate; a non-creator session gets error:"NOT_A_CREATOR" —
    /// the panel calling this should already know not to be visible in
    /// that case via AccountInfoViewModel.IsContentCreator, but the server
    /// re-checks regardless).
    /// </summary>
    public Task<CompanionResponse> GetMyAffiliateAsync(CancellationToken ct = default) =>
        SendAsync("GET_MY_AFFILIATE", null, ct);

    /// <summary>
    /// creator self-service. Only usable by a session whose own
    /// SteamID already matches an existing affiliate record (server-side
    /// gate; a non-creator session gets error:"NOT_A_CREATOR"). Any
    /// argument left null/empty leaves that field unchanged.
    /// </summary>
    public Task<CompanionResponse> UpdateMyAffiliateAsync(string? link, string? platform, string? contentType,
        CancellationToken ct = default) =>
        SendAsync("UPDATE_MY_AFFILIATE", new JsonObject
        {
            ["link"] = link ?? string.Empty,
            ["platform"] = platform ?? string.Empty,
            ["contentType"] = contentType ?? string.Empty,
        }, ct);

    /// <summary>
    /// Full async teardown (cancel, close socket, wait briefly for the loop
    /// task, dispose). Safe to call from anywhere EXCEPT the UI thread
    /// synchronously (never `.Wait()`/`.Result` this) — see App.axaml.cs's
    /// ShutdownRequested handler, which intentionally calls the synchronous
    /// <see cref="Stop"/> instead for exactly that reason.
    /// </summary>
    public async ValueTask DisposeAsync()
    {
        Stop();
        if (_loopTask is not null)
        {
            try { await _loopTask.WaitAsync(TimeSpan.FromSeconds(2)).ConfigureAwait(false); }
            catch { /* best-effort shutdown */ }
        }
        _tcp?.Dispose();
        _lifetimeCts.Dispose();
    }
}
