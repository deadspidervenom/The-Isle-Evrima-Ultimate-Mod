using System.Collections.Generic;

namespace IsleCompanion.App.Models;

/// <summary>
/// The full editable field list for a DinoFullSnapshot, shared by every
/// panel that edits one.
///
/// Extracted from AdminDinoRestoreViewModel, where it was private. Dino
/// Creation needs the SAME list — an admin composing a dino should be able
/// to set anything they could set while restoring one, and a second
/// hand-maintained list would drift the moment either panel gained a field.
/// The two panels differ in where the snapshot comes from and where it
/// goes, not in what a snapshot contains.
/// </summary>
public static class SnapshotFieldCatalog
{
    public static readonly string[] KnownMutationNames =
    {
        // Lifecycle (default pool)
        "Accelerated Prey Drive", "Advanced Gestation", "Barometric Sensitivity", "Cannibalistic",
        "Cellular Regeneration", "Congenital Hypoalgesia", "Efficient Digestion", "Enlarged Meniscus",
        "Epidermal Fibrosis", "Featherweight", "Hematophagy", "Hemomania", "Hydrodynamic",
        "Hydro-regenerative", "Hypervigilance", "Increased Inspiratory Capacity",
        "Infrasound Communication", "Nocturnal", "Osteosclerosis", "Photosynthetic Regeneration",
        "Photosynthetic Tissue", "Reabsorption", "Sequential Hermaphroditism", "Social Behavior",
        "Submerged Optical Retention", "Sustained Hydration", "Truculency", "Wader",
        "Xerocole Adaptation",
        // Unlockable
        "Augmented Tapetum", "Enhanced Digestion", "Heightened Ghrelin", "Multichambered Lungs",
        "Osteophagic", "Parthenogenesis", "Prolific Reproduction", "Reinforced Tendons",
        "Reniculate Kidneys",
        // Slot 2 exclusive
        "Tactile Endurance", "Gastronomic Regeneration", "Hypermetabolic Inanition",
        "Traumatic Thrombosis",
    };

    public static List<EditableSnapshotField> Build()
    {
        var mutationOptions = new List<string> { "" }; // "" = None, always first, sent as a literal blank string
        mutationOptions.AddRange(KnownMutationNames);

        static EditableSnapshotField Num(string label, params string[] path) => new()
        {
            Label = label, Kind = EditableFieldKind.Number, Path = path,
        };
        static EditableSnapshotField Chk(string label, params string[] path) => new()
        {
            Label = label, Kind = EditableFieldKind.Checkbox, Path = path,
        };
        static EditableSnapshotField Txt(string label, params string[] path) => new()
        {
            Label = label, Kind = EditableFieldKind.Text, Path = path,
        };
        EditableSnapshotField Drop(string label, params string[] path) => new()
        {
            Label = label, Kind = EditableFieldKind.Dropdown, Path = path, DropdownOptions = mutationOptions,
        };

        var fields = new List<EditableSnapshotField>
        {
            // ── Identity-adjacent (NOT player identity — see class remarks) ──
            Txt("Species Class Path", "classPath"),
            Num("Mate ID", "mateId"),
            Txt("Mate Name", "mateName"),

            // ── Core vitals ──────────────────────────────────────────────
            Num("Growth", "growth"),
            Num("Health", "health"),
            Num("Stamina", "stamina"),
            Num("Hunger", "hunger"),
            Num("Thirst", "thirst"),
            Num("Oxygen", "oxygen"),
            Num("Blood", "blood"),
            Num("Locked Damage", "lockedDamage"),
            Num("Max Stamina", "maxStamina"),
            Num("Max Hunger", "maxHunger"),
            Num("Max Thirst", "maxThirst"),
            Num("Group ID", "groupId"),
            Num("Mouth Gore", "mouthGore"),
            Num("Vomit Duration", "vomitDuration"),

            // ── Nutrients ────────────────────────────────────────────────
            Num("Carb", "nutrients", "carbValue"),
            Num("Protein", "nutrients", "proteinValue"),
            Num("Lipid", "nutrients", "lipidValue"),
            Num("Bones", "nutrients", "bonesValue"),
            Num("Cannibal", "nutrients", "cannibalValue"),
            Num("Magy", "nutrients", "magyValue"),
            Num("Rotten Flesh", "nutrients", "rottenFleshValue"),
            Num("Mushrooms", "nutrients", "mushroomsValue"),
            Chk("Malnutrition", "nutrients", "malnutrition"),

            // ── Fractures / afflictions ──────────────────────────────────
            Num("Head Fractured Health", "headFracturedHealth"),
            Num("Body Fractured Health", "bodyFracturedHealth"),
            Num("Legs Fractured Health", "legsFracturedHealth"),
            Num("Diet Meter", "dietMeter"),
            Num("Special 1", "special1"),
            Num("Hallucination Meter", "hallucinationMeter"),
            Chk("Slovenly", "negativeEffects", "slovenly"),
            Chk("Fluid Deficient", "negativeEffects", "fluidDeficient"),
            Chk("Has Cataracts", "negativeEffects", "hasCataracts"),
            Chk("Glass Bones", "negativeEffects", "glassBones"),
            Chk("Is Sick", "negativeEffects", "isSickState"),
            Chk("Head Fractured", "negativeEffects", "isHeadFractured"),
            Chk("Body Fractured", "negativeEffects", "isBodyFractured"),
            Chk("Legs Fractured", "negativeEffects", "isLegsFractured"),

            // ── Mutations ────────────────────────────────────────────────
            Drop("Mutation Slot 1", "mutations", "slot1"),
            Drop("Mutation Slot 2", "mutations", "slot2"),
            Drop("Mutation Slot 3", "mutations", "slot3"),
            Drop("Mutation Slot 4", "mutations", "slot4"),
            Drop("Parent Mutation Slot 1", "mutations", "parentSlot1"),
            Drop("Parent Mutation Slot 2", "mutations", "parentSlot2"),
            Drop("Parent Mutation Slot 3", "mutations", "parentSlot3"),
            Drop("Parent Mutation Slot 4", "mutations", "parentSlot4"),
            Drop("Elder Mutation Slot 1A", "mutations", "elderSlot1A"),
            Drop("Elder Mutation Slot 2A", "mutations", "elderSlot2A"),
            Drop("Elder Mutation Slot 3A", "mutations", "elderSlot3A"),
            Drop("Elder Mutation Slot 4A", "mutations", "elderSlot4A"),
            Drop("Elder Mutation Slot 1B", "mutations", "elderSlot1B"),
            Drop("Elder Mutation Slot 2B", "mutations", "elderSlot2B"),
            Drop("Elder Mutation Slot 3B", "mutations", "elderSlot3B"),
            Drop("Elder Mutation Slot 4B", "mutations", "elderSlot4B"),
            Num("Photosynthetic Tissue Stat Adder", "mutations", "photosyntheticTissueStatAdder"),
            Num("Photosynthesis Stat Adder", "mutations", "photosynthesisStatAdder"),
            Num("Nocturnal Stat Adder", "mutations", "nocturnalStatAdder"),
            Num("Featherweight Time Reducer", "mutations", "featherweightTimeReducer"),
            Num("Hydrodynamic Swim Speed Adder", "mutations", "hydrodynamicSwimSpeedAdder"),
            Num("Pit Organ Value", "mutations", "canPitOrgan"),
            Num("Wader Multiplier", "mutations", "waderMultiplier"),
            Chk("Can Decipher Human Writing", "mutations", "canDeciferHumanWriting"),
            Num("Fracture Movement Time", "mutationRequirements", "fractureMovementTime"),
            Num("Prolific Reproduction (Child)", "mutationProlificReproductionChild"),

            // ── Prime eligibility (10 conditions, per the community prime-requirements guide) ──
            Chk("Prime: Visited Sanctuary as Juvenile", "eligiblePrime", "cond1"),
            Chk("Prime: Got Nested In", "eligiblePrime", "cond2"),
            Chk("Prime: Got Perfect Diet", "eligiblePrime", "cond3"),
            Chk("Prime: Visited Mass Migration Zone", "eligiblePrime", "cond4"),
            Chk("Prime: Visited 2 Migration Zones", "eligiblePrime", "cond5"),
            Chk("Prime: Visited 4 Patrol Zones", "eligiblePrime", "cond6"),
            Chk("Prime: Never Infertile", "eligiblePrime", "cond7"),
            Chk("Prime: Never Got Muscle Spasms", "eligiblePrime", "cond8"),
            Chk("Prime: Reach Subadult", "eligiblePrime", "cond9"),
            Chk("Prime: Small-Species Auto Condition", "eligiblePrime", "cond10"),
            Chk("Prime Eligible (overall)", "eligiblePrime", "isEligiblePrime"),

            // ── Skin effects (environmental grime/wetness) ───────────────
            Num("Wet Amount", "skinEffects", "wetAmount"),
            Num("Duckweed Amount", "skinEffects", "duckweedAmount"),
            Num("Dry Duckweed Amount", "skinEffects", "dryDuckweedAmount"),
            Num("Mud Amount", "skinEffects", "mudAmount"),
            Num("Dry Mud Amount", "skinEffects", "dryMudAmount"),
            Num("Blood Amount", "skinEffects", "bloodAmount"),
            Num("Dry Blood Amount", "skinEffects", "dryBloodAmount"),
            Num("Dirt Amount", "skinEffects", "dirtAmount"),
            Num("Dust Amount", "skinEffects", "dustAmount"),
            Num("Skin Vomit Amount", "skinEffects", "vomitAmount"),
            Num("Wet Direction", "wetDirection"),

            // ── Misc gameplay state ──────────────────────────────────────
            Chk("Is Sheltered", "isSheltered"),
            Chk("Can Use Spawn Code", "canUseSpawnCode"),
            Num("Spawn Code Times Used", "spawnCodeTimesUsed"),
            Num("Elder Replication Stacks", "elderReplicationStacksAmount"),

            // ── Position ──────────────────────────────────────────────────
            Num("Location X", "location", "x"),
            Num("Location Y", "location", "y"),
            Num("Location Z", "location", "z"),
            Num("Yaw", "yaw"),

            // ── Customizer (non-color fields — see class remarks for why colors are excluded) ──
            Chk("Is Female", "customizer", "isFemale"),
            Num("Skin Variation", "customizer", "skinVariation"),
            Num("Pattern Index", "customizer", "patternIndex"),
            Num("Theme Index", "customizer", "themeIndex"),
            Txt("Skin Code", "customizer", "skinCode"),

            // ── Eggs (0-3) — see mod_dino_restore.h's EggSnapshot comment. Now
            // populated by live capture too (FTIEgg's layout was confirmed via
            // Shared-Solution-main's _simple_structs.hpp). "Exists" reflects
            // FTIEgg's own bExists flag; note it's captured/edited here but NOT
            // sent to the engine on restore — the save-string schema has no
            // matching key (see SerializeSnapshotToSaveString's comment), so
            // editing it only affects what's stored/displayed, not what a
            // restore actually produces. ──
            Num("Egg 0 Progress", "eggs", "egg0", "progress"),
            Num("Egg 0 Carb", "eggs", "egg0", "carb"),
            Num("Egg 0 Lipid", "eggs", "egg0", "lipid"),
            Num("Egg 0 Protein", "eggs", "egg0", "protein"),
            Chk("Egg 0 Exists", "eggs", "egg0", "exists"),
            Num("Egg 1 Progress", "eggs", "egg1", "progress"),
            Num("Egg 1 Carb", "eggs", "egg1", "carb"),
            Num("Egg 1 Lipid", "eggs", "egg1", "lipid"),
            Num("Egg 1 Protein", "eggs", "egg1", "protein"),
            Chk("Egg 1 Exists", "eggs", "egg1", "exists"),
            Num("Egg 2 Progress", "eggs", "egg2", "progress"),
            Num("Egg 2 Carb", "eggs", "egg2", "carb"),
            Num("Egg 2 Lipid", "eggs", "egg2", "lipid"),
            Num("Egg 2 Protein", "eggs", "egg2", "protein"),
            Chk("Egg 2 Exists", "eggs", "egg2", "exists"),
            Num("Egg 3 Progress", "eggs", "egg3", "progress"),
            Num("Egg 3 Carb", "eggs", "egg3", "carb"),
            Num("Egg 3 Lipid", "eggs", "egg3", "lipid"),
            Num("Egg 3 Protein", "eggs", "egg3", "protein"),
            Chk("Egg 3 Exists", "eggs", "egg3", "exists"),
        };

        return fields;
    }
}
