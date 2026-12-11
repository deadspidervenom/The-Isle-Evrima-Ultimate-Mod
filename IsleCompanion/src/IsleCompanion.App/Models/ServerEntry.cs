using System;
using System.Text.Json.Nodes;

namespace IsleCompanion.App.Models;

/// <summary>
/// One saved server in the chooser's list. Only exists on builds where
/// <see cref="Services.CompanionEndpoint.UseBakedInServer"/> is false — a
/// baked-in build has exactly one server and no list.
///
/// <see cref="Id"/> rather than keying on the display name: the name is the
/// one field a player is most likely to edit, and an edit that changes the
/// key turns "rename this server" into "delete one and add another",
/// silently losing whichever selection was pointing at it.
/// </summary>
public sealed class ServerEntry
{
    public required string Id { get; init; }
    public required string DisplayName { get; set; }
    public required string Host { get; set; }
    public required int Port { get; set; }

    /// <summary>What the list row shows under the name.</summary>
    public string EndpointLabel => $"{Host}:{Port}";

    public static ServerEntry New(string displayName, string host, int port) => new()
    {
        Id = Guid.NewGuid().ToString("N"),
        DisplayName = displayName,
        Host = host,
        Port = port,
    };

    public JsonObject ToJson() => new()
    {
        ["id"] = Id,
        ["displayName"] = DisplayName,
        ["host"] = Host,
        ["port"] = Port,
    };

    /// <summary>
    /// Returns null for an entry that can't be used — a missing host or a
    /// port outside 1-65535. A corrupt or hand-edited servers.json should
    /// cost the player that one row, not the whole list.
    ///
    /// A missing id is repaired rather than rejected: it's the only field a
    /// human editing the file by hand would not think to write, and one can
    /// be minted with no loss of meaning.
    /// </summary>
    public static ServerEntry? FromJson(JsonObject o)
    {
        var host = o["host"]?.GetValue<string>() ?? string.Empty;
        if (string.IsNullOrWhiteSpace(host)) return null;

        int port;
        try { port = o["port"]?.GetValue<int>() ?? 0; }
        catch { return null; }
        if (port <= 0 || port > 65535) return null;

        var id = o["id"]?.GetValue<string>();
        if (string.IsNullOrWhiteSpace(id)) id = Guid.NewGuid().ToString("N");

        var name = o["displayName"]?.GetValue<string>();
        if (string.IsNullOrWhiteSpace(name)) name = $"{host}:{port}";

        return new ServerEntry
        {
            Id = id,
            DisplayName = name,
            Host = host,
            Port = port,
        };
    }
}
