using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.IO;
using System.Net.Http;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using Avalonia;
using Avalonia.Media.Imaging;
using Avalonia.Platform;
using Avalonia.Threading;
using IsleCompanion.App.Utils;

namespace IsleCompanion.App.Services;

/// <summary>
/// A loaded skin screenshot: a still picture, plus (for an animated GIF) every frame and its delay.
/// <see cref="Still"/> is always set and is what a non-animated image shows.
/// </summary>
public sealed class SkinScreenshot
{
    public required Bitmap Still { get; init; }
    public IReadOnlyList<Bitmap>? Frames { get; init; }
    public IReadOnlyList<int>? DelaysMs { get; init; }
    public bool IsAnimated => Frames is { Count: > 1 } && DelaysMs is { Count: > 1 };
}

/// <summary>
/// Fetches and caches the optional image a skin preset carries. Two sources:
///
///   * <c>etum:&lt;sha256&gt;.&lt;ext&gt;</c> - hosted by the ETUM server itself (the primary method). Fetched over the
///     companion connection in chunks via <see cref="SelfHostedFetcher"/>. The name is the hash of the content, so a
///     cached copy can never be stale.
///   * <c>https://...</c> - any image host, Imgur included (optional). https only.
///
/// Lazy and optional: only presets that carry a reference ever cause a fetch. Never throws - a dead link, a missing
/// file or a non-image just yields null and the tile shows no picture. An image is written to the disk cache only
/// after it has actually decoded. Animated GIFs are decoded with <see cref="GifDecoder"/> (Avalonia's own Bitmap would
/// only ever show the first frame) into pre-built frames that <see cref="GifPlayer"/> swaps on a timer.
/// </summary>
public static class SkinScreenshotCache
{
    private const long MaxBytes = 8L * 1024 * 1024;
    private const int GifMaxFrames = 120;
    private const int GifMaxWidth = 480;
    private const int GifMaxPixels = 400 * 300;      // frames x pixels x 4 bytes bounds animation memory (~57 MB worst case)

    private static readonly Regex SelfHostedRef = new(@"^etum:[0-9a-f]{64}\.(png|jpg|gif|webp)$", RegexOptions.Compiled);

    private static readonly HttpClient Http = CreateClient();
    private static readonly SemaphoreSlim Gate = new(3);                       // at most 3 downloads at once
    private static readonly ConcurrentDictionary<string, Task<SkinScreenshot?>> Memory = new();

    /// <summary>
    /// Set by the composition root to the live connection's chunked "GET_SKIN_IMAGE" download. Null / throwing (not
    /// connected, signed out) just means self-hosted images can't load right now.
    /// </summary>
    public static Func<string, Task<byte[]?>>? SelfHostedFetcher { get; set; }

    public static bool IsSelfHosted(string? url) => url is not null && SelfHostedRef.IsMatch(url);

    private static HttpClient CreateClient()
    {
        var c = new HttpClient { Timeout = TimeSpan.FromSeconds(15) };
        c.DefaultRequestHeaders.UserAgent.ParseAdd("IsleCompanion-SkinScreenshots/1.0");
        return c;
    }

    private static string CacheDir => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "IsleCompanion", "skin-shots");

    /// <summary>The loaded image for <paramref name="url"/>, or null. Repeat calls share one in-flight load; failures are not remembered, so a retry later can succeed.</summary>
    public static Task<SkinScreenshot?> GetAsync(string? url)
    {
        if (string.IsNullOrWhiteSpace(url)) return Task.FromResult<SkinScreenshot?>(null);
        var key = url.Trim();
        var task = Memory.GetOrAdd(key, k => LoadAsync(k));
        _ = task.ContinueWith(t =>
        {
            if (t.IsFaulted || t.IsCanceled || t.Result is null) Memory.TryRemove(key, out _);
        }, TaskScheduler.Default);
        return task;
    }

    private static async Task<SkinScreenshot?> LoadAsync(string url)
    {
        try
        {
            bool selfHosted = IsSelfHosted(url);
            // External links: https only, no user-info (the server enforces the same; this is the second lock).
            if (!selfHosted &&
                !(Uri.TryCreate(url, UriKind.Absolute, out var u) && u.Scheme == Uri.UriSchemeHttps && string.IsNullOrEmpty(u.UserInfo)))
                return null;

            Directory.CreateDirectory(CacheDir);
            var file = Path.Combine(CacheDir, Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(url))) + ".img");

            if (File.Exists(file))
            {
                try
                {
                    var cached = Decode(await File.ReadAllBytesAsync(file).ConfigureAwait(false));
                    if (cached is not null) return cached;
                }
                catch { /* fall through and fetch again */ }
                try { File.Delete(file); } catch { }
            }

            await Gate.WaitAsync().ConfigureAwait(false);
            try
            {
                var bytes = selfHosted ? await FetchSelfHostedAsync(url).ConfigureAwait(false)
                                       : await DownloadAsync(new Uri(url)).ConfigureAwait(false);
                if (bytes is null || bytes.Length == 0 || bytes.Length > MaxBytes) return null;

                var shot = Decode(bytes);                    // null if it isn't a decodable image - nothing gets cached
                if (shot is null) return null;
                try { File.WriteAllBytes(file, bytes); } catch { /* cache is best-effort */ }
                return shot;
            }
            finally { Gate.Release(); }
        }
        catch (Exception ex)
        {
            AppLogger.Warn($"[SkinScreenshots] Couldn't load {url}", ex);
            return null;
        }
    }

    private static async Task<byte[]?> FetchSelfHostedAsync(string reference)
    {
        var fetch = SelfHostedFetcher;
        if (fetch is null) return null;
        return await fetch(reference).ConfigureAwait(false);
    }

    private static async Task<byte[]?> DownloadAsync(Uri uri)
    {
        using var resp = await Http.GetAsync(uri, HttpCompletionOption.ResponseHeadersRead).ConfigureAwait(false);
        if (!resp.IsSuccessStatusCode) return null;
        if (resp.Content.Headers.ContentLength is long len && len > MaxBytes) return null;

        using var ms = new MemoryStream();
        using var net = await resp.Content.ReadAsStreamAsync().ConfigureAwait(false);
        var buf = new byte[81920];
        int n;
        while ((n = await net.ReadAsync(buf.AsMemory(0, buf.Length)).ConfigureAwait(false)) > 0)
        {
            ms.Write(buf, 0, n);
            if (ms.Length > MaxBytes) return null;
        }
        return ms.ToArray();
    }

    /// <summary>Decodes image bytes: an animated GIF becomes frames + delays, anything else a single Bitmap.</summary>
    private static SkinScreenshot? Decode(byte[] bytes)
    {
        try
        {
            if (bytes.Length > 6 && bytes[0] == 'G' && bytes[1] == 'I' && bytes[2] == 'F')
            {
                var gif = GifDecoder.Decode(bytes, GifMaxWidth, GifMaxFrames, GifMaxPixels);
                if (gif is not null && gif.IsAnimated)
                {
                    var frames = new List<Bitmap>(gif.Frames.Count);
                    var delays = new List<int>(gif.Frames.Count);
                    foreach (var f in gif.Frames)
                    {
                        frames.Add(ToBitmap(f.Rgba, gif.Width, gif.Height));
                        delays.Add(Math.Max(20, f.DelayMs));      // no faster than 50 fps - a timer can't honour less anyway
                    }
                    return new SkinScreenshot { Still = frames[0], Frames = frames, DelaysMs = delays };
                }
            }
            using var ms = new MemoryStream(bytes);
            return new SkinScreenshot { Still = new Bitmap(ms) };       // throws if it isn't an image - caught below
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[SkinScreenshots] Image didn't decode", ex);
            return null;
        }
    }

    /// <summary>Straight RGBA -> the premultiplied BGRA a WriteableBitmap wants.</summary>
    private static Bitmap ToBitmap(byte[] rgba, int w, int h)
    {
        var bgra = new byte[rgba.Length];
        for (int i = 0; i < rgba.Length; i += 4)
        {
            int a = rgba[i + 3];
            bgra[i]     = (byte)(rgba[i + 2] * a / 255);
            bgra[i + 1] = (byte)(rgba[i + 1] * a / 255);
            bgra[i + 2] = (byte)(rgba[i]     * a / 255);
            bgra[i + 3] = (byte)a;
        }
        var wb = new WriteableBitmap(new PixelSize(w, h), new Vector(96, 96), PixelFormat.Bgra8888, AlphaFormat.Premul);
        using (var fb = wb.Lock())
        {
            for (int y = 0; y < h; y++)
                Marshal.Copy(bgra, y * w * 4, fb.Address + y * fb.RowBytes, w * 4);
        }
        return wb;
    }
}

/// <summary>
/// Plays a decoded GIF by swapping the frame shown on its owner. One DispatcherTimer per animation, started on the UI
/// thread. It holds its owner only weakly and stops itself once the owner is collected, so rebuilding a list of
/// tiles (a refresh) can't leak running timers.
/// </summary>
public static class GifPlayer
{
    /// <summary>Starts playing <paramref name="shot"/> on <paramref name="owner"/>; dispose the result to stop early. Must be called on the UI thread.</summary>
    public static IDisposable Start<T>(T owner, SkinScreenshot shot, Action<T, Bitmap> show) where T : class
    {
        var frames = shot.Frames!;
        var delays = shot.DelaysMs!;
        var weak = new WeakReference<T>(owner);
        int index = 0;
        var timer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(delays[0]) };
        timer.Tick += (_, _) =>
        {
            if (!weak.TryGetTarget(out var o)) { timer.Stop(); return; }
            index = (index + 1) % frames.Count;
            show(o, frames[index]);
            timer.Interval = TimeSpan.FromMilliseconds(delays[index]);
        };
        timer.Start();
        return new Handle(timer);
    }

    private sealed class Handle : IDisposable
    {
        private readonly DispatcherTimer _timer;
        public Handle(DispatcherTimer t) => _timer = t;
        public void Dispose() => _timer.Stop();
    }
}
