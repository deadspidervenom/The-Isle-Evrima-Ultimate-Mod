using System.Collections.ObjectModel;
using IsleCompanion.App.Models;
using System.Globalization;
using System.Text.Json.Nodes;

namespace IsleCompanion.App.ViewModels.Shared;

/// <summary>One labeled stat row in a DinoDetailGroupViewModel — purely display, no editing (unlike the admin restore edit UI's EditableSnapshotField).</summary>
public sealed class DinoDetailRowViewModel
{
    public required string Label { get; init; }
    public required string Value { get; init; }

    /// <summary>
    /// True only for fields meant to be selectable/copyable (currently
    /// just Skin Code — a value someone would actually want to copy
    /// elsewhere, unlike a health number or a yes/no). The view renders
    /// this as a SelectableTextBlock instead of a plain TextBlock when true.
    /// </summary>
    public bool IsSelectable { get; init; }
}

/// <summary>One labeled section (e.g. "Nutrients", "Prime Eligibility") in a DinoDetailViewModel.</summary>
public sealed class DinoDetailGroupViewModel
{
    public required string Title { get; init; }
    public required ObservableCollection<DinoDetailRowViewModel> Rows { get; init; }
}

/// <summary>
/// Read-only "how well you did" stat breakdown for one dino snapshot —
/// shared by the Dead Dinos panel's row-click popup and Account Info's
/// active-dino card (which adds an extra "Vitals" group up top; see
/// <see cref="FromSnapshot"/>'s includeVitals parameter). Built entirely
/// from the raw DinoFullSnapshot JSON blob (GET_MY_DEAD_DINO_DETAIL /
/// GET_MY_LIVE_DINO's Data["snapshot"]) — same JSON shape
/// ADMIN_GET_DINO_SNAPSHOT already returns, just read-only here instead of
/// feeding an editable field list.
///
/// Field labels/paths for Prime Eligibility's 10 conditions and the
/// nutrients/negative-effects/mutations groups are copied from
/// AdminDinoRestoreViewModel's own confirmed field list (EditableSnapshotField
/// entries) rather than re-derived — that list is the actual source of
/// truth for what each JSON key means, established across this project's
/// admin-restore work.
/// </summary>
public sealed class DinoDetailViewModel
{
    public required string Title { get; init; }
    public required ObservableCollection<DinoDetailGroupViewModel> Groups { get; init; }

    /// <summary>
    /// Growth (0.75 = 75%) at or above this, combined with eligiblePrime.isEligiblePrime,
    /// is shown as "Became Prime: Yes" — person's own explicit threshold.
    /// </summary>
    private const float PrimeGrowthThreshold = 0.75f;

    public static DinoDetailViewModel FromSnapshot(JsonObject snapshot, string title, bool includeVitals)
    {
        var groups = new ObservableCollection<DinoDetailGroupViewModel>();

        // Order as specified: Vitals (when present),
        // then mutations/prime, THEN the rest — these are the "how am I
        // doing right now" stats, so they lead.
        if (includeVitals) groups.Add(BuildVitalsGroup(snapshot));
        groups.Add(BuildActiveMutationsGroup(snapshot));
        groups.Add(BuildMutationRequirementsGroup(snapshot));
        groups.Add(BuildPrimeEligibilityGroup(snapshot));

        groups.Add(BuildSummaryGroup(snapshot));
        groups.Add(BuildNutrientsGroup(snapshot));
        groups.Add(BuildNegativeEffectsGroup(snapshot));
        groups.Add(BuildHowYouDiedGroup(snapshot));

        return new DinoDetailViewModel { Title = title, Groups = groups };
    }

    // ── Safe extraction helpers — every accessor tolerates a missing/wrong
    // -typed key (older snapshot files, or a field this session's capture
    // simply didn't populate) by falling back to a default rather than
    // throwing, since one bad field shouldn't blank the whole popup. ──────
    private static JsonObject? Obj(JsonObject root, string key) => root[key]?.AsObject();
    private static string Str(JsonObject root, string key, string def = "") =>
        root[key]?.GetValue<string>() ?? def;
    private static bool Bl(JsonObject root, string key, bool def = false)
    {
        try { return root[key]?.GetValue<bool>() ?? def; } catch { return def; }
    }
    private static double Num(JsonObject root, string key, double def = 0)
    {
        try { return root[key]?.GetValue<double>() ?? def; } catch { return def; }
    }
    private static string YesNo(bool b) => b ? "Yes" : "No";
    private static JsonArray? Arr(JsonObject root, string key)
    {
        try { return root[key]?.AsArray(); } catch { return null; }
    }

    private static DinoDetailGroupViewModel BuildVitalsGroup(JsonObject s)
    {
        var rows = new ObservableCollection<DinoDetailRowViewModel>();
        var customizer = Obj(s, "customizer");
        bool isFemale = customizer is not null && Bl(customizer, "isFemale");
        rows.Add(new() { Label = "Gender", Value = isFemale ? "Female" : "Male" });
        rows.Add(new() { Label = "Health", Value = Num(s, "health").ToString("0.#", CultureInfo.InvariantCulture) });
        rows.Add(new() { Label = "Stamina", Value = $"{Num(s, "stamina"):0.#} / {Num(s, "maxStamina"):0.#}" });
        rows.Add(new() { Label = "Hunger", Value = $"{Num(s, "hunger"):0.#} / {Num(s, "maxHunger"):0.#}" });
        rows.Add(new() { Label = "Thirst", Value = $"{Num(s, "thirst"):0.#} / {Num(s, "maxThirst"):0.#}" });
        rows.Add(new() { Label = "Oxygen", Value = Num(s, "oxygen").ToString("0.#", CultureInfo.InvariantCulture) });
        rows.Add(new() { Label = "Blood", Value = Num(s, "blood").ToString("0.#", CultureInfo.InvariantCulture) });

        var eggs = Obj(s, "eggs");
        for (int i = 0; i < 4; i++)
        {
            var egg = eggs is not null ? Obj(eggs, $"egg{i}") : null;
            bool exists = egg is not null && Bl(egg, "exists");
            rows.Add(new() { Label = $"Egg {i} Exists", Value = YesNo(exists) });
        }

        var loc = Obj(s, "location");
        double x = loc is not null ? Num(loc, "x") : Num(s, "locX");
        double y = loc is not null ? Num(loc, "y") : Num(s, "locY");
        double z = loc is not null ? Num(loc, "z") : Num(s, "locZ");
        rows.Add(new() { Label = "Location", Value = $"({x:0.#}, {y:0.#}, {z:0.#})" });

        return new DinoDetailGroupViewModel { Title = "Vitals", Rows = rows };
    }

    private static DinoDetailGroupViewModel BuildSummaryGroup(JsonObject s)
    {
        var rows = new ObservableCollection<DinoDetailRowViewModel>();

        // "ERROR" is the engine's own literal no-mate sentinel (not
        // something this project synthesizes) — displayed as "None" per
        // the project's explicit request.
        string mateName = Str(s, "mateName");
        rows.Add(new() { Label = "Mate", Value = (mateName == "ERROR" || string.IsNullOrEmpty(mateName)) ? "None" : mateName });

        var ancestors = Arr(s, "ancestors");
        rows.Add(new() { Label = "Ancestors", Value = ancestors is { Count: > 0 } ? string.Join(", ", ancestors) : "None" });

        var customizer = Obj(s, "customizer");
        rows.Add(new() { Label = "Skin Code", Value = customizer is not null ? Str(customizer, "skinCode") : string.Empty, IsSelectable = true });

        double growth = Num(s, "growth");
        rows.Add(new() { Label = "Growth", Value = $"{growth * 100:0.#}%" });

        return new DinoDetailGroupViewModel { Title = "Summary", Rows = rows };
    }

    private static DinoDetailGroupViewModel BuildNutrientsGroup(JsonObject s)
    {
        var rows = new ObservableCollection<DinoDetailRowViewModel>();
        var n = Obj(s, "nutrients");
        if (n is not null)
        {
            rows.Add(new() { Label = "Carb", Value = Num(n, "carbValue").ToString("0.#", CultureInfo.InvariantCulture) });
            rows.Add(new() { Label = "Protein", Value = Num(n, "proteinValue").ToString("0.#", CultureInfo.InvariantCulture) });
            rows.Add(new() { Label = "Lipid", Value = Num(n, "lipidValue").ToString("0.#", CultureInfo.InvariantCulture) });
            rows.Add(new() { Label = "Bones", Value = Num(n, "bonesValue").ToString("0.#", CultureInfo.InvariantCulture) });
            rows.Add(new() { Label = "Cannibal", Value = Num(n, "cannibalValue").ToString("0.#", CultureInfo.InvariantCulture) });
            rows.Add(new() { Label = "Magy", Value = Num(n, "magyValue").ToString("0.#", CultureInfo.InvariantCulture) });
            rows.Add(new() { Label = "Rotten Flesh", Value = Num(n, "rottenFleshValue").ToString("0.#", CultureInfo.InvariantCulture) });
            rows.Add(new() { Label = "Mushrooms", Value = Num(n, "mushroomsValue").ToString("0.#", CultureInfo.InvariantCulture) });
            rows.Add(new() { Label = "Malnutrition", Value = YesNo(Bl(n, "malnutrition")) });
        }
        return new DinoDetailGroupViewModel { Title = "Nutrients", Rows = rows };
    }

    private static DinoDetailGroupViewModel BuildNegativeEffectsGroup(JsonObject s)
    {
        var rows = new ObservableCollection<DinoDetailRowViewModel>();
        var n = Obj(s, "negativeEffects");
        if (n is not null)
        {
            (string, string)[] fields =
            {
                ("Slovenly", "slovenly"), ("Fluid Deficient", "fluidDeficient"),
                ("Has Cataracts", "hasCataracts"), ("Glass Bones", "glassBones"),
                ("Is Sick", "isSickState"), ("Head Fractured", "isHeadFractured"),
                ("Body Fractured", "isBodyFractured"), ("Legs Fractured", "isLegsFractured"),
            };
            foreach (var (label, key) in fields)
                rows.Add(new() { Label = label, Value = YesNo(Bl(n, key)) });
        }
        return new DinoDetailGroupViewModel { Title = "Negative Effects", Rows = rows };
    }

    private static DinoDetailGroupViewModel BuildActiveMutationsGroup(JsonObject s)
    {
        var rows = new ObservableCollection<DinoDetailRowViewModel>();
        var m = Obj(s, "mutations");
        if (m is not null)
        {
            (string, string)[] slots =
            {
                ("Slot 1", "slot1"), ("Slot 2", "slot2"), ("Slot 3", "slot3"), ("Slot 4", "slot4"),
                ("Parent Slot 1", "parentSlot1"), ("Parent Slot 2", "parentSlot2"),
                ("Parent Slot 3", "parentSlot3"), ("Parent Slot 4", "parentSlot4"),
                ("Elder Slot 1A", "elderSlot1A"), ("Elder Slot 2A", "elderSlot2A"),
                ("Elder Slot 3A", "elderSlot3A"), ("Elder Slot 4A", "elderSlot4A"),
                ("Elder Slot 1B", "elderSlot1B"), ("Elder Slot 2B", "elderSlot2B"),
                ("Elder Slot 3B", "elderSlot3B"), ("Elder Slot 4B", "elderSlot4B"),
            };
            foreach (var (label, key) in slots)
            {
                string value = Str(m, key);
                if (!string.IsNullOrEmpty(value)) rows.Add(new() { Label = label, Value = value });
            }
        }
        if (rows.Count == 0) rows.Add(new() { Label = "Active Mutations", Value = "None" });
        return new DinoDetailGroupViewModel { Title = "Active Mutations", Rows = rows };
    }

    /// <summary>
    /// The specific mutations the game gates behind a real in-play task —
    /// "unlockRequiredMutations" is the field name for exactly this: which
    /// of THESE 9 a dino has actually earned, not the ~30 always-available
    /// default-pool mutations (those need no "requirement" beyond reaching
    /// the right growth stage, so they don't belong in this tracker).
    /// Sourced from the project's own uploaded reference
    /// (community mutation guides, ~mid-2026) —
    /// replaces this class's own earlier `knownMutationNames`
    /// (ListCachedFNames-based) approach for this ONE group specifically,
    /// which was honestly flagged at the time as session-opportunistic and
    /// incomplete, not a real master list. Real names/unlock text now, not
    /// a guess — but still just as subject to going stale after a game
    /// patch as the source docs themselves say they are.
    /// </summary>
    private static readonly (string Name, string Restriction, string HowToUnlock)[] KnownUnlockableMutations = DinoReference.UnlockableMutations;

    /// <summary>
    /// Person's spec: "lists the mutations not unlocked as well as marking
    /// the mutations found in unlockRequiredMutations as unlocked" — and,
    /// for the standalone Mutation Tracker feature this same group also
    /// backs, "explain how to get them." Walks the real, curated
    /// <see cref="KnownUnlockableMutations"/> list above — no server round
    /// trip needed for this group at all, since it's static reference data,
    /// not game state.
    /// </summary>
    private static DinoDetailGroupViewModel BuildMutationRequirementsGroup(JsonObject s)
    {
        var rows = new ObservableCollection<DinoDetailRowViewModel>();
        var req = Obj(s, "mutationRequirements");
        var unlockedArr = req is not null ? Arr(req, "unlockRequiredMutations") : null;
        var unlocked = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        if (unlockedArr is not null)
            foreach (var v in unlockedArr)
                if (v?.GetValue<string>() is { } str) unlocked.Add(str);

        foreach (var m in KnownUnlockableMutations)
        {
            string label = string.IsNullOrEmpty(m.Restriction) ? m.Name : $"{m.Name} ({m.Restriction})";
            string value = unlocked.Contains(m.Name) ? "Unlocked" : $"Not Unlocked — {m.HowToUnlock}";
            rows.Add(new() { Label = label, Value = value });
        }
        return new DinoDetailGroupViewModel { Title = "Mutation Requirements", Rows = rows };
    }

    private static DinoDetailGroupViewModel BuildPrimeEligibilityGroup(JsonObject s)
    {
        var rows = new ObservableCollection<DinoDetailRowViewModel>();
        var p = Obj(s, "eligiblePrime");
        bool isEligible = false;
        if (p is not null)
        {
            // Labels copied verbatim from AdminDinoRestoreViewModel's own
            // confirmed field list — that's the actual source of truth for
            // what cond1..cond10 mean, not re-derived here.
            var conditions = DinoReference.GetPrimeConditions();
            foreach (var (label, key) in conditions)
            {
                bool ok = Bl(p, key);
                // A custom condition says how to unlock it in the value, which wraps.
                string hint = ok ? string.Empty : DinoReference.PrimeHint(key);
                rows.Add(new() { Label = label, Value = hint.Length == 0 ? YesNo(ok) : $"No — {hint}" });
            }

            isEligible = Bl(p, "isEligiblePrime");
            rows.Add(new() { Label = "Prime Eligible", Value = YesNo(isEligible) });
        }

        double growth = Num(s, "growth");
        bool becamePrime = isEligible && growth >= PrimeGrowthThreshold;
        rows.Add(new() { Label = "Became Prime", Value = YesNo(becamePrime) });

        return new DinoDetailGroupViewModel { Title = "Prime Eligibility", Rows = rows };
    }

    private static DinoDetailGroupViewModel BuildHowYouDiedGroup(JsonObject s)
    {
        string howDied = Str(s, "howDied");
        var rows = new ObservableCollection<DinoDetailRowViewModel>
        {
            new() { Label = "How You Died", Value = string.IsNullOrEmpty(howDied) ? "Unknown" : howDied },
        };
        return new DinoDetailGroupViewModel { Title = "How You Died", Rows = rows };
    }
}
