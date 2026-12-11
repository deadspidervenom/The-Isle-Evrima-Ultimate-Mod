namespace IsleCompanion.App.Utils;

/// <summary>
/// Formats a raw cumulative-seconds playtime total (player_data.json's
/// "playtimeTotalSec", surfaced via GET_ACCOUNT_INFO's "playtimeSec") into
/// a human-readable string that converts up through minutes -> hours ->
/// days -> months -> years as each threshold is crossed (e.g. 60 minutes
/// displays as "1h", not "60m"). Storage stays a single raw seconds count
/// server-side — see mod_companion_points.h's PlaytimeCache on the mod
/// side — this is purely a display-time conversion, not a storage format.
/// </summary>
public static class PlaytimeFormatter
{
    private const long SecPerMinute = 60;
    private const long SecPerHour = 60 * SecPerMinute;
    private const long SecPerDay = 24 * SecPerHour;

    // Calendar months/years are deliberately approximate (30/365 days) — a
    // playtime display doesn't need calendar-exact month lengths, just a
    // sensible "converts up" threshold at roughly the right scale.
    private const long SecPerMonth = 30 * SecPerDay;
    private const long SecPerYear = 365 * SecPerDay;

    /// <summary>
    /// Formats as the largest applicable unit plus the next unit down
    /// (e.g. "2y 3mo", "5d 4h", "3h 12m", "45m"). Anything under a minute
    /// displays as "&lt;1m" rather than a raw seconds count — seconds-level
    /// precision isn't meaningful at the "how long have I played" scale
    /// this is meant for.
    /// </summary>
    public static string Format(long totalSeconds)
    {
        if (totalSeconds < SecPerMinute) return "<1m";

        if (totalSeconds >= SecPerYear)
        {
            long years = totalSeconds / SecPerYear;
            long months = (totalSeconds % SecPerYear) / SecPerMonth;
            return months > 0 ? $"{years}y {months}mo" : $"{years}y";
        }
        if (totalSeconds >= SecPerMonth)
        {
            long months = totalSeconds / SecPerMonth;
            long days = (totalSeconds % SecPerMonth) / SecPerDay;
            return days > 0 ? $"{months}mo {days}d" : $"{months}mo";
        }
        if (totalSeconds >= SecPerDay)
        {
            long days = totalSeconds / SecPerDay;
            long hours = (totalSeconds % SecPerDay) / SecPerHour;
            return hours > 0 ? $"{days}d {hours}h" : $"{days}d";
        }
        if (totalSeconds >= SecPerHour)
        {
            long hours = totalSeconds / SecPerHour;
            long minutes = (totalSeconds % SecPerHour) / SecPerMinute;
            return minutes > 0 ? $"{hours}h {minutes}m" : $"{hours}h";
        }

        long onlyMinutes = totalSeconds / SecPerMinute;
        return $"{onlyMinutes}m";
    }
}
