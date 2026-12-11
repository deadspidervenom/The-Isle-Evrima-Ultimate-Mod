using System;
using System.Collections.Generic;
using System.Text.Json.Nodes;
using IsleCompanion.App.Models;

namespace IsleCompanion.App.Utils;

public sealed record PrimeCondition(string Label, bool Done);

public sealed record PrimeProgress(
    bool HasDino,
    string Species,
    IReadOnlyList<PrimeCondition> Conditions,
    int DoneCount,
    bool IsEligible,
    double Growth,
    bool BecamePrime)
{
    public static PrimeProgress None { get; } = new(false, string.Empty, Array.Empty<PrimeCondition>(), 0, false, 0, false);
}

public sealed record MutationEntry(string Name, string Restriction, string HowToUnlock, bool Unlocked);

public sealed record MutationSlot(string Label, string Name);

public sealed record MutationProgress(
    bool HasDino,
    string Species,
    IReadOnlyList<MutationEntry> Entries,
    int UnlockedCount,
    IReadOnlyList<MutationSlot> ActiveSlots,
    IReadOnlyList<string> OtherUnlocked)
{
    public static MutationProgress None { get; } = new(false, string.Empty, Array.Empty<MutationEntry>(), 0, Array.Empty<MutationSlot>(), Array.Empty<string>());
}

/// <summary>
/// [Overlays] Turns the live dino snapshot (the same JSON GET_MY_LIVE_DINO returns, already shown on the Account Info
/// page) into exactly what the Prime and mutation overlays draw. Pure functions: no UI, no network - everything an
/// overlay shows arrives over the existing server connection, nothing is read from the game.
/// </summary>
public static class OverlayData
{
    public static PrimeProgress BuildPrime(JsonObject? snapshot)
    {
        if (snapshot is null) return PrimeProgress.None;

        var p = Obj(snapshot, "eligiblePrime");
        var conditions = new List<PrimeCondition>(DinoReference.PrimeConditions.Length);
        int done = 0;
        foreach (var (label, key) in DinoReference.GetPrimeConditions())
        {
            bool ok = p is not null && Bl(p, key);
            if (ok) done++;
            // The custom condition shows its progress next to the name until it is done.
            string progress = ok ? string.Empty : DinoReference.CustomPrimeProgress(key);
            conditions.Add(new PrimeCondition(progress.Length == 0 ? label : $"{label} — {progress}", ok));
        }

        bool eligible = p is not null && Bl(p, "isEligiblePrime");
        double growth = Num(snapshot, "growth");
        return new PrimeProgress(
            HasDino: true,
            Species: SpeciesFromClassPath(Str(snapshot, "classPath")),
            Conditions: conditions,
            DoneCount: done,
            IsEligible: eligible,
            Growth: growth,
            BecamePrime: eligible && growth >= DinoReference.PrimeGrowthThreshold);
    }

    public static MutationProgress BuildMutations(JsonObject? snapshot)
    {
        if (snapshot is null) return MutationProgress.None;

        var unlocked = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var req = Obj(snapshot, "mutationRequirements");
        if (req is not null && Arr(req, "unlockRequiredMutations") is { } arr)
            foreach (var v in arr)
                if (Str(v) is { Length: > 0 } name) unlocked.Add(name);

        var entries = new List<MutationEntry>(DinoReference.UnlockableMutations.Length);
        int count = 0;
        var known = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var (name, restriction, how) in DinoReference.UnlockableMutations)
        {
            known.Add(name);
            bool ok = unlocked.Contains(name);
            if (ok) count++;
            entries.Add(new MutationEntry(name, restriction, how, ok));
        }

        // Earned but not on the curated list (the list can lag a game patch): show them rather than silently drop them.
        var other = new List<string>();
        foreach (var name in unlocked)
            if (!known.Contains(name)) other.Add(name);
        other.Sort(StringComparer.OrdinalIgnoreCase);

        var active = new List<MutationSlot>();
        var m = Obj(snapshot, "mutations");
        if (m is not null)
        {
            foreach (var (label, key) in SlotKeys)
            {
                var value = Str(m, key);
                if (value.Length > 0) active.Add(new MutationSlot(label, value));
            }
        }

        return new MutationProgress(true, SpeciesFromClassPath(Str(snapshot, "classPath")), entries, count, active, other);
    }

    private static readonly (string Label, string Key)[] SlotKeys =
    {
        ("Slot 1", "slot1"), ("Slot 2", "slot2"), ("Slot 3", "slot3"), ("Slot 4", "slot4"),
        ("Parent 1", "parentSlot1"), ("Parent 2", "parentSlot2"), ("Parent 3", "parentSlot3"), ("Parent 4", "parentSlot4"),
        ("Elder 1A", "elderSlot1A"), ("Elder 2A", "elderSlot2A"), ("Elder 3A", "elderSlot3A"), ("Elder 4A", "elderSlot4A"),
        ("Elder 1B", "elderSlot1B"), ("Elder 2B", "elderSlot2B"), ("Elder 3B", "elderSlot3B"), ("Elder 4B", "elderSlot4B"),
    };

    /// <summary>"/Game/.../BP_Pteranodon.BP_Pteranodon_C" -> "Pteranodon"; falls back to the raw text rather than guessing.</summary>
    public static string SpeciesFromClassPath(string classPath)
    {
        if (string.IsNullOrEmpty(classPath)) return "Unknown";
        string tail = classPath.Contains('.') ? classPath[(classPath.LastIndexOf('.') + 1)..] : classPath;
        if (tail.EndsWith("_C", StringComparison.Ordinal)) tail = tail[..^2];
        if (tail.StartsWith("BP_", StringComparison.OrdinalIgnoreCase)) tail = tail[3..];
        return string.IsNullOrEmpty(tail) ? classPath : tail;
    }

    private static JsonObject? Obj(JsonObject root, string key) { try { return root[key] as JsonObject; } catch { return null; } }
    private static JsonArray? Arr(JsonObject root, string key) { try { return root[key] as JsonArray; } catch { return null; } }
    private static bool Bl(JsonObject root, string key) { try { return root[key]?.GetValue<bool>() ?? false; } catch { return false; } }
    private static double Num(JsonObject root, string key) { try { return root[key]?.GetValue<double>() ?? 0; } catch { return 0; } }
    private static string Str(JsonObject root, string key) { try { return root[key]?.GetValue<string>() ?? string.Empty; } catch { return string.Empty; } }
    private static string Str(JsonNode? n) { try { return n?.GetValue<string>() ?? string.Empty; } catch { return string.Empty; } }
}
