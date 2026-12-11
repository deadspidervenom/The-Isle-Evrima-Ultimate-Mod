#pragma once
// ============================================================
// PURPOSE: The parsing and rewriting half of the automatic offsets.ini
//          update. It does the same job as UpdateOffsets.ps1: read the
//          RVAs from UE4SS.log, read the class member offsets from the
//          UE4SS object dump, and rewrite the values in offsets.ini.
//
//          This header has NO Windows dependencies on purpose, so the logic
//          can be built and tested with any C++17 compiler. The file and
//          process handling (paths, backup, logging) is in
//          mod_offset_updater.cpp.
//
//          Header-only: every function is `inline`.
// ============================================================

#include <cstdint>
#include <cctype>
#include <cstdio>
#include <istream>
#include <string>
#include <unordered_map>
#include <vector>

namespace ETUM {
namespace offsetupdate {

// ── Values read from UE4SS.log ──────────────────────────────────────────────
struct LogData {
    bool     haveBase      = false;
    uint64_t base          = 0;   // "MainExe @ 0x..."
    uint64_t size          = 0;   // "size=0x..." (0 if the log has none)
    uint64_t guobjects     = 0;   // "[PS] Found GUObjectArray: 0x..."
    uint64_t fnameToString = 0;   // "[PS] Found FName::ToString: 0x..."
    uint64_t processEvent  = 0;   // "ProcessEvent address 0x..."
};

// One value to write into offsets.ini.
struct Entry {
    std::string section;
    std::string key;
    uint64_t    value = 0;
    int         width = 0;        // minimum hex digits (8 for pe_timestamp, 0 otherwise)
};

// One row of the member-offset table: which ini key comes from which dump
// property, plus a small amount to add when the ini key is one piece of a
// larger property (an FRotator, an FVector or an FString).
struct MemberRow {
    const char* section;
    const char* key;
    const char* cls;      // "Engine.Controller", as written in the dump
    const char* prop;     // "ControlRotation"
    uint64_t    delta;
};

// The table below is checked against a real UE4SS dump in the project's tests.
// [UNetConnection] RemoteAddr is deliberately absent: it is not in the dump.
// Rows whose "prop" is a field plus a delta are derived values (sizes).
inline const std::vector<MemberRow>& MemberTable()
{
    static const std::vector<MemberRow> t = {
        { "AController",         "PlayerState",        "Engine.Controller",         "PlayerState",        0x0  },
        { "AController",         "Pawn",               "Engine.Controller",         "Pawn",               0x0  },
        { "AController",         "ControlRotPitch",    "Engine.Controller",         "ControlRotation",    0x0  },
        { "AController",         "ControlRotYaw",      "Engine.Controller",         "ControlRotation",    0x8  },
        { "AController",         "ControlRotRoll",     "Engine.Controller",         "ControlRotation",    0x10 },

        { "ATIPlayerController", "CheatManager",       "Engine.PlayerController",   "CheatManager",       0x0  },
        { "ATIPlayerController", "NetConnection",      "Engine.PlayerController",   "NetConnection",      0x0  },
        { "ATIPlayerController", "SteamId",            "TheIsle.TIPlayerController", "SteamId",           0x0  },
        { "ATIPlayerController", "bIsAdminCred",       "TheIsle.TIPlayerController", "bIsAdminCred",      0x0  },
        { "ATIPlayerController", "bIsDevCred",         "TheIsle.TIPlayerController", "bIsDevCred",        0x0  },
        { "ATIPlayerController", "bIsSpectating",      "TheIsle.TIPlayerController", "bIsSpectating",     0x0  },
        { "ATIPlayerController", "bPreparingToEntumb", "TheIsle.TIPlayerController", "bPreparingToEntumb", 0x0 },

        { "APlayerState",        "UniqueId",           "Engine.PlayerState",        "UniqueID",           0x0  },
        { "APlayerState",        "PawnPrivate",        "Engine.PlayerState",        "PawnPrivate",        0x0  },
        { "APlayerState",        "PlayerNameData",     "Engine.PlayerState",        "PlayerNamePrivate",  0x0  },
        { "APlayerState",        "PlayerNameNum",      "Engine.PlayerState",        "PlayerNamePrivate",  0x8  },

        { "AActor",              "RootComponent",      "Engine.Actor",              "RootComponent",      0x0  },

        { "USceneComponent",     "TranslationX",       "Engine.SceneComponent",     "RelativeLocation",   0x0  },
        { "USceneComponent",     "TranslationY",       "Engine.SceneComponent",     "RelativeLocation",   0x8  },
        { "USceneComponent",     "TranslationZ",       "Engine.SceneComponent",     "RelativeLocation",   0x10 },

        { "ATICharacterBase",    "ID",                 "TheIsle.TICharacterBase",   "ID",                 0x0  },
        { "ATICharacterBase",    "SteamId",            "TheIsle.TICharacterBase",   "SteamId",            0x0  },
        { "ATICharacterBase",    "bIsDead",            "TheIsle.TICharacterBase",   "bIsDead",            0x0  },
        { "ATICharacterBase",    "bIsAIControlled",    "TheIsle.TICharacterBase",   "bIsAIControlled",    0x0  },
        { "ATICharacterBase",    "PlayerName",         "TheIsle.TICharacterBase",   "PlayerName",         0x0  },
        { "ATICharacterBase",    "GroupId",            "TheIsle.TICharacterBase",   "GroupId",            0x0  },
        { "ATICharacterBase",    "FoodType",           "TheIsle.TICharacterBase",   "FoodType",           0x0  },
        { "ATICharacterBase",    "CustomizerData",     "TheIsle.TICharacterBase",   "CustomizerData",     0x0  },

        { "ATIDinosaurBase",     "Growth",                          "TheIsle.TIDinosaurBase", "Growth",                          0x0 },
        { "ATIDinosaurBase",     "PlayerMigrationZone",             "TheIsle.TIDinosaurBase", "PlayerMigrationZone",             0x0 },
        { "ATIDinosaurBase",     "HorizontalCameraYawOffset",       "TheIsle.TIDinosaurBase", "HorizontalCameraYawOffset",       0x0 },
        { "ATIDinosaurBase",     "DownwardsCameraYawOffset",        "TheIsle.TIDinosaurBase", "DownwardsCameraYawOffset",        0x0 },
        { "ATIDinosaurBase",     "UpwardsCameraYawOffset",          "TheIsle.TIDinosaurBase", "UpwardsCameraYawOffset",          0x0 },
        { "ATIDinosaurBase",     "Up45CameraYawOffset",             "TheIsle.TIDinosaurBase", "Up45CameraYawOffset",             0x0 },
        { "ATIDinosaurBase",     "HorizontalCameraYawOffsetZoomed", "TheIsle.TIDinosaurBase", "HorizontalCameraYawOffsetZoomed", 0x0 },
        { "ATIDinosaurBase",     "DownwardsCameraYawOffsetZoomed",  "TheIsle.TIDinosaurBase", "DownwardsCameraYawOffsetZoomed",  0x0 },
        { "ATIDinosaurBase",     "UpwardsCameraYawOffsetZoomed",    "TheIsle.TIDinosaurBase", "UpwardsCameraYawOffsetZoomed",    0x0 },
        { "ATIDinosaurBase",     "Up45CameraYawOffsetZoomed",       "TheIsle.TIDinosaurBase", "Up45CameraYawOffsetZoomed",       0x0 },

        { "TIGameModeBase",      "AllPlayerControllers", "TheIsle.TIGameModeBase",  "AllPlayerControllers", 0x0 },

        // Game struct layouts (also in offsets.ini). "Derived" rows add a small amount to a field.
        { "TIPlayerData", "Key", "TheIsle.TIPlayerData", "Key", 0x0 },
        { "TIPlayerData", "SteamId", "TheIsle.TIPlayerData", "SteamId", 0x0 },
        { "TIPlayerData", "ID", "TheIsle.TIPlayerData", "ID", 0x0 },
        { "TIPlayerData", "MateId", "TheIsle.TIPlayerData", "MateId", 0x0 },
        { "TIPlayerData", "MateName", "TheIsle.TIPlayerData", "MateName", 0x0 },
        { "TIPlayerData", "Class", "TheIsle.TIPlayerData", "Class", 0x0 },
        { "TIPlayerData", "Ancestors", "TheIsle.TIPlayerData", "Ancestors", 0x0 },
        { "TIPlayerData", "CustomizedData", "TheIsle.TIPlayerData", "CustomizedData", 0x0 },
        { "TIPlayerData", "Location", "TheIsle.TIPlayerData", "Location", 0x0 },
        { "TIPlayerData", "Yaw", "TheIsle.TIPlayerData", "Yaw", 0x0 },
        { "TIPlayerData", "Growth", "TheIsle.TIPlayerData", "Growth", 0x0 },
        { "TIPlayerData", "Health", "TheIsle.TIPlayerData", "Health", 0x0 },
        { "TIPlayerData", "Stamina", "TheIsle.TIPlayerData", "Stamina", 0x0 },
        { "TIPlayerData", "Hunger", "TheIsle.TIPlayerData", "Hunger", 0x0 },
        { "TIPlayerData", "Thirst", "TheIsle.TIPlayerData", "Thirst", 0x0 },
        { "TIPlayerData", "Oxygen", "TheIsle.TIPlayerData", "Oxygen", 0x0 },
        { "TIPlayerData", "Blood", "TheIsle.TIPlayerData", "Blood", 0x0 },
        { "TIPlayerData", "LockedDamage", "TheIsle.TIPlayerData", "LockedDamage", 0x0 },
        { "TIPlayerData", "MaxStamina", "TheIsle.TIPlayerData", "MaxStamina", 0x0 },
        { "TIPlayerData", "MaxHunger", "TheIsle.TIPlayerData", "MaxHunger", 0x0 },
        { "TIPlayerData", "MaxThirst", "TheIsle.TIPlayerData", "MaxThirst", 0x0 },
        { "TIPlayerData", "GroupId", "TheIsle.TIPlayerData", "GroupId", 0x0 },
        { "TIPlayerData", "MouthGore", "TheIsle.TIPlayerData", "MouthGore", 0x0 },
        { "TIPlayerData", "BleedingDamages", "TheIsle.TIPlayerData", "BleedingDamages", 0x0 },
        { "TIPlayerData", "BleedingTimers", "TheIsle.TIPlayerData", "BleedingTimers", 0x0 },
        { "TIPlayerData", "VomitDuration", "TheIsle.TIPlayerData", "VomitDuration", 0x0 },
        { "TIPlayerData", "SavedNutrientsStruct", "TheIsle.TIPlayerData", "SavedNutrientsStruct", 0x0 },
        { "TIPlayerData", "HeadFracturedHealth", "TheIsle.TIPlayerData", "HeadFracturedHealth", 0x0 },
        { "TIPlayerData", "BodyFracturedHealth", "TheIsle.TIPlayerData", "BodyFracturedHealth", 0x0 },
        { "TIPlayerData", "LegsFracturedHealth", "TheIsle.TIPlayerData", "LegsFracturedHealth", 0x0 },
        { "TIPlayerData", "DietMeter", "TheIsle.TIPlayerData", "DietMeter", 0x0 },
        { "TIPlayerData", "Special1", "TheIsle.TIPlayerData", "Special1", 0x0 },
        { "TIPlayerData", "HallucinationMeter", "TheIsle.TIPlayerData", "HallucinationMeter", 0x0 },
        { "TIPlayerData", "NegativeEffects", "TheIsle.TIPlayerData", "NegativeEffects", 0x0 },
        { "TIPlayerData", "Mutations", "TheIsle.TIPlayerData", "Mutations", 0x0 },
        { "TIPlayerData", "MutationRequirements", "TheIsle.TIPlayerData", "MutationRequirements", 0x0 },
        { "TIPlayerData", "MutationProlificReproductionChild", "TheIsle.TIPlayerData", "MutationProlificReproductionChild", 0x0 },
        { "TIPlayerData", "SavedSkinEffects", "TheIsle.TIPlayerData", "SavedSkinEffects", 0x0 },
        { "TIPlayerData", "WetDirection", "TheIsle.TIPlayerData", "WetDirection", 0x0 },
        { "TIPlayerData", "bIsSheltered", "TheIsle.TIPlayerData", "bIsSheltered", 0x0 },
        { "TIPlayerData", "bCanUseSpawnCode", "TheIsle.TIPlayerData", "bCanUseSpawnCode", 0x0 },
        { "TIPlayerData", "SpawnCodeTimesUsed", "TheIsle.TIPlayerData", "SpawnCodeTimesUsed", 0x0 },
        { "TIPlayerData", "ElderReplicationStacksAmount", "TheIsle.TIPlayerData", "ElderReplicationStacksAmount", 0x0 },
        { "TIPlayerData", "EligiblePrimeData", "TheIsle.TIPlayerData", "EligiblePrimeData", 0x0 },
        { "TIPlayerData", "Eggs", "TheIsle.TIPlayerData", "Eggs", 0x0 },
        { "CustomizerDataBase", "bIsFemale", "TheIsle.CustomizerDataBase", "bIsFemale", 0x0 },
        { "CustomizerDataBase", "SkinVariation", "TheIsle.CustomizerDataBase", "SkinVariation", 0x0 },
        { "CustomizerDataBase", "PatternIndex", "TheIsle.CustomizerDataBase", "PatternIndex", 0x0 },
        { "CustomizerDataBase", "ThemeIndex", "TheIsle.CustomizerDataBase", "ThemeIndex", 0x0 },
        { "CustomizerDataBase", "MaleDisplayColor", "TheIsle.CustomizerDataBase", "MaleDisplayColor", 0x0 },
        { "CustomizerDataBase", "MarkingsColor", "TheIsle.CustomizerDataBase", "MarkingsColor", 0x0 },
        { "CustomizerDataBase", "BodyColor", "TheIsle.CustomizerDataBase", "BodyColor", 0x0 },
        { "CustomizerDataBase", "FlankColor", "TheIsle.CustomizerDataBase", "FlankColor", 0x0 },
        { "CustomizerDataBase", "UnderbellyColor", "TheIsle.CustomizerDataBase", "UnderbellyColor", 0x0 },
        { "CustomizerDataBase", "TeethColor", "TheIsle.CustomizerDataBase", "TeethColor", 0x0 },
        { "CustomizerDataBase", "MouthColor", "TheIsle.CustomizerDataBase", "MouthColor", 0x0 },
        { "CustomizerDataBase", "ClawsColor", "TheIsle.CustomizerDataBase", "ClawsColor", 0x0 },
        { "CustomizerDataBase", "Detail1Color", "TheIsle.CustomizerDataBase", "Detail1Color", 0x0 },
        { "CustomizerDataBase", "EyesColor", "TheIsle.CustomizerDataBase", "EyesColor", 0x0 },
        { "CustomizerDataBase", "SkinCode", "TheIsle.CustomizerDataBase", "SkinCode", 0x0 },
        { "NutrientsValues", "CarbValue", "TheIsle.NutrientsValues", "CarbValue", 0x0 },
        { "NutrientsValues", "ProteinValue", "TheIsle.NutrientsValues", "ProteinValue", 0x0 },
        { "NutrientsValues", "LipidValue", "TheIsle.NutrientsValues", "LipidValue", 0x0 },
        { "NutrientsValues", "LastNutrientEaten", "TheIsle.NutrientsValues", "LastNutrientEaten", 0x0 },
        { "NutrientsValues", "bMalnutrition", "TheIsle.NutrientsValues", "bMalnutrition", 0x0 },
        { "NutrientsValues", "BonesValue", "TheIsle.NutrientsValues", "BonesValue", 0x0 },
        { "NutrientsValues", "CannibalValue", "TheIsle.NutrientsValues", "CannibalValue", 0x0 },
        { "NutrientsValues", "MagyValue", "TheIsle.NutrientsValues", "MagyValue", 0x0 },
        { "NutrientsValues", "RottenFleshValue", "TheIsle.NutrientsValues", "RottenFleshValue", 0x0 },
        { "NutrientsValues", "MushroomsValue", "TheIsle.NutrientsValues", "MushroomsValue", 0x0 },
        { "NegativeEffects", "bSlovenly", "TheIsle.NegativeEffects", "bSlovenly", 0x0 },
        { "NegativeEffects", "bFluidDeficient", "TheIsle.NegativeEffects", "bFluidDeficient", 0x0 },
        { "NegativeEffects", "bHasCataracts", "TheIsle.NegativeEffects", "bHasCataracts", 0x0 },
        { "NegativeEffects", "bGlassBones", "TheIsle.NegativeEffects", "bGlassBones", 0x0 },
        { "NegativeEffects", "bIsSickState", "TheIsle.NegativeEffects", "bIsSickState", 0x0 },
        { "NegativeEffects", "bIsHeadFractured", "TheIsle.NegativeEffects", "bIsHeadFractured", 0x0 },
        { "NegativeEffects", "bIsBodyFractured", "TheIsle.NegativeEffects", "bIsBodyFractured", 0x0 },
        { "NegativeEffects", "bIsLegsFractured", "TheIsle.NegativeEffects", "bIsLegsFractured", 0x0 },
        { "ReplicatedMutationsData", "MutationSlot1", "TheIsle.ReplicatedMutationsData", "MutationSlot1", 0x0 },
        { "ReplicatedMutationsData", "MutationSlot2", "TheIsle.ReplicatedMutationsData", "MutationSlot2", 0x0 },
        { "ReplicatedMutationsData", "MutationSlot3", "TheIsle.ReplicatedMutationsData", "MutationSlot3", 0x0 },
        { "ReplicatedMutationsData", "MutationSlot4", "TheIsle.ReplicatedMutationsData", "MutationSlot4", 0x0 },
        { "ReplicatedMutationsData", "ParentMutationSlot1", "TheIsle.ReplicatedMutationsData", "ParentMutationSlot1", 0x0 },
        { "ReplicatedMutationsData", "ParentMutationSlot2", "TheIsle.ReplicatedMutationsData", "ParentMutationSlot2", 0x0 },
        { "ReplicatedMutationsData", "ParentMutationSlot3", "TheIsle.ReplicatedMutationsData", "ParentMutationSlot3", 0x0 },
        { "ReplicatedMutationsData", "ParentMutationSlot4", "TheIsle.ReplicatedMutationsData", "ParentMutationSlot4", 0x0 },
        { "ReplicatedMutationsData", "ElderMutationSlot1A", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot1A", 0x0 },
        { "ReplicatedMutationsData", "ElderMutationSlot2A", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot2A", 0x0 },
        { "ReplicatedMutationsData", "ElderMutationSlot3A", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot3A", 0x0 },
        { "ReplicatedMutationsData", "ElderMutationSlot4A", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot4A", 0x0 },
        { "ReplicatedMutationsData", "ElderMutationSlot1B", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot1B", 0x0 },
        { "ReplicatedMutationsData", "ElderMutationSlot2B", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot2B", 0x0 },
        { "ReplicatedMutationsData", "ElderMutationSlot3B", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot3B", 0x0 },
        { "ReplicatedMutationsData", "ElderMutationSlot4B", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot4B", 0x0 },
        { "ReplicatedMutationsData", "PhotosyntheticTissueStatAdder", "TheIsle.ReplicatedMutationsData", "PhotosyntheticTissueStatAdder", 0x0 },
        { "ReplicatedMutationsData", "PhotosynthesisStatAdder", "TheIsle.ReplicatedMutationsData", "PhotosynthesisStatAdder", 0x0 },
        { "ReplicatedMutationsData", "NocturnalStatAdder", "TheIsle.ReplicatedMutationsData", "NocturnalStatAdder", 0x0 },
        { "ReplicatedMutationsData", "FeatherweightTimeReducer", "TheIsle.ReplicatedMutationsData", "FeatherweightTimeReducer", 0x0 },
        { "ReplicatedMutationsData", "HydrodynamicSwimSpeedAdder", "TheIsle.ReplicatedMutationsData", "HydrodynamicSwimSpeedAdder", 0x0 },
        { "ReplicatedMutationsData", "CanPitOrgan", "TheIsle.ReplicatedMutationsData", "CanPitOrgan", 0x0 },
        { "ReplicatedMutationsData", "WaderMultiplier", "TheIsle.ReplicatedMutationsData", "WaderMultiplier", 0x0 },
        { "ReplicatedMutationsData", "bCanDeciferHumanWriting", "TheIsle.ReplicatedMutationsData", "bCanDeciferHumanWriting", 0x0 },
        { "MutationsRequirements", "UnlockRequiredMutations", "TheIsle.MutationsRequirements", "UnlockRequiredMutations", 0x0 },
        { "MutationsRequirements", "FractureMovementTime", "TheIsle.MutationsRequirements", "FractureMovementTime", 0x0 },
        { "SkinEffects", "WetAmount", "TheIsle.SkinEffects", "WetAmount", 0x0 },
        { "SkinEffects", "DuckweedAmount", "TheIsle.SkinEffects", "DuckweedAmount", 0x0 },
        { "SkinEffects", "DryDuckweedAmount", "TheIsle.SkinEffects", "DryDuckweedAmount", 0x0 },
        { "SkinEffects", "MudAmount", "TheIsle.SkinEffects", "MudAmount", 0x0 },
        { "SkinEffects", "DryMudAmount", "TheIsle.SkinEffects", "DryMudAmount", 0x0 },
        { "SkinEffects", "BloodAmount", "TheIsle.SkinEffects", "BloodAmount", 0x0 },
        { "SkinEffects", "DryBloodAmount", "TheIsle.SkinEffects", "DryBloodAmount", 0x0 },
        { "SkinEffects", "DirtAmount", "TheIsle.SkinEffects", "DirtAmount", 0x0 },
        { "SkinEffects", "DustAmount", "TheIsle.SkinEffects", "DustAmount", 0x0 },
        { "SkinEffects", "VomitAmount", "TheIsle.SkinEffects", "VomitAmount", 0x0 },
        { "TIEgg", "bExists", "TheIsle.TIEgg", "bExists", 0x0 },
        { "TIEgg", "Progress", "TheIsle.TIEgg", "Progress", 0x0 },
        { "TIEgg", "ProteinContent", "TheIsle.TIEgg", "ProteinContent", 0x0 },
        { "TIEgg", "LipidContent", "TheIsle.TIEgg", "LipidContent", 0x0 },
        { "TIEgg", "CarbContent", "TheIsle.TIEgg", "CarbContent", 0x0 },
        { "TIEgg", "Stride", "TheIsle.TIEgg", "CarbContent", 0x4 },
        { "TIPlayerData", "ReturnBufferSize", "TheIsle.TIPlayerData", "PersistentInventoryData", 0x20 },
        { "TISpawnData", "RequestTime", "TheIsle.TISpawnData", "RequestTime", 0x0 },
        { "TISpawnData", "Controller", "TheIsle.TISpawnData", "Controller", 0x0 },
        { "TISpawnData", "SteamId", "TheIsle.TISpawnData", "SteamId", 0x0 },
        { "TISpawnData", "Class", "TheIsle.TISpawnData", "Class", 0x0 },
        { "TISpawnData", "bKeepActualLoc", "TheIsle.TISpawnData", "bKeepActualLoc", 0x0 },
        { "TISpawnData", "bLoadOnly", "TheIsle.TISpawnData", "bLoadOnly", 0x0 },
        { "TISpawnData", "bDefaultSpawn", "TheIsle.TISpawnData", "bDefaultSpawn", 0x0 },
        { "TISpawnData", "SpawnLocation", "TheIsle.TISpawnData", "SpawnLocation", 0x0 },
        { "TISpawnData", "CustomizerData", "TheIsle.TISpawnData", "CustomizerData", 0x0 },
        { "TISpawnData", "Nest", "TheIsle.TISpawnData", "Nest", 0x0 },
        { "TISpawnData", "EggIndex", "TheIsle.TISpawnData", "EggIndex", 0x0 },
        { "TISpawnData", "ZoneName", "TheIsle.TISpawnData", "ZoneName", 0x0 },
        { "TISpawnData", "bUseQuickRespawn", "TheIsle.TISpawnData", "bUseQuickRespawn", 0x0 },
        { "TISpawnData", "bPreserveSpawnLocation", "TheIsle.TISpawnData", "bPreserveSpawnLocation", 0x0 },
        { "TISpawnData", "bForceWaterConfinement", "TheIsle.TISpawnData", "bForceWaterConfinement", 0x0 },
        { "TISpawnData", "bBypassServerPersistence", "TheIsle.TISpawnData", "bBypassServerPersistence", 0x0 },
        { "TISpawnData", "bSpawnGenericCharacter", "TheIsle.TISpawnData", "bSpawnGenericCharacter", 0x0 },
        { "TISpawnData", "PlayerData", "TheIsle.TISpawnData", "PlayerData", 0x0 },
        { "TISpawnData", "bPersistenceLoadStarted", "TheIsle.TISpawnData", "bPersistenceLoadStarted", 0x0 },
        { "TISpawnData", "bPersistenceLoadComplete", "TheIsle.TISpawnData", "bPersistenceLoadComplete", 0x0 },
        { "TISpawnData", "PersistenceLoadRequestId", "TheIsle.TISpawnData", "PersistenceLoadRequestId", 0x0 },
        { "TISpawnData", "Size", "TheIsle.TISpawnData", "PersistenceLoadRequestId", 0x8 },
        { "AddSpawnRequest", "bAddHud", "TheIsle.TIGameModeBase:AddSpawnRequest", "bAddHud", 0x0 },
        { "AddSpawnRequest", "bLoadSaved", "TheIsle.TIGameModeBase:AddSpawnRequest", "bLoadSaved", 0x0 },
        { "AddSpawnRequest", "ParamsSize", "TheIsle.TIGameModeBase:AddSpawnRequest", "bLoadSaved", 0x1 },
        { "TryToRespawn", "Controller", "TheIsle.TIGameModeBase:TryToRespawn", "Controller", 0x0 },
        { "TryToRespawn", "PlayerSteamID", "TheIsle.TIGameModeBase:TryToRespawn", "PlayerSteamID", 0x0 },
        { "TryToRespawn", "ParamsSize", "TheIsle.TIGameModeBase:TryToRespawn", "PlayerSteamID", 0x10 },
        { "SetHealth", "NewHealth", "TheIsle.TICharacterBase:SetHealth", "NewHealth", 0x0 },
        { "TIEdibleSpawner", "Box", "TheIsle.TIEdibleSpawner", "Box", 0x0 },
        { "TIEdibleSpawner", "Sphere", "TheIsle.TIEdibleSpawner", "Sphere", 0x0 },
        { "TIEdibleSpawner", "AreaSpline", "TheIsle.TIEdibleSpawner", "AreaSpline", 0x0 },
        { "TIEdibleSpawner", "bShouldUseMigration", "TheIsle.TIEdibleSpawner", "bShouldUseMigration", 0x0 },
        { "TIEdibleSpawner", "AreaShape", "TheIsle.TIEdibleSpawner", "AreaShape", 0x0 },
        { "TIEdibleSpawner", "bJuvenilesZone", "TheIsle.TIEdibleSpawner", "bJuvenilesZone", 0x0 },
        { "TIEdibleSpawner", "MigrationDinoTypes", "TheIsle.TIEdibleSpawner", "MigrationDinoTypes", 0x0 },
        { "TIEdibleSpawner", "bBecameMassMig", "TheIsle.TIEdibleSpawner", "bBecameMassMigration", 0x0 },
        { "TIEdibleSpawner", "bStayActive", "TheIsle.TIEdibleSpawner", "bStayActive", 0x0 },
        { "TIEdibleSpawner", "bMigrateHere", "TheIsle.TIEdibleSpawner", "bMigrateHere", 0x0 },
        { "TIEdibleSpawner", "AllHerbivoresList", "TheIsle.TIEdibleSpawner", "AllHerbivoresList", 0x0 },
        { "TIEdibleSpawner", "MasterMigrationZone", "TheIsle.TIEdibleSpawner", "MasterMigrationZone", 0x0 },
        { "TIEdibleSpawner", "MigrationVisitorIDs", "TheIsle.TIEdibleSpawner", "MigrationVisitorIDs", 0x0 },
        { "TIEdibleSpawner", "NumberOfActivations", "TheIsle.TIEdibleSpawner", "NumberOfActivations", 0x0 },
        { "TIEdibleSpawner", "MigrationManager", "TheIsle.TIEdibleSpawner", "MigrationManager", 0x0 },
        { "TIEdibleSpawner", "SplinePoints", "TheIsle.TIEdibleSpawner", "SplineShapePointsList", 0x0 },
        { "TIEdibleSpawner", "bEligibleForSpeciesMigration", "TheIsle.TIEdibleSpawner", "bEligibleForSpeciesMigration", 0x0 },
        { "TIEdibleSpawner", "bEligibleForPlayerMigration", "TheIsle.TIEdibleSpawner", "bEligibleForPlayerMigration", 0x0 },
        { "TIEdibleSpawner", "SpeciesMigrationDinoTypes", "TheIsle.TIEdibleSpawner", "SpeciesMigrationDinoTypes", 0x0 },
        { "TIMigrationManager", "AllEdibleSpawners", "TheIsle.TIMigrationManager", "AllEdibleSpawners", 0x0 },
        { "TIMigrationManager", "AllHerbivoresToCheck", "TheIsle.TIMigrationManager", "AllHerbivoresToCheck", 0x0 },
        { "TIMigrationManager", "LastSetMassMigZone", "TheIsle.TIMigrationManager", "LastSetMassMigrationZone", 0x0 },
        { "TIMigrationManager", "bShouldHaveMassMig", "TheIsle.TIMigrationManager", "bShouldHaveMassMigration", 0x0 },
        { "TIMigrationManager", "TimeToCheckMassMig", "TheIsle.TIMigrationManager", "TimeToCheckForMassMigration", 0x0 },
        { "TIMigrationManager", "TimeBetweenMigChecks", "TheIsle.TIMigrationManager", "TimeBetweenMigrationChecks", 0x0 },
        { "TIMigrationManager", "bEventuallyRemoveAll", "TheIsle.TIMigrationManager", "bShouldEventuallyRemoveAllMigrations", 0x0 },
        { "TIMigrationManager", "bMigrationSystemEnabled", "TheIsle.TIMigrationManager", "bMigrationSystemEnabled", 0x0 },
        { "TIMigrationManager", "ActiveZonePerSpecies", "TheIsle.TIMigrationManager", "ActiveZonePerSpecies", 0x0 },
        { "SphereComponent", "SphereRadius", "Engine.SphereComponent", "SphereRadius", 0x0 },
        { "BoxComponent", "BoxExtent", "Engine.BoxComponent", "BoxExtent", 0x0 },
        { "TIPlayerData", "StructSize", "TheIsle.TIPlayerData", "PersistentInventoryData", 0x10 },
        { "CustomizerDataBase", "Size", "TheIsle.CustomizerDataBase", "SkinCode", 0x10 },
        { "GetCharacterData", "Character", "TheIsle.TISaveManager:GetCharacterData", "Character", 0x0 },
        { "GetCharacterData", "bForceSafe", "TheIsle.TISaveManager:GetCharacterData", "bForceSafe", 0x0 },
        { "GetCharacterData", "ReturnValue", "TheIsle.TISaveManager:GetCharacterData", "ReturnValue", 0x0 },
        { "PlayerDataToString", "PlayerData", "TheIsle.TISaveManager:PlayerDataToString", "PlayerData", 0x0 },
        { "PlayerDataToString", "ReturnValue", "TheIsle.TISaveManager:PlayerDataToString", "ReturnValue", 0x0 },
        { "StringToPlayerData", "String", "TheIsle.TISaveManager:StringToPlayerData", "String", 0x0 },
        { "StringToPlayerData", "ReturnValue", "TheIsle.TISaveManager:StringToPlayerData", "ReturnValue", 0x0 },
        { "RequestRespawn", "PlayerSteamID", "TheIsle.TIPlayerController:RequestRespawn", "PlayerSteamID", 0x0 },
        { "RequestRespawn", "Class", "TheIsle.TIPlayerController:RequestRespawn", "Class", 0x0 },
        { "RequestRespawn", "bAddHud", "TheIsle.TIPlayerController:RequestRespawn", "bAddHud", 0x0 },
        { "RequestRespawn", "bLoadSaved", "TheIsle.TIPlayerController:RequestRespawn", "bLoadSaved", 0x0 },
        { "RequestRespawn", "Location", "TheIsle.TIPlayerController:RequestRespawn", "Location", 0x0 },
        { "RequestRespawn", "bKeepLocation", "TheIsle.TIPlayerController:RequestRespawn", "bKeepLocation", 0x0 },
        { "RequestRespawn", "CustomizerData", "TheIsle.TIPlayerController:RequestRespawn", "CustomizerData", 0x0 },
        { "RequestRespawn", "ZoneName", "TheIsle.TIPlayerController:RequestRespawn", "ZoneName", 0x0 },
        { "RequestRespawn", "ParamsSize", "TheIsle.TIPlayerController:RequestRespawn", "ZoneName", 0x10 },
        { "UpdateChat", "Sender", "TheIsle.TIPlayerController:UpdateChat", "Sender", 0x0 },
        { "UpdateChat", "Text", "TheIsle.TIPlayerController:UpdateChat", "Text", 0x0 },
        { "UpdateChat", "SenderSteamId", "TheIsle.TIPlayerController:UpdateChat", "SenderSteamId", 0x0 },
        { "UpdateChat", "ChatMode", "TheIsle.TIPlayerController:UpdateChat", "ChatMode", 0x0 },
        { "UpdateChat", "bIsDev", "TheIsle.TIPlayerController:UpdateChat", "bIsDev", 0x0 },
        { "UpdateChat", "bIsAdmin", "TheIsle.TIPlayerController:UpdateChat", "bIsAdmin", 0x0 },
        { "GetChatMessage", "NewText", "TheIsle.TIPlayerController:GetChatMessage", "NewText", 0x0 },
        { "GetChatMessage", "ChatPlayerController", "TheIsle.TIPlayerController:GetChatMessage", "ChatPlayerController", 0x0 },
        { "GetChatMessage", "ChatMode", "TheIsle.TIPlayerController:GetChatMessage", "ChatMode", 0x0 },
        { "GetChatMessage", "NoFilterMsg", "TheIsle.TIPlayerController:GetChatMessage", "NoFilterMsg", 0x0 },
    };
    return t;
}

// ── small text helpers ──────────────────────────────────────────────────────

// Parses hex digits starting at `pos` (skipping spaces/tabs, and an optional
// "0x"). Returns false if there is no hex digit there.
inline bool ParseHexAt(const std::string& s, size_t pos, uint64_t& out)
{
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) ++pos;
    if (pos + 1 < s.size() && s[pos] == '0' && (s[pos + 1] == 'x' || s[pos + 1] == 'X')) pos += 2;
    uint64_t v = 0; bool any = false;
    for (; pos < s.size(); ++pos) {
        char c = s[pos]; int d;
        if      (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        v = (v << 4) | (uint64_t)d; any = true;
    }
    if (any) out = v;
    return any;
}

// If `line` contains `marker`, parses the hex number that follows it.
inline bool HexAfter(const std::string& line, const char* marker, uint64_t& out)
{
    size_t p = line.find(marker);
    if (p == std::string::npos) return false;
    return ParseHexAt(line, p + std::char_traits<char>::length(marker), out);
}

// ── UE4SS.log ───────────────────────────────────────────────────────────────
// The last occurrence of each line wins, the same as UpdateOffsets.ps1.
inline LogData ParseLog(std::istream& in)
{
    LogData d;
    std::string line;
    while (std::getline(in, line)) {
        uint64_t v;
        size_t p = line.find("MainExe @ ");
        if (p != std::string::npos && ParseHexAt(line, p + 10, v)) {
            d.base = v; d.haveBase = true;
            uint64_t sz;
            if (HexAfter(line, "size=", sz)) d.size = sz;
        }
        if (HexAfter(line, "[PS] Found GUObjectArray:",  v)) d.guobjects     = v;
        if (HexAfter(line, "[PS] Found FName::ToString:", v)) d.fnameToString = v;
        if (HexAfter(line, "ProcessEvent address",       v)) d.processEvent  = v;
    }
    return d;
}

// ── UE4SS_ObjectDump.txt ────────────────────────────────────────────────────
// Property lines look like:
//   [0000022...] StructProperty /Script/Engine.Controller:ControlRotation [o: 328] [ss: ...]
// The part after "/Script/" is "Class:Property", or "Class:Function:Parameter" for a
// function's parameter. Only the entries in the table are kept, matched exactly.
// The first line seen for an entry wins.
using DumpValues = std::unordered_map<std::string, uint64_t>;   // "Class:Property" -> offset

inline DumpValues ParseDump(std::istream& in)
{
    // Only the properties in the table are kept.
    std::unordered_map<std::string, bool> wanted;
    for (const MemberRow& r : MemberTable()) wanted[std::string(r.cls) + ":" + r.prop] = true;

    DumpValues out;
    std::string line;
    while (std::getline(in, line)) {
        size_t o = line.find("[o:");
        if (o == std::string::npos) continue;
        size_t p = line.find("Property /Script/");
        if (p == std::string::npos || p > o) continue;
        size_t start = p + 17;                       // length of "Property /Script/"
        size_t end   = line.find(' ', start);
        if (end == std::string::npos || end > o) continue;
        std::string token = line.substr(start, end - start);
        if (token.find(':') == std::string::npos) continue;
        if (!wanted.count(token) || out.count(token)) continue;
        uint64_t v;
        if (ParseHexAt(line, o + 3, v)) out[token] = v;
    }
    return out;
}

// ── Plan: what to write ─────────────────────────────────────────────────────
struct Plan {
    std::vector<Entry>       entries;
    std::vector<std::string> warnings;
};

// Builds the list of values to write. `peTimestamp` is the timestamp of the
// running exe. Values that cannot be found are left out (so the existing
// value stays) and reported in `warnings`.
inline Plan BuildPlan(const LogData& log, const DumpValues& dump, uint32_t peTimestamp)
{
    Plan p;
    auto addRva = [&](const char* key, uint64_t addr) {
        if (addr == 0) { p.warnings.push_back(std::string("not found in UE4SS.log: ") + key); return; }
        if (addr < log.base) { p.warnings.push_back(std::string("address below the image base, skipped: ") + key); return; }
        uint64_t rva = addr - log.base;
        if (log.size != 0 && rva >= log.size) {
            p.warnings.push_back(std::string("address outside the exe image, skipped: ") + key);
            return;
        }
        p.entries.push_back({ "rva", key, rva, 0 });
    };
    addRva("GObjects",      log.guobjects);
    addRva("FNameToString", log.fnameToString);
    addRva("ProcessEvent",  log.processEvent);

    for (const MemberRow& r : MemberTable()) {
        auto it = dump.find(std::string(r.cls) + ":" + r.prop);
        if (it == dump.end()) {
            p.warnings.push_back(std::string("not found in the dump: [") + r.section + "] " + r.key);
            continue;
        }
        p.entries.push_back({ r.section, r.key, it->second + r.delta, 0 });
    }
    p.entries.push_back({ "build", "pe_timestamp", (uint64_t)peTimestamp, 8 });
    return p;
}

// ── Rewriting offsets.ini ───────────────────────────────────────────────────
// Only the value after '=' changes. Comments, spacing, section order and line
// endings are kept. Keys that are not already in the file are NOT added (the
// mod then keeps using its built-in default) and are reported in `missing`.
struct ApplyResult {
    std::string              text;
    std::vector<std::string> changes;   // "[section] key: 0xOLD -> 0xNEW"
    std::vector<std::string> missing;   // "[section] key"
};

inline std::string HexText(uint64_t v, int width)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%0*llX", width, (unsigned long long)v);
    return buf;
}

inline ApplyResult ApplyToIni(const std::string& iniText, const std::vector<Entry>& entries)
{
    ApplyResult res;
    std::unordered_map<std::string, const Entry*> byKey;       // "section|key"
    std::unordered_map<std::string, bool>         seen;
    for (const Entry& e : entries) byKey[e.section + "|" + e.key] = &e;

    std::string section;
    size_t pos = 0;
    while (pos <= iniText.size()) {
        size_t nl = iniText.find('\n', pos);
        bool lastLine = (nl == std::string::npos);
        std::string line = iniText.substr(pos, lastLine ? std::string::npos : nl - pos);
        std::string cr;                                         // keep a trailing '\r'
        if (!line.empty() && line.back() == '\r') { cr = "\r"; line.pop_back(); }

        // section header?
        size_t i = 0;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i < line.size() && line[i] == '[') {
            size_t close = line.find(']', i);
            if (close != std::string::npos) section = line.substr(i + 1, close - i - 1);
        }
        else if (i < line.size() && line[i] != ';' && line[i] != '#') {
            // key line: <ws>key<ws>=<ws>0xHEX<rest>
            size_t k = i;
            while (k < line.size() && (std::isalnum((unsigned char)line[k]) || line[k] == '_')) ++k;
            std::string key = line.substr(i, k - i);
            size_t eq = k;
            while (eq < line.size() && (line[eq] == ' ' || line[eq] == '\t')) ++eq;
            if (!key.empty() && eq < line.size() && line[eq] == '=') {
                size_t v = eq + 1;
                while (v < line.size() && (line[v] == ' ' || line[v] == '\t')) ++v;
                auto it = byKey.find(section + "|" + key);
                uint64_t oldVal;
                if (it != byKey.end() && v + 1 < line.size() && line[v] == '0' &&
                    (line[v + 1] == 'x' || line[v + 1] == 'X') && ParseHexAt(line, v, oldVal))
                {
                    size_t e = v + 2;
                    while (e < line.size() && std::isxdigit((unsigned char)line[e])) ++e;
                    std::string rest = line.substr(e);
                    while (!rest.empty() && (rest.back() == ' ' || rest.back() == '\t')) rest.pop_back();
                    const Entry& en = *it->second;
                    int w = en.width;
                    if (oldVal != en.value)
                        res.changes.push_back("[" + section + "] " + key + ": " +
                                              HexText(oldVal, 0) + " -> " + HexText(en.value, w));
                    line = line.substr(0, v) + HexText(en.value, w) + rest;
                    seen[section + "|" + key] = true;
                }
            }
        }

        res.text += line + cr;
        if (lastLine) break;
        res.text += "\n";
        pos = nl + 1;
    }

    for (const Entry& e : entries)
        if (!seen.count(e.section + "|" + e.key))
            res.missing.push_back("[" + e.section + "] " + e.key);
    return res;
}

}   // namespace offsetupdate
}   // namespace ETUM
