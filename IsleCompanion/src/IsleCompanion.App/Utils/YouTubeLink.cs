using System;
using System.Collections.Generic;
using System.Text.RegularExpressions;

namespace IsleCompanion.App.Utils;

/// <summary>
/// Recognises YouTube links so a skin can carry a video instead of a picture - and is deliberately
/// strict, because a link is attacker-influenced text. A link only counts when ALL of these hold:
///   * https (never http), no user-info ("youtube.com@evil.example"), no explicit port;
///   * the host is EXACTLY one of YouTube's own (no "any subdomain", no lookalikes like youtube.com.evil.example);
///   * a real 11-character video id ([A-Za-z0-9_-]) can be extracted from a known path shape.
/// Everything downstream (thumbnail, embedded player) is then built from that id alone - the text the admin typed is
/// never used as a URL again. The server applies the same rules and stores a canonical https://www.youtube.com/watch?v=ID.
/// </summary>
public static class YouTubeLink
{
    private static readonly Regex VideoId = new(@"^[A-Za-z0-9_-]{11}$", RegexOptions.Compiled);

    private static readonly HashSet<string> Hosts = new(StringComparer.Ordinal)
    {
        "youtube.com", "www.youtube.com", "m.youtube.com", "music.youtube.com",
        "youtu.be", "www.youtu.be",
        "youtube-nocookie.com", "www.youtube-nocookie.com",
    };

    /// <summary>True for a bare, already-validated video id.</summary>
    public static bool IsValidVideoId(string? id) => id is not null && VideoId.IsMatch(id);

    /// <summary>youtube.com/watch?v=ID, /shorts/ID, /embed/ID, /live/ID, /v/ID, and youtu.be/ID.</summary>
    public static bool TryGetVideoId(string? url, out string id)
    {
        id = string.Empty;
        if (string.IsNullOrWhiteSpace(url) || !Uri.TryCreate(url.Trim(), UriKind.Absolute, out var u)) return false;
        if (u.Scheme != Uri.UriSchemeHttps) return false;
        if (!string.IsNullOrEmpty(u.UserInfo) || !u.IsDefaultPort) return false;

        var host = u.Host.ToLowerInvariant();
        if (!Hosts.Contains(host)) return false;

        string? candidate = null;
        var parts = u.AbsolutePath.Trim('/').Split('/', StringSplitOptions.RemoveEmptyEntries);

        if (host == "youtu.be" || host == "www.youtu.be")
        {
            if (parts.Length >= 1) candidate = parts[0];
        }
        else if (parts.Length >= 2 && (parts[0] is "shorts" or "embed" or "live" or "v"))
        {
            candidate = parts[1];
        }
        else if (parts.Length == 1 && parts[0] == "watch")
        {
            foreach (var pair in u.Query.TrimStart('?').Split('&', StringSplitOptions.RemoveEmptyEntries))
            {
                var kv = pair.Split('=', 2);
                if (kv.Length == 2 && kv[0] == "v") { candidate = Uri.UnescapeDataString(kv[1]); break; }
            }
        }

        if (candidate is null || !VideoId.IsMatch(candidate)) return false;
        id = candidate;
        return true;
    }

    public static string ThumbnailUrl(string id) => $"https://img.youtube.com/vi/{id}/hqdefault.jpg";

    public static string WatchUrl(string id) => $"https://www.youtube.com/watch?v={id}";
}
