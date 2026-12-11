param(
    [Parameter(Mandatory=$true)][string]$OffsetsPath,
    [Parameter(Mandatory=$true)][string]$LogPath,
    [Parameter(Mandatory=$true)][string]$DumpPath,
    [switch]$DryRun
)

# UpdateOffsets.ps1
# Refreshes offsets.ini from a UE4SS log and a UE4SS object dump. This is the
# manual version of the mod's automatic update (config.ini [offsets]
# auto_update); both use the same table.
#
# The RVAs come from the log, so the log must be from a run of the NEW game
# build. The member offsets come from the dump, which must also have been
# generated on the new build.
#
# pe_timestamp is read from TheIsleServer-Win64-Shipping.exe (one folder above
# this script's folder) when that file can be found.
#
# Not handled here: [UNetConnection] RemoteAddr (it is not in the dump; see
# UPDATING_RVAS.md).

$ErrorActionPreference = "Stop"

function Parse-Hex([string]$s) {
    $s = $s.Trim()
    if ($s -match '^0x') { return [Convert]::ToInt64($s.Substring(2), 16) }
    return [Convert]::ToInt64($s, 16)
}
function To-Hex([int64]$val) { return ("0x{0:X}" -f $val) }

# ---------------------------------------------------------------------------
# 1. UE4SS.log: image base, image size, and the three scanned addresses
# ---------------------------------------------------------------------------
Write-Host "Reading UE4SS.log ..."

$imageBase = $null; $imageSize = $null
$guobjects = $null; $fnameToString = $null; $processEvent = $null

Get-Content -Path $LogPath -ReadCount 1000 | ForEach-Object {
    foreach ($line in $_) {
        if ($line -match 'MainExe @ (0x[0-9A-Fa-f]+)\s+size=(0x[0-9A-Fa-f]+)') {
            $imageBase = Parse-Hex $Matches[1]
            $imageSize = Parse-Hex $Matches[2]
        }
        elseif ($line -match 'MainExe @ (0x[0-9A-Fa-f]+)') {
            $imageBase = Parse-Hex $Matches[1]
        }
        if ($line -match '\[PS\] Found GUObjectArray:\s*(0x[0-9A-Fa-f]+)')  { $guobjects     = Parse-Hex $Matches[1] }
        if ($line -match '\[PS\] Found FName::ToString:\s*(0x[0-9A-Fa-f]+)') { $fnameToString = Parse-Hex $Matches[1] }
        if ($line -match 'ProcessEvent address\s+(0x[0-9A-Fa-f]+)')          { $processEvent  = Parse-Hex $Matches[1] }
    }
}

if ($null -eq $imageBase) { throw "Could not find 'MainExe @ ...' in the log. Is this the right UE4SS.log?" }
Write-Host ("  ImageBase = 0x{0:X}" -f $imageBase)
if ($null -ne $imageSize) { Write-Host ("  ImageSize = 0x{0:X}" -f $imageSize) }

$rva = [ordered]@{}
if ($null -ne $guobjects)     { $rva["GObjects"]      = $guobjects - $imageBase }
if ($null -ne $fnameToString) { $rva["FNameToString"] = $fnameToString - $imageBase }
if ($null -ne $processEvent)  { $rva["ProcessEvent"]  = $processEvent - $imageBase }

foreach ($k in @("GObjects", "FNameToString", "ProcessEvent")) {
    if (-not $rva.Contains($k)) { Write-Host "  [WARN] $k not found in the log - leaving the existing value" }
}

# ---------------------------------------------------------------------------
# 2. Object dump: function addresses + class member offsets
# ---------------------------------------------------------------------------
# Every member offset comes from a UE4SS dump property line such as
#   StructProperty /Script/Engine.Controller:ControlRotation [o: 328]
# Some ini keys are a piece of a larger property, so a Delta is added:
#   ControlRotation is an FRotator: Pitch +0x0, Yaw +0x8, Roll +0x10
#   RelativeLocation is an FVector: X +0x0, Y +0x8, Z +0x10
#   PlayerNamePrivate is an FString: data pointer +0x0, length +0x8
# Section | Key | dump class | dump property | delta
$map = @(
    @("AController",         "PlayerState",        "Engine.Controller",       "PlayerState",        0x0),
    @("AController",         "Pawn",               "Engine.Controller",       "Pawn",               0x0),
    @("AController",         "ControlRotPitch",    "Engine.Controller",       "ControlRotation",    0x0),
    @("AController",         "ControlRotYaw",      "Engine.Controller",       "ControlRotation",    0x8),
    @("AController",         "ControlRotRoll",     "Engine.Controller",       "ControlRotation",    0x10),

    @("ATIPlayerController", "CheatManager",       "Engine.PlayerController", "CheatManager",       0x0),
    @("ATIPlayerController", "NetConnection",      "Engine.PlayerController", "NetConnection",      0x0),
    @("ATIPlayerController", "SteamId",            "TheIsle.TIPlayerController", "SteamId",            0x0),
    @("ATIPlayerController", "bIsAdminCred",       "TheIsle.TIPlayerController", "bIsAdminCred",       0x0),
    @("ATIPlayerController", "bIsDevCred",         "TheIsle.TIPlayerController", "bIsDevCred",         0x0),
    @("ATIPlayerController", "bIsSpectating",      "TheIsle.TIPlayerController", "bIsSpectating",      0x0),
    @("ATIPlayerController", "bPreparingToEntumb", "TheIsle.TIPlayerController", "bPreparingToEntumb", 0x0),

    @("APlayerState",        "UniqueId",           "Engine.PlayerState",      "UniqueID",           0x0),
    @("APlayerState",        "PawnPrivate",        "Engine.PlayerState",      "PawnPrivate",        0x0),
    @("APlayerState",        "PlayerNameData",     "Engine.PlayerState",      "PlayerNamePrivate",  0x0),
    @("APlayerState",        "PlayerNameNum",      "Engine.PlayerState",      "PlayerNamePrivate",  0x8),

    @("AActor",              "RootComponent",      "Engine.Actor",            "RootComponent",      0x0),

    @("USceneComponent",     "TranslationX",       "Engine.SceneComponent",   "RelativeLocation",   0x0),
    @("USceneComponent",     "TranslationY",       "Engine.SceneComponent",   "RelativeLocation",   0x8),
    @("USceneComponent",     "TranslationZ",       "Engine.SceneComponent",   "RelativeLocation",   0x10),

    @("ATICharacterBase",    "ID",                 "TheIsle.TICharacterBase", "ID",                 0x0),
    @("ATICharacterBase",    "SteamId",            "TheIsle.TICharacterBase", "SteamId",            0x0),
    @("ATICharacterBase",    "bIsDead",            "TheIsle.TICharacterBase", "bIsDead",            0x0),
    @("ATICharacterBase",    "bIsAIControlled",    "TheIsle.TICharacterBase", "bIsAIControlled",    0x0),
    @("ATICharacterBase",    "PlayerName",         "TheIsle.TICharacterBase", "PlayerName",         0x0),
    @("ATICharacterBase",    "GroupId",            "TheIsle.TICharacterBase", "GroupId",            0x0),
    @("ATICharacterBase",    "FoodType",           "TheIsle.TICharacterBase", "FoodType",           0x0),
    @("ATICharacterBase",    "CustomizerData",     "TheIsle.TICharacterBase", "CustomizerData",     0x0),

    @("ATIDinosaurBase",     "Growth",                          "TheIsle.TIDinosaurBase", "Growth",                          0x0),
    @("ATIDinosaurBase",     "PlayerMigrationZone",             "TheIsle.TIDinosaurBase", "PlayerMigrationZone",             0x0),
    @("ATIDinosaurBase",     "HorizontalCameraYawOffset",       "TheIsle.TIDinosaurBase", "HorizontalCameraYawOffset",       0x0),
    @("ATIDinosaurBase",     "DownwardsCameraYawOffset",        "TheIsle.TIDinosaurBase", "DownwardsCameraYawOffset",        0x0),
    @("ATIDinosaurBase",     "UpwardsCameraYawOffset",          "TheIsle.TIDinosaurBase", "UpwardsCameraYawOffset",          0x0),
    @("ATIDinosaurBase",     "Up45CameraYawOffset",             "TheIsle.TIDinosaurBase", "Up45CameraYawOffset",             0x0),
    @("ATIDinosaurBase",     "HorizontalCameraYawOffsetZoomed", "TheIsle.TIDinosaurBase", "HorizontalCameraYawOffsetZoomed", 0x0),
    @("ATIDinosaurBase",     "DownwardsCameraYawOffsetZoomed",  "TheIsle.TIDinosaurBase", "DownwardsCameraYawOffsetZoomed",  0x0),
    @("ATIDinosaurBase",     "UpwardsCameraYawOffsetZoomed",    "TheIsle.TIDinosaurBase", "UpwardsCameraYawOffsetZoomed",    0x0),
    @("ATIDinosaurBase",     "Up45CameraYawOffsetZoomed",       "TheIsle.TIDinosaurBase", "Up45CameraYawOffsetZoomed",       0x0),

    @("TIGameModeBase",      "AllPlayerControllers", "TheIsle.TIGameModeBase", "AllPlayerControllers", 0x0),

    # Game struct layouts (also in offsets.ini). "Derived" rows add a small amount to a field.
    @("TIPlayerData", "Key", "TheIsle.TIPlayerData", "Key", 0x0),
    @("TIPlayerData", "SteamId", "TheIsle.TIPlayerData", "SteamId", 0x0),
    @("TIPlayerData", "ID", "TheIsle.TIPlayerData", "ID", 0x0),
    @("TIPlayerData", "MateId", "TheIsle.TIPlayerData", "MateId", 0x0),
    @("TIPlayerData", "MateName", "TheIsle.TIPlayerData", "MateName", 0x0),
    @("TIPlayerData", "Class", "TheIsle.TIPlayerData", "Class", 0x0),
    @("TIPlayerData", "Ancestors", "TheIsle.TIPlayerData", "Ancestors", 0x0),
    @("TIPlayerData", "CustomizedData", "TheIsle.TIPlayerData", "CustomizedData", 0x0),
    @("TIPlayerData", "Location", "TheIsle.TIPlayerData", "Location", 0x0),
    @("TIPlayerData", "Yaw", "TheIsle.TIPlayerData", "Yaw", 0x0),
    @("TIPlayerData", "Growth", "TheIsle.TIPlayerData", "Growth", 0x0),
    @("TIPlayerData", "Health", "TheIsle.TIPlayerData", "Health", 0x0),
    @("TIPlayerData", "Stamina", "TheIsle.TIPlayerData", "Stamina", 0x0),
    @("TIPlayerData", "Hunger", "TheIsle.TIPlayerData", "Hunger", 0x0),
    @("TIPlayerData", "Thirst", "TheIsle.TIPlayerData", "Thirst", 0x0),
    @("TIPlayerData", "Oxygen", "TheIsle.TIPlayerData", "Oxygen", 0x0),
    @("TIPlayerData", "Blood", "TheIsle.TIPlayerData", "Blood", 0x0),
    @("TIPlayerData", "LockedDamage", "TheIsle.TIPlayerData", "LockedDamage", 0x0),
    @("TIPlayerData", "MaxStamina", "TheIsle.TIPlayerData", "MaxStamina", 0x0),
    @("TIPlayerData", "MaxHunger", "TheIsle.TIPlayerData", "MaxHunger", 0x0),
    @("TIPlayerData", "MaxThirst", "TheIsle.TIPlayerData", "MaxThirst", 0x0),
    @("TIPlayerData", "GroupId", "TheIsle.TIPlayerData", "GroupId", 0x0),
    @("TIPlayerData", "MouthGore", "TheIsle.TIPlayerData", "MouthGore", 0x0),
    @("TIPlayerData", "BleedingDamages", "TheIsle.TIPlayerData", "BleedingDamages", 0x0),
    @("TIPlayerData", "BleedingTimers", "TheIsle.TIPlayerData", "BleedingTimers", 0x0),
    @("TIPlayerData", "VomitDuration", "TheIsle.TIPlayerData", "VomitDuration", 0x0),
    @("TIPlayerData", "SavedNutrientsStruct", "TheIsle.TIPlayerData", "SavedNutrientsStruct", 0x0),
    @("TIPlayerData", "HeadFracturedHealth", "TheIsle.TIPlayerData", "HeadFracturedHealth", 0x0),
    @("TIPlayerData", "BodyFracturedHealth", "TheIsle.TIPlayerData", "BodyFracturedHealth", 0x0),
    @("TIPlayerData", "LegsFracturedHealth", "TheIsle.TIPlayerData", "LegsFracturedHealth", 0x0),
    @("TIPlayerData", "DietMeter", "TheIsle.TIPlayerData", "DietMeter", 0x0),
    @("TIPlayerData", "Special1", "TheIsle.TIPlayerData", "Special1", 0x0),
    @("TIPlayerData", "HallucinationMeter", "TheIsle.TIPlayerData", "HallucinationMeter", 0x0),
    @("TIPlayerData", "NegativeEffects", "TheIsle.TIPlayerData", "NegativeEffects", 0x0),
    @("TIPlayerData", "Mutations", "TheIsle.TIPlayerData", "Mutations", 0x0),
    @("TIPlayerData", "MutationRequirements", "TheIsle.TIPlayerData", "MutationRequirements", 0x0),
    @("TIPlayerData", "MutationProlificReproductionChild", "TheIsle.TIPlayerData", "MutationProlificReproductionChild", 0x0),
    @("TIPlayerData", "SavedSkinEffects", "TheIsle.TIPlayerData", "SavedSkinEffects", 0x0),
    @("TIPlayerData", "WetDirection", "TheIsle.TIPlayerData", "WetDirection", 0x0),
    @("TIPlayerData", "bIsSheltered", "TheIsle.TIPlayerData", "bIsSheltered", 0x0),
    @("TIPlayerData", "bCanUseSpawnCode", "TheIsle.TIPlayerData", "bCanUseSpawnCode", 0x0),
    @("TIPlayerData", "SpawnCodeTimesUsed", "TheIsle.TIPlayerData", "SpawnCodeTimesUsed", 0x0),
    @("TIPlayerData", "ElderReplicationStacksAmount", "TheIsle.TIPlayerData", "ElderReplicationStacksAmount", 0x0),
    @("TIPlayerData", "EligiblePrimeData", "TheIsle.TIPlayerData", "EligiblePrimeData", 0x0),
    @("TIPlayerData", "Eggs", "TheIsle.TIPlayerData", "Eggs", 0x0),
    @("CustomizerDataBase", "bIsFemale", "TheIsle.CustomizerDataBase", "bIsFemale", 0x0),
    @("CustomizerDataBase", "SkinVariation", "TheIsle.CustomizerDataBase", "SkinVariation", 0x0),
    @("CustomizerDataBase", "PatternIndex", "TheIsle.CustomizerDataBase", "PatternIndex", 0x0),
    @("CustomizerDataBase", "ThemeIndex", "TheIsle.CustomizerDataBase", "ThemeIndex", 0x0),
    @("CustomizerDataBase", "MaleDisplayColor", "TheIsle.CustomizerDataBase", "MaleDisplayColor", 0x0),
    @("CustomizerDataBase", "MarkingsColor", "TheIsle.CustomizerDataBase", "MarkingsColor", 0x0),
    @("CustomizerDataBase", "BodyColor", "TheIsle.CustomizerDataBase", "BodyColor", 0x0),
    @("CustomizerDataBase", "FlankColor", "TheIsle.CustomizerDataBase", "FlankColor", 0x0),
    @("CustomizerDataBase", "UnderbellyColor", "TheIsle.CustomizerDataBase", "UnderbellyColor", 0x0),
    @("CustomizerDataBase", "TeethColor", "TheIsle.CustomizerDataBase", "TeethColor", 0x0),
    @("CustomizerDataBase", "MouthColor", "TheIsle.CustomizerDataBase", "MouthColor", 0x0),
    @("CustomizerDataBase", "ClawsColor", "TheIsle.CustomizerDataBase", "ClawsColor", 0x0),
    @("CustomizerDataBase", "Detail1Color", "TheIsle.CustomizerDataBase", "Detail1Color", 0x0),
    @("CustomizerDataBase", "EyesColor", "TheIsle.CustomizerDataBase", "EyesColor", 0x0),
    @("CustomizerDataBase", "SkinCode", "TheIsle.CustomizerDataBase", "SkinCode", 0x0),
    @("NutrientsValues", "CarbValue", "TheIsle.NutrientsValues", "CarbValue", 0x0),
    @("NutrientsValues", "ProteinValue", "TheIsle.NutrientsValues", "ProteinValue", 0x0),
    @("NutrientsValues", "LipidValue", "TheIsle.NutrientsValues", "LipidValue", 0x0),
    @("NutrientsValues", "LastNutrientEaten", "TheIsle.NutrientsValues", "LastNutrientEaten", 0x0),
    @("NutrientsValues", "bMalnutrition", "TheIsle.NutrientsValues", "bMalnutrition", 0x0),
    @("NutrientsValues", "BonesValue", "TheIsle.NutrientsValues", "BonesValue", 0x0),
    @("NutrientsValues", "CannibalValue", "TheIsle.NutrientsValues", "CannibalValue", 0x0),
    @("NutrientsValues", "MagyValue", "TheIsle.NutrientsValues", "MagyValue", 0x0),
    @("NutrientsValues", "RottenFleshValue", "TheIsle.NutrientsValues", "RottenFleshValue", 0x0),
    @("NutrientsValues", "MushroomsValue", "TheIsle.NutrientsValues", "MushroomsValue", 0x0),
    @("NegativeEffects", "bSlovenly", "TheIsle.NegativeEffects", "bSlovenly", 0x0),
    @("NegativeEffects", "bFluidDeficient", "TheIsle.NegativeEffects", "bFluidDeficient", 0x0),
    @("NegativeEffects", "bHasCataracts", "TheIsle.NegativeEffects", "bHasCataracts", 0x0),
    @("NegativeEffects", "bGlassBones", "TheIsle.NegativeEffects", "bGlassBones", 0x0),
    @("NegativeEffects", "bIsSickState", "TheIsle.NegativeEffects", "bIsSickState", 0x0),
    @("NegativeEffects", "bIsHeadFractured", "TheIsle.NegativeEffects", "bIsHeadFractured", 0x0),
    @("NegativeEffects", "bIsBodyFractured", "TheIsle.NegativeEffects", "bIsBodyFractured", 0x0),
    @("NegativeEffects", "bIsLegsFractured", "TheIsle.NegativeEffects", "bIsLegsFractured", 0x0),
    @("ReplicatedMutationsData", "MutationSlot1", "TheIsle.ReplicatedMutationsData", "MutationSlot1", 0x0),
    @("ReplicatedMutationsData", "MutationSlot2", "TheIsle.ReplicatedMutationsData", "MutationSlot2", 0x0),
    @("ReplicatedMutationsData", "MutationSlot3", "TheIsle.ReplicatedMutationsData", "MutationSlot3", 0x0),
    @("ReplicatedMutationsData", "MutationSlot4", "TheIsle.ReplicatedMutationsData", "MutationSlot4", 0x0),
    @("ReplicatedMutationsData", "ParentMutationSlot1", "TheIsle.ReplicatedMutationsData", "ParentMutationSlot1", 0x0),
    @("ReplicatedMutationsData", "ParentMutationSlot2", "TheIsle.ReplicatedMutationsData", "ParentMutationSlot2", 0x0),
    @("ReplicatedMutationsData", "ParentMutationSlot3", "TheIsle.ReplicatedMutationsData", "ParentMutationSlot3", 0x0),
    @("ReplicatedMutationsData", "ParentMutationSlot4", "TheIsle.ReplicatedMutationsData", "ParentMutationSlot4", 0x0),
    @("ReplicatedMutationsData", "ElderMutationSlot1A", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot1A", 0x0),
    @("ReplicatedMutationsData", "ElderMutationSlot2A", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot2A", 0x0),
    @("ReplicatedMutationsData", "ElderMutationSlot3A", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot3A", 0x0),
    @("ReplicatedMutationsData", "ElderMutationSlot4A", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot4A", 0x0),
    @("ReplicatedMutationsData", "ElderMutationSlot1B", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot1B", 0x0),
    @("ReplicatedMutationsData", "ElderMutationSlot2B", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot2B", 0x0),
    @("ReplicatedMutationsData", "ElderMutationSlot3B", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot3B", 0x0),
    @("ReplicatedMutationsData", "ElderMutationSlot4B", "TheIsle.ReplicatedMutationsData", "ElderMutationSlot4B", 0x0),
    @("ReplicatedMutationsData", "PhotosyntheticTissueStatAdder", "TheIsle.ReplicatedMutationsData", "PhotosyntheticTissueStatAdder", 0x0),
    @("ReplicatedMutationsData", "PhotosynthesisStatAdder", "TheIsle.ReplicatedMutationsData", "PhotosynthesisStatAdder", 0x0),
    @("ReplicatedMutationsData", "NocturnalStatAdder", "TheIsle.ReplicatedMutationsData", "NocturnalStatAdder", 0x0),
    @("ReplicatedMutationsData", "FeatherweightTimeReducer", "TheIsle.ReplicatedMutationsData", "FeatherweightTimeReducer", 0x0),
    @("ReplicatedMutationsData", "HydrodynamicSwimSpeedAdder", "TheIsle.ReplicatedMutationsData", "HydrodynamicSwimSpeedAdder", 0x0),
    @("ReplicatedMutationsData", "CanPitOrgan", "TheIsle.ReplicatedMutationsData", "CanPitOrgan", 0x0),
    @("ReplicatedMutationsData", "WaderMultiplier", "TheIsle.ReplicatedMutationsData", "WaderMultiplier", 0x0),
    @("ReplicatedMutationsData", "bCanDeciferHumanWriting", "TheIsle.ReplicatedMutationsData", "bCanDeciferHumanWriting", 0x0),
    @("MutationsRequirements", "UnlockRequiredMutations", "TheIsle.MutationsRequirements", "UnlockRequiredMutations", 0x0),
    @("MutationsRequirements", "FractureMovementTime", "TheIsle.MutationsRequirements", "FractureMovementTime", 0x0),
    @("SkinEffects", "WetAmount", "TheIsle.SkinEffects", "WetAmount", 0x0),
    @("SkinEffects", "DuckweedAmount", "TheIsle.SkinEffects", "DuckweedAmount", 0x0),
    @("SkinEffects", "DryDuckweedAmount", "TheIsle.SkinEffects", "DryDuckweedAmount", 0x0),
    @("SkinEffects", "MudAmount", "TheIsle.SkinEffects", "MudAmount", 0x0),
    @("SkinEffects", "DryMudAmount", "TheIsle.SkinEffects", "DryMudAmount", 0x0),
    @("SkinEffects", "BloodAmount", "TheIsle.SkinEffects", "BloodAmount", 0x0),
    @("SkinEffects", "DryBloodAmount", "TheIsle.SkinEffects", "DryBloodAmount", 0x0),
    @("SkinEffects", "DirtAmount", "TheIsle.SkinEffects", "DirtAmount", 0x0),
    @("SkinEffects", "DustAmount", "TheIsle.SkinEffects", "DustAmount", 0x0),
    @("SkinEffects", "VomitAmount", "TheIsle.SkinEffects", "VomitAmount", 0x0),
    @("TIEgg", "bExists", "TheIsle.TIEgg", "bExists", 0x0),
    @("TIEgg", "Progress", "TheIsle.TIEgg", "Progress", 0x0),
    @("TIEgg", "ProteinContent", "TheIsle.TIEgg", "ProteinContent", 0x0),
    @("TIEgg", "LipidContent", "TheIsle.TIEgg", "LipidContent", 0x0),
    @("TIEgg", "CarbContent", "TheIsle.TIEgg", "CarbContent", 0x0),
    @("TIEgg", "Stride", "TheIsle.TIEgg", "CarbContent", 0x4),
    @("TIPlayerData", "ReturnBufferSize", "TheIsle.TIPlayerData", "PersistentInventoryData", 0x20),
    @("TISpawnData", "RequestTime", "TheIsle.TISpawnData", "RequestTime", 0x0),
    @("TISpawnData", "Controller", "TheIsle.TISpawnData", "Controller", 0x0),
    @("TISpawnData", "SteamId", "TheIsle.TISpawnData", "SteamId", 0x0),
    @("TISpawnData", "Class", "TheIsle.TISpawnData", "Class", 0x0),
    @("TISpawnData", "bKeepActualLoc", "TheIsle.TISpawnData", "bKeepActualLoc", 0x0),
    @("TISpawnData", "bLoadOnly", "TheIsle.TISpawnData", "bLoadOnly", 0x0),
    @("TISpawnData", "bDefaultSpawn", "TheIsle.TISpawnData", "bDefaultSpawn", 0x0),
    @("TISpawnData", "SpawnLocation", "TheIsle.TISpawnData", "SpawnLocation", 0x0),
    @("TISpawnData", "CustomizerData", "TheIsle.TISpawnData", "CustomizerData", 0x0),
    @("TISpawnData", "Nest", "TheIsle.TISpawnData", "Nest", 0x0),
    @("TISpawnData", "EggIndex", "TheIsle.TISpawnData", "EggIndex", 0x0),
    @("TISpawnData", "ZoneName", "TheIsle.TISpawnData", "ZoneName", 0x0),
    @("TISpawnData", "bUseQuickRespawn", "TheIsle.TISpawnData", "bUseQuickRespawn", 0x0),
    @("TISpawnData", "bPreserveSpawnLocation", "TheIsle.TISpawnData", "bPreserveSpawnLocation", 0x0),
    @("TISpawnData", "bForceWaterConfinement", "TheIsle.TISpawnData", "bForceWaterConfinement", 0x0),
    @("TISpawnData", "bBypassServerPersistence", "TheIsle.TISpawnData", "bBypassServerPersistence", 0x0),
    @("TISpawnData", "bSpawnGenericCharacter", "TheIsle.TISpawnData", "bSpawnGenericCharacter", 0x0),
    @("TISpawnData", "PlayerData", "TheIsle.TISpawnData", "PlayerData", 0x0),
    @("TISpawnData", "bPersistenceLoadStarted", "TheIsle.TISpawnData", "bPersistenceLoadStarted", 0x0),
    @("TISpawnData", "bPersistenceLoadComplete", "TheIsle.TISpawnData", "bPersistenceLoadComplete", 0x0),
    @("TISpawnData", "PersistenceLoadRequestId", "TheIsle.TISpawnData", "PersistenceLoadRequestId", 0x0),
    @("TISpawnData", "Size", "TheIsle.TISpawnData", "PersistenceLoadRequestId", 0x8),
    @("AddSpawnRequest", "bAddHud", "TheIsle.TIGameModeBase:AddSpawnRequest", "bAddHud", 0x0),
    @("AddSpawnRequest", "bLoadSaved", "TheIsle.TIGameModeBase:AddSpawnRequest", "bLoadSaved", 0x0),
    @("AddSpawnRequest", "ParamsSize", "TheIsle.TIGameModeBase:AddSpawnRequest", "bLoadSaved", 0x1),
    @("TryToRespawn", "Controller", "TheIsle.TIGameModeBase:TryToRespawn", "Controller", 0x0),
    @("TryToRespawn", "PlayerSteamID", "TheIsle.TIGameModeBase:TryToRespawn", "PlayerSteamID", 0x0),
    @("TryToRespawn", "ParamsSize", "TheIsle.TIGameModeBase:TryToRespawn", "PlayerSteamID", 0x10),
    @("SetHealth", "NewHealth", "TheIsle.TICharacterBase:SetHealth", "NewHealth", 0x0),
    @("TIEdibleSpawner", "Box", "TheIsle.TIEdibleSpawner", "Box", 0x0),
    @("TIEdibleSpawner", "Sphere", "TheIsle.TIEdibleSpawner", "Sphere", 0x0),
    @("TIEdibleSpawner", "AreaSpline", "TheIsle.TIEdibleSpawner", "AreaSpline", 0x0),
    @("TIEdibleSpawner", "bShouldUseMigration", "TheIsle.TIEdibleSpawner", "bShouldUseMigration", 0x0),
    @("TIEdibleSpawner", "AreaShape", "TheIsle.TIEdibleSpawner", "AreaShape", 0x0),
    @("TIEdibleSpawner", "bJuvenilesZone", "TheIsle.TIEdibleSpawner", "bJuvenilesZone", 0x0),
    @("TIEdibleSpawner", "MigrationDinoTypes", "TheIsle.TIEdibleSpawner", "MigrationDinoTypes", 0x0),
    @("TIEdibleSpawner", "bBecameMassMig", "TheIsle.TIEdibleSpawner", "bBecameMassMigration", 0x0),
    @("TIEdibleSpawner", "bStayActive", "TheIsle.TIEdibleSpawner", "bStayActive", 0x0),
    @("TIEdibleSpawner", "bMigrateHere", "TheIsle.TIEdibleSpawner", "bMigrateHere", 0x0),
    @("TIEdibleSpawner", "AllHerbivoresList", "TheIsle.TIEdibleSpawner", "AllHerbivoresList", 0x0),
    @("TIEdibleSpawner", "MasterMigrationZone", "TheIsle.TIEdibleSpawner", "MasterMigrationZone", 0x0),
    @("TIEdibleSpawner", "MigrationVisitorIDs", "TheIsle.TIEdibleSpawner", "MigrationVisitorIDs", 0x0),
    @("TIEdibleSpawner", "NumberOfActivations", "TheIsle.TIEdibleSpawner", "NumberOfActivations", 0x0),
    @("TIEdibleSpawner", "MigrationManager", "TheIsle.TIEdibleSpawner", "MigrationManager", 0x0),
    @("TIEdibleSpawner", "SplinePoints", "TheIsle.TIEdibleSpawner", "SplineShapePointsList", 0x0),
    @("TIEdibleSpawner", "bEligibleForSpeciesMigration", "TheIsle.TIEdibleSpawner", "bEligibleForSpeciesMigration", 0x0),
    @("TIEdibleSpawner", "bEligibleForPlayerMigration", "TheIsle.TIEdibleSpawner", "bEligibleForPlayerMigration", 0x0),
    @("TIEdibleSpawner", "SpeciesMigrationDinoTypes", "TheIsle.TIEdibleSpawner", "SpeciesMigrationDinoTypes", 0x0),
    @("TIMigrationManager", "AllEdibleSpawners", "TheIsle.TIMigrationManager", "AllEdibleSpawners", 0x0),
    @("TIMigrationManager", "AllHerbivoresToCheck", "TheIsle.TIMigrationManager", "AllHerbivoresToCheck", 0x0),
    @("TIMigrationManager", "LastSetMassMigZone", "TheIsle.TIMigrationManager", "LastSetMassMigrationZone", 0x0),
    @("TIMigrationManager", "bShouldHaveMassMig", "TheIsle.TIMigrationManager", "bShouldHaveMassMigration", 0x0),
    @("TIMigrationManager", "TimeToCheckMassMig", "TheIsle.TIMigrationManager", "TimeToCheckForMassMigration", 0x0),
    @("TIMigrationManager", "TimeBetweenMigChecks", "TheIsle.TIMigrationManager", "TimeBetweenMigrationChecks", 0x0),
    @("TIMigrationManager", "bEventuallyRemoveAll", "TheIsle.TIMigrationManager", "bShouldEventuallyRemoveAllMigrations", 0x0),
    @("TIMigrationManager", "bMigrationSystemEnabled", "TheIsle.TIMigrationManager", "bMigrationSystemEnabled", 0x0),
    @("TIMigrationManager", "ActiveZonePerSpecies", "TheIsle.TIMigrationManager", "ActiveZonePerSpecies", 0x0),
    @("SphereComponent", "SphereRadius", "Engine.SphereComponent", "SphereRadius", 0x0),
    @("BoxComponent", "BoxExtent", "Engine.BoxComponent", "BoxExtent", 0x0),
    @("TIPlayerData", "StructSize", "TheIsle.TIPlayerData", "PersistentInventoryData", 0x10),
    @("CustomizerDataBase", "Size", "TheIsle.CustomizerDataBase", "SkinCode", 0x10),
    @("GetCharacterData", "Character", "TheIsle.TISaveManager:GetCharacterData", "Character", 0x0),
    @("GetCharacterData", "bForceSafe", "TheIsle.TISaveManager:GetCharacterData", "bForceSafe", 0x0),
    @("GetCharacterData", "ReturnValue", "TheIsle.TISaveManager:GetCharacterData", "ReturnValue", 0x0),
    @("PlayerDataToString", "PlayerData", "TheIsle.TISaveManager:PlayerDataToString", "PlayerData", 0x0),
    @("PlayerDataToString", "ReturnValue", "TheIsle.TISaveManager:PlayerDataToString", "ReturnValue", 0x0),
    @("StringToPlayerData", "String", "TheIsle.TISaveManager:StringToPlayerData", "String", 0x0),
    @("StringToPlayerData", "ReturnValue", "TheIsle.TISaveManager:StringToPlayerData", "ReturnValue", 0x0),
    @("RequestRespawn", "PlayerSteamID", "TheIsle.TIPlayerController:RequestRespawn", "PlayerSteamID", 0x0),
    @("RequestRespawn", "Class", "TheIsle.TIPlayerController:RequestRespawn", "Class", 0x0),
    @("RequestRespawn", "bAddHud", "TheIsle.TIPlayerController:RequestRespawn", "bAddHud", 0x0),
    @("RequestRespawn", "bLoadSaved", "TheIsle.TIPlayerController:RequestRespawn", "bLoadSaved", 0x0),
    @("RequestRespawn", "Location", "TheIsle.TIPlayerController:RequestRespawn", "Location", 0x0),
    @("RequestRespawn", "bKeepLocation", "TheIsle.TIPlayerController:RequestRespawn", "bKeepLocation", 0x0),
    @("RequestRespawn", "CustomizerData", "TheIsle.TIPlayerController:RequestRespawn", "CustomizerData", 0x0),
    @("RequestRespawn", "ZoneName", "TheIsle.TIPlayerController:RequestRespawn", "ZoneName", 0x0),
    @("RequestRespawn", "ParamsSize", "TheIsle.TIPlayerController:RequestRespawn", "ZoneName", 0x10),
    @("UpdateChat", "Sender", "TheIsle.TIPlayerController:UpdateChat", "Sender", 0x0),
    @("UpdateChat", "Text", "TheIsle.TIPlayerController:UpdateChat", "Text", 0x0),
    @("UpdateChat", "SenderSteamId", "TheIsle.TIPlayerController:UpdateChat", "SenderSteamId", 0x0),
    @("UpdateChat", "ChatMode", "TheIsle.TIPlayerController:UpdateChat", "ChatMode", 0x0),
    @("UpdateChat", "bIsDev", "TheIsle.TIPlayerController:UpdateChat", "bIsDev", 0x0),
    @("UpdateChat", "bIsAdmin", "TheIsle.TIPlayerController:UpdateChat", "bIsAdmin", 0x0),
    @("GetChatMessage", "NewText", "TheIsle.TIPlayerController:GetChatMessage", "NewText", 0x0),
    @("GetChatMessage", "ChatPlayerController", "TheIsle.TIPlayerController:GetChatMessage", "ChatPlayerController", 0x0),
    @("GetChatMessage", "ChatMode", "TheIsle.TIPlayerController:GetChatMessage", "ChatMode", 0x0),
    @("GetChatMessage", "NoFilterMsg", "TheIsle.TIPlayerController:GetChatMessage", "NoFilterMsg", 0x0)
)
# Not in this table on purpose: [UNetConnection] RemoteAddr (not in the dump).

# What we want from the dump, keyed "Class:Property"
$wantedProps = @{}
foreach ($m in $map) { $wantedProps[($m[2] + ":" + $m[3])] = $null }

Write-Host ""
Write-Host "Reading the object dump (this can take a moment) ..."

$reader = [System.IO.StreamReader]::new($DumpPath)
try {
    while ($null -ne ($line = $reader.ReadLine())) {
        if ($line.Contains("[o:")) {
            # "Class:Property" or "Class:Function:Parameter"; only the wanted entries are kept
            if ($line -match '\w+Property /Script/([^\s]+)\s+\[o:\s*([0-9A-Fa-f]+)\]') {
                $key = $Matches[1]
                if ($wantedProps.ContainsKey($key) -and $null -eq $wantedProps[$key]) {
                    $wantedProps[$key] = Parse-Hex $Matches[2]
                }
            }
        }
    }
}
finally { $reader.Close() }

# --- pe_timestamp, read from the server exe --------------------------------
$peStamp = $null
$exePath = Join-Path (Split-Path -Parent (Split-Path -Parent $OffsetsPath)) "TheIsleServer-Win64-Shipping.exe"
if (Test-Path $exePath) {
    $fs = [System.IO.File]::Open($exePath, "Open", "Read", "ReadWrite")
    try {
        $br = New-Object System.IO.BinaryReader($fs)
        $fs.Seek(0x3C, "Begin") | Out-Null; $peOff = $br.ReadInt32()
        $fs.Seek($peOff + 8, "Begin") | Out-Null; $peStamp = $br.ReadUInt32()
    }
    finally { $fs.Close() }
    Write-Host ("  PE timestamp of the server exe = 0x{0:X8}" -f $peStamp)
} else {
    Write-Host "  [WARN] Server exe not found at $exePath - pe_timestamp left as it is"
}

# --- member offsets ---------------------------------------------------------
$members = @{}   # section -> key -> value
$missing = New-Object System.Collections.Generic.List[string]
foreach ($m in $map) {
    $section = $m[0]; $iniKey = $m[1]; $propKey = $m[2] + ":" + $m[3]; $delta = $m[4]
    if (-not $members.ContainsKey($section)) { $members[$section] = @{} }
    if ($null -ne $wantedProps[$propKey]) {
        $members[$section][$iniKey] = $wantedProps[$propKey] + $delta
    } else {
        $missing.Add("[$section] $iniKey  (dump entry $propKey)")
    }
}
if ($missing.Count -gt 0) {
    Write-Host ""
    Write-Host "  [WARN] Not found in the dump - existing values kept:"
    foreach ($x in $missing) { Write-Host ("         " + $x) }
}

# ---------------------------------------------------------------------------
# 3. Rewrite offsets.ini (values only; comments and spacing are kept)
# ---------------------------------------------------------------------------
$lines = Get-Content -Path $OffsetsPath -Encoding UTF8
$newLines = New-Object System.Collections.Generic.List[string]
$changes = New-Object System.Collections.Generic.List[string]
$section = ""

foreach ($line in $lines) {
    if ($line -match '^\s*\[([^\]]+)\]\s*$') {
        $section = $Matches[1].Trim()
        $newLines.Add($line)
        continue
    }
    $newValue = $null
    if ($line -match '^(\s*)(\w+)(\s*=\s*)(0x[0-9A-Fa-f]+)(.*)$') {
        $key = $Matches[2]
        if ($section -eq "build" -and $key -eq "pe_timestamp" -and $null -ne $peStamp) { $newValue = [int64]$peStamp }
        elseif ($section -eq "rva" -and $rva.Contains($key)) { $newValue = [int64]$rva[$key] }
        elseif ($members.ContainsKey($section) -and $members[$section].ContainsKey($key)) { $newValue = [int64]$members[$section][$key] }
        if ($null -ne $newValue) {
            $old = Parse-Hex $Matches[4]
            $newText = To-Hex $newValue
            if ($section -eq "build") { $newText = ("0x{0:X8}" -f $newValue) }
            if ($old -ne $newValue) { $changes.Add(("[{0}] {1}: {2} -> {3}" -f $section, $key, (To-Hex $old), $newText)) }
            $newLines.Add(("{0}{1}{2}{3}{4}" -f $Matches[1], $Matches[2], $Matches[3], $newText, $Matches[5].TrimEnd()))
            continue
        }
    }
    $newLines.Add($line)
}

Write-Host ""
if ($changes.Count -eq 0) {
    Write-Host "No values changed - offsets.ini already matches this log and dump."
} else {
    Write-Host ("{0} value(s) changed:" -f $changes.Count)
    foreach ($c in $changes) { Write-Host ("  " + $c) }
}

if ($DryRun) {
    Write-Host ""
    Write-Host "Dry run: offsets.ini was NOT modified."
} else {
    $utf8NoBom = New-Object System.Text.UTF8Encoding $false
    [System.IO.File]::WriteAllLines($OffsetsPath, $newLines.ToArray(), $utf8NoBom)
    Write-Host ""
    Write-Host "offsets.ini written."
}

Write-Host ""
Write-Host "Still to do by hand (see UPDATING_RVAS.md):"
Write-Host "  - [UNetConnection] RemoteAddr: not in the dump. Check it with the mod's NetConnScan log lines."
Write-Host "  - Restart the server."
Write-Host ""
Write-Host "Done."
