using System;
using System.Collections.Generic;
using System.Text.Json.Nodes;

namespace IsleCompanion.App.Models;

/// <summary>One admin-made Custom Zone, in world units.</summary>
public sealed class CustomZoneInfo
{
    public int Id { get; set; }
    public string Name { get; set; } = "Zone";
    /// <summary>"circle" or "box".</summary>
    public string Shape { get; set; } = "circle";
    public double X { get; set; }
    public double Y { get; set; }
    /// <summary>Circle radius, or box half-width.</summary>
    public double Rx { get; set; } = 5000;
    /// <summary>Box half-height. Ignored for circles.</summary>
    public double Ry { get; set; } = 5000;
    public string Color { get; set; } = "#FF8C00";
}

/// <summary>One prime condition the server has replaced with its own task.</summary>
public sealed class CustomPrimeSlot
{
    /// <summary>Condition number, 1 to 10.</summary>
    public int Slot { get; init; }
    public string Key { get; init; } = "";
    public string Name { get; init; } = "";
    public string HowTo { get; init; } = "";
    public string Progress { get; init; } = "";
    public bool Done { get; init; }
}

/// <summary>
/// The server's custom prime conditions, from GET_SESSION_INFO's "customPrime"
/// object: which of the ten conditions have a task, what each is called, how
/// to unlock it, this player's progress this life, and the Custom Zones when a
/// slot uses them.
/// </summary>
public sealed class CustomPrimeInfo
{
    public static readonly CustomPrimeInfo Disabled = new();

    public bool Enabled { get; init; }
    /// <summary>The conditions that have a task, in condition order.</summary>
    public IReadOnlyList<CustomPrimeSlot> Slots { get; init; } = Array.Empty<CustomPrimeSlot>();
    /// <summary>True when a slot uses custom_zones, so players should see the zones.</summary>
    public bool ZonesActive { get; init; }
    /// <summary>How many zones a player must visit. 0 means all of them.</summary>
    public int Required { get; init; }
    public IReadOnlyList<CustomZoneInfo> Zones { get; init; } = Array.Empty<CustomZoneInfo>();
    public IReadOnlyCollection<int> Visited { get; init; } = Array.Empty<int>();

    public static CustomPrimeInfo Parse(JsonNode? node)
    {
        if (node is not JsonObject o || !(o["enabled"]?.GetValue<bool>() ?? false)) return Disabled;

        var zones = new List<CustomZoneInfo>();
        if (o["zones"] is JsonArray za)
        {
            foreach (var n in za)
            {
                if (n is not JsonObject z) continue;
                zones.Add(new CustomZoneInfo
                {
                    Id = z["id"]?.GetValue<int>() ?? 0,
                    Name = z["name"]?.GetValue<string>() ?? "Zone",
                    Shape = z["shape"]?.GetValue<string>() ?? "circle",
                    X = z["x"]?.GetValue<double>() ?? 0,
                    Y = z["y"]?.GetValue<double>() ?? 0,
                    Rx = z["rx"]?.GetValue<double>() ?? 5000,
                    Ry = z["ry"]?.GetValue<double>() ?? 5000,
                    Color = z["color"]?.GetValue<string>() ?? "#FF8C00",
                });
            }
        }

        var visited = new List<int>();
        if (o["visited"] is JsonArray va)
            foreach (var n in va) if (n is not null) visited.Add(n.GetValue<int>());

        var slots = new List<CustomPrimeSlot>();
        if (o["slots"] is JsonArray sa)
        {
            foreach (var n in sa)
            {
                if (n is not JsonObject so) continue;
                slots.Add(new CustomPrimeSlot
                {
                    Slot = so["slot"]?.GetValue<int>() ?? 0,
                    Key = so["key"]?.GetValue<string>() ?? "",
                    Name = so["name"]?.GetValue<string>() ?? "",
                    HowTo = so["howTo"]?.GetValue<string>() ?? "",
                    Progress = so["progress"]?.GetValue<string>() ?? "",
                    Done = so["done"]?.GetValue<bool>() ?? false,
                });
            }
        }

        return new CustomPrimeInfo
        {
            Enabled = true,
            Slots = slots,
            ZonesActive = o["zonesActive"]?.GetValue<bool>() ?? false,
            Required = o["required"]?.GetValue<int>() ?? 0,
            Zones = zones,
            Visited = visited,
        };
    }
}
