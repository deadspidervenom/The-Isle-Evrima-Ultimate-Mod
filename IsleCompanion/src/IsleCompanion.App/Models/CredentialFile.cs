namespace IsleCompanion.App.Models;

/// <summary>
/// Which of the two stored hashes the server is currently accepting for
/// this SteamID.
/// </summary>
public enum HashSource
{
    Machine,
    Mumble,
}

/// <summary>
/// Mirrors config\credentials.ini. Deliberately holds NO ip/port
/// fields — the connection target is hardcoded at build time
/// (<see cref="Services.CompanionEndpoint"/>), never stored anywhere,
/// kept fully separate from identity per the project's explicit split.
/// </summary>
public sealed class CredentialFile
{
    /// <summary>Resolved once the server tells us who we are. Empty until then.</summary>
    public string SteamId64 { get; set; } = string.Empty;

    /// <summary>
    /// Always computed and stored unconditionally, VOIP installed or not.
    /// Hex string.
    /// </summary>
    public string MachineHash { get; set; } = string.Empty;

    /// <summary>
    /// Stored whenever the server is able to resolve one via the IP-match
    /// piggyback, independent of whether it's the currently active
    /// source. Empty if never resolved yet.
    /// </summary>
    public string MumbleHash { get; set; } = string.Empty;

    /// <summary>Which stored hash the server last told us it's currently accepting.</summary>
    public HashSource HashSource { get; set; } = HashSource.Machine;

    /// <summary>
    /// True once SteamId64 has been resolved at least once. Distinct from
    /// "rejected" — this is the pre-first-link "waiting to link" state
    /// never true before the server has told us who we are.
    /// </summary>
    public bool HasLinkedOnce => !string.IsNullOrWhiteSpace(SteamId64);
}
