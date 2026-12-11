namespace IsleCompanion.App.Services;

/// <summary>
/// Where the Companion server is, and whether the player is allowed to
/// choose.
///
/// <para>
/// <b>This is a BUILD-TIME decision, deliberately.</b> <see
/// cref="UseBakedInServer"/> is a compile-time constant, not a setting: a
/// server owner distributing this app to their own community wants a build
/// that can only ever talk to their server, and a general-purpose build
/// wants a server picker. Those are two different products, not two states
/// of one — so the switch is flipped in source and the app rebuilt, exactly
/// like plg_config.h's PLG_SERVER_HOST_DEFAULT / PLG_TCP_PORT_DEFAULT on
/// the native VOIP plugin side.
/// </para>
///
/// <para>
/// Making it a runtime setting was considered and rejected. A player on a
/// locked build who found the toggle could point the app anywhere, which
/// defeats the point of a locked build; and a toggle needing a restart to
/// take effect is just a worse version of rebuilding.
/// </para>
///
/// <para>
/// <b>UseBakedInServer = true</b> (a locked build for one community): the app opens straight into the main window against
/// <see cref="BakedInHost"/>:<see cref="BakedInPort"/>. <see cref="Select"/>
/// does nothing. No server chooser, no Log Out panel.
/// </para>
///
/// <para>
/// <b>UseBakedInServer = false</b> (the default in this release): the app opens on the server chooser
/// (direct connect, or a saved server list), and only builds the main
/// window once an endpoint has been picked. A Log Out panel appears under
/// Settings offering "back to the menu" or "quit to desktop".
/// </para>
///
/// <para>
/// An earlier revision of this file said the address was "NOT overridable
/// at runtime in any way". That is still true <i>of a baked-in build</i> —
/// what changed is that a build can now opt out of being one.
/// </para>
/// </summary>
public static class CompanionEndpoint
{
    // ── The build-time switch ────────────────────────────────────────────
    /// <summary>
    /// Flip to false and rebuild to ship a general-purpose client with a
    /// server chooser. See this class's own remarks.
    /// </summary>
    // PUBLIC RELEASE DEFAULT: false = general-purpose build that opens the server chooser.
    // Server owners who want a locked build for their own community: set this to true,
    // set BakedInHost/BakedInPort below to your server, and rebuild.
    public const bool UseBakedInServer = false;

    /// <summary>The only endpoint when <see cref="UseBakedInServer"/>; ignored entirely when it isn't.</summary>
    public const string BakedInHost = "127.0.0.1";   // placeholder; only used when UseBakedInServer = true
    public const int BakedInPort = 27021;

    // ── The endpoint actually in use ─────────────────────────────────────
    // ConnectionService reads these per connect attempt, inside its own
    // loop, rather than caching them at construction — so Select() taking
    // effect needs no cooperation from it beyond a fresh service being
    // built for the new session.

    /// <summary>The host the next connection attempt will use.</summary>
    public static string Host { get; private set; } = BakedInHost;

    /// <summary>The port the next connection attempt will use.</summary>
    public static int Port { get; private set; } = BakedInPort;

    /// <summary>
    /// Points the app at a chosen server. Called by the server chooser
    /// before a session's ConnectionService is built.
    ///
    /// A no-op on a baked-in build rather than an exception: the chooser
    /// never runs on one, so reaching here at all would be a wiring
    /// mistake, and quietly continuing to talk to the correct server beats
    /// crashing over it. It logs, so the mistake stays findable.
    /// </summary>
    public static void Select(string host, int port)
    {
        if (UseBakedInServer)
        {
            AppLogger.Warn("CompanionEndpoint.Select called on a baked-in build — ignoring. " +
                           "The server chooser should not be reachable in this configuration.");
            return;
        }

        Host = host;
        Port = port;
        AppLogger.Info($"Endpoint selected: {Host}:{Port}");
    }
}
