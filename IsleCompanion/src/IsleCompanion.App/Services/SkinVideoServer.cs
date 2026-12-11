using System;
using System.Net;
using System.Net.Sockets;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using IsleCompanion.App.Utils;

namespace IsleCompanion.App.Services;

/// <summary>
/// Serves the ONE tiny page that hosts a skin's embedded YouTube player, on a random
/// loopback port, for as long as the player window is open. A page served over http://localhost gives YouTube the real
/// origin its embed needs (the Content Creator viewer works the same way).
///
/// Locked down on purpose, because the video link started life as text someone typed:
///   * the page is built from a validated 11-character video id ONLY - the original link text never reaches it;
///   * the iframe is pinned to https://www.youtube-nocookie.com/embed/&lt;id&gt; and sandboxed (no top-level navigation,
///     no popups, no forms, no downloads), so nothing inside it can send the window anywhere else;
///   * a Content-Security-Policy allows exactly that one frame source and nothing else (no scripts, no images, no
///     connections from our own page);
///   * the listener is loopback-only, answers GET for one unguessable path, and 404s everything else.
/// </summary>
public sealed class SkinVideoServer : IDisposable
{
    private readonly HttpListener _listener = new();
    private readonly CancellationTokenSource _cts = new();
    private readonly string _path;
    private readonly byte[] _html;

    /// <summary>The address the player window should load.</summary>
    public Uri Url { get; }

    public SkinVideoServer(string videoId)
    {
        if (!YouTubeLink.IsValidVideoId(videoId)) throw new ArgumentException("Not a valid YouTube video id.", nameof(videoId));

        var token = Convert.ToHexString(RandomNumberGenerator.GetBytes(16)).ToLowerInvariant();
        _path = $"/{token}/player.html";
        _html = Encoding.UTF8.GetBytes(BuildHtml(videoId));

        var probe = new TcpListener(IPAddress.Loopback, 0);
        probe.Start();
        int port = ((IPEndPoint)probe.LocalEndpoint).Port;
        probe.Stop();

        _listener.Prefixes.Add($"http://localhost:{port}/");
        _listener.Start();
        Url = new Uri($"http://localhost:{port}{_path}");
        _ = Task.Run(() => ServeAsync(_cts.Token));
    }

    // The id is validated to [A-Za-z0-9_-]{11} before it gets here, so nothing in it can break out of the attribute.
    private static string BuildHtml(string id) => $$"""
        <!DOCTYPE html>
        <html><head><meta charset="utf-8">
        <meta name="referrer" content="strict-origin-when-cross-origin">
        <style>html,body{margin:0;height:100%;background:#000;overflow:hidden}iframe{position:absolute;inset:0;width:100%;height:100%;border:0}</style>
        </head><body>
        <iframe src="https://www.youtube-nocookie.com/embed/{{id}}?autoplay=1&amp;rel=0&amp;modestbranding=1&amp;playsinline=1"
                sandbox="allow-scripts allow-same-origin allow-presentation"
                allow="autoplay; encrypted-media; picture-in-picture; fullscreen"
                referrerpolicy="strict-origin-when-cross-origin" allowfullscreen></iframe>
        </body></html>
        """;

    private async Task ServeAsync(CancellationToken ct)
    {
        while (!ct.IsCancellationRequested && _listener.IsListening)
        {
            HttpListenerContext ctx;
            try { ctx = await _listener.GetContextAsync().ConfigureAwait(false); }
            catch { break; }                                           // listener stopped

            try
            {
                var req = ctx.Request;
                var res = ctx.Response;
                bool ok = req.IsLocal && req.HttpMethod == "GET" && req.Url is not null && req.Url.AbsolutePath == _path;
                if (!ok) { res.StatusCode = 404; res.Close(); continue; }

                res.StatusCode = 200;
                res.ContentType = "text/html; charset=utf-8";
                res.Headers["Content-Security-Policy"] =
                    "default-src 'none'; frame-src https://www.youtube-nocookie.com; style-src 'unsafe-inline'; base-uri 'none'; form-action 'none'";
                res.Headers["X-Content-Type-Options"] = "nosniff";
                res.Headers["Referrer-Policy"] = "strict-origin-when-cross-origin";
                res.Headers["Cache-Control"] = "no-store";
                res.ContentLength64 = _html.Length;
                await res.OutputStream.WriteAsync(_html, ct).ConfigureAwait(false);
                res.Close();
            }
            catch { try { ctx.Response.Abort(); } catch { } }
        }
    }

    private int _disposed;

    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;   // idempotent: a window can be closed and finalised more than once
        _cts.Cancel();
        try { _listener.Stop(); } catch { }
        try { _listener.Close(); } catch { }
        _cts.Dispose();
    }
}
