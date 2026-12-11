namespace IsleCompanion.App.Models;

/// <summary>
/// Static game reference data shared by the dino detail view and the in-game overlays (Prime tracker, mutation
/// tracker), so the two can never drift apart. Moved here verbatim from DinoDetailViewModel.
/// </summary>
public static class DinoReference
{
    /// <summary>Growth (0.75 = 75 percent) at or above this, combined with eligiblePrime.isEligiblePrime, counts as having become Prime.</summary>
    public const double PrimeGrowthThreshold = 0.75;

    /// <summary>The 10 Prime-eligibility conditions: display label and the JSON key under "eligiblePrime" (cond1..cond10).</summary>
    public static readonly (string Label, string Key)[] PrimeConditions =
    {
        ("Visited Sanctuary as Juvenile", "cond1"),
        ("Got Nested In", "cond2"),
        ("Got Perfect Diet", "cond3"),
        ("Visited Mass Migration Zone", "cond4"),
        ("Visited 2 Migration Zones", "cond5"),
        ("Visited 4 Patrol Zones", "cond6"),
        ("Never Infertile", "cond7"),
        ("Never Got Muscle Spasms", "cond8"),
        ("Reach Subadult", "cond9"),
        ("Small-Species Auto Condition", "cond10"),
    };

    /// <summary>The server's custom prime conditions, set whenever session info arrives.</summary>
    public static CustomPrimeInfo CustomPrime { get; set; } = CustomPrimeInfo.Disabled;

    /// <summary>The custom slot for a "condN" key, or null when the game's own condition applies.</summary>
    private static CustomPrimeSlot? SlotFor(string key)
    {
        var info = CustomPrime;
        if (!info.Enabled || !key.StartsWith("cond") || !int.TryParse(key.AsSpan(4), out var n)) return null;
        foreach (var s in info.Slots) if (s.Slot == n && !string.IsNullOrEmpty(s.Name)) return s;
        return null;
    }

    /// <summary>
    /// The ten conditions. A condition the server has replaced is named after its
    /// task (kept short so it fits on one line); the rest keep the game's name.
    /// </summary>
    public static (string Label, string Key)[] GetPrimeConditions()
    {
        if (!CustomPrime.Enabled) return PrimeConditions;
        var copy = ((string Label, string Key)[])PrimeConditions.Clone();
        for (int i = 0; i < copy.Length; i++)
            if (SlotFor(copy[i].Key) is { } slot) copy[i].Label = slot.Name;
        return copy;
    }

    /// <summary>
    /// How to unlock a custom condition, with the player's progress, or empty for the
    /// game's own conditions. Shown in the value column, which wraps, rather than in
    /// the one-line label.
    /// </summary>
    public static string PrimeHint(string key)
    {
        if (SlotFor(key) is not { } s) return string.Empty;
        if (string.IsNullOrEmpty(s.HowTo)) return s.Progress;
        return string.IsNullOrEmpty(s.Progress) ? s.HowTo : $"{s.HowTo} ({s.Progress})";
    }

    /// <summary>Just the player's progress on a custom condition (short enough for a one-line overlay), or empty.</summary>
    public static string CustomPrimeProgress(string key) => SlotFor(key)?.Progress ?? string.Empty;

    /// <summary>
    /// The specific mutations the game gates behind a real in-play task ("unlockRequiredMutations" holds the ones a dino
    /// has earned), with who can have them and how to unlock each. Subject to going stale after a game patch.
    /// </summary>
    public static readonly (string Name, string Restriction, string HowToUnlock)[] UnlockableMutations =
    {
        ("Augmented Tapetum", "Carnivore", "Kill 5 players at night (unlocks on Slot 2)"),
        ("Enhanced Digestion", "", "Have nutrients for 60 consecutive minutes (unlocks on Slots 2/3)"),
        ("Heightened Ghrelin", "", "Maintain hunger above 80% for 30 minutes (unlocks on Slot 2)"),
        ("Multichambered Lungs", "", "Drain 4,500 stamina sprinting or fast-swimming (unlocks on Slots 2/3)"),
        ("Osteophagic", "Carnivore", "Eat bones while you have a broken bone"),
        ("Parthenogenesis", "Female Only", "Unlocks on Slot 2"),
        ("Prolific Reproduction", "Female Only", "Raise multiple offspring (unlocks on Slot 2)"),
        ("Reinforced Tendons", "", "Jump 50 times"),
        ("Reniculate Kidneys", "", "Lose a cumulative 1,250 thirst drinking saltwater (unlocks on Slots 2/3)"),
    };
}
