// ============================================================
// PURPOSE: mod_offset_report.h implementation. See that file for why this
//          exists and why it is a file rather than a panel.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "mod_offset_report.h"
#include "mod_offset_scanner.h"
#include "mod_config.h"
#include "mod_logger.h"

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::offset_report {

namespace {

// One scan target as the report sees it. `critical` decides whether a miss
// is reported as BROKEN or as a note: several targets are genuinely
// optional (diagnostic hooks, exploratory ones), and reporting those as
// failures on every patch day would train the reader to ignore the file —
// which is the one outcome that makes it worthless.
struct Target {
    const char* name;
    uintptr_t   addr;
    bool        critical;
    const char* note;
};

std::string Hex(uintptr_t v)
{
    std::ostringstream o;
    o << "0x" << std::hex << std::uppercase << v;
    return o.str();
}

// RVA is what a UE4SS dump gives you, so the report prints it alongside the
// absolute address — it is the form you actually compare against a dump.
std::string RvaOf(uintptr_t addr, uintptr_t imageBase)
{
    if (!addr || !imageBase || addr < imageBase) return "-";
    return Hex(addr - imageBase);
}

void WriteSection(std::ostringstream& o, const char* title)
{
    o << "\n" << title << "\n";
    for (size_t i = 0; i < 78; ++i) o << '-';
    o << "\n";
}

} // anonymous namespace

bool WriteReport(const ScanResults& scan, const std::wstring& reportsDir)
{
    if (reportsDir.empty()) {
        LOG_WARN("[OffsetReport] reportsDir not set — offset_health.txt not written.");
        return false;
    }

    const auto& off = ETUM::g_cfg.offsets;

    // ── Tier 1: runtime-resolved scan targets ────────────────────────────
    // Only tier where "resolved" is a fact rather than a claim.
    const Target targets[] = {
        { "SetAdminCred (native body)",        scan.setAdminCredBody,          true,
          "Primary connect signal. Everything player-scoped depends on it." },
        { "UpdateChat (native body)",          scan.updateChatBody,            false,
          "One of the two chat modes; exactly one is expected to resolve." },
        { "GetChatMessage (native body)",      scan.getChatMessageBody,        false,
          "The other chat mode." },
        { "Conv_TextToString (UFunction)",     scan.convTextToStringFuncObj,   true,
          "Reads FText without decoding its layout. Chat depends on it." },
        { "Conv_StringToText (UFunction)",     scan.convStringToTextFuncObj,   false,
          "Write direction. Used by the notification system." },
        { "ClientShowNotification (UFunction)", scan.clientShowNotificationFuncObj, false,
          "In-game on-screen notifications — point rewards, etc." },
        { "AdminPawn class",                   scan.adminPawnClassObj,         true,
          "Free-cam detection. A miss makes admin free-cam look like a respawn." },
        { "DinosaurBase class",                scan.dinosaurBaseClassObj,      true,
          "Pawn classification, used by skins and capture." },
        { "CharacterBase class",               scan.characterBaseClassObj,     true,
          "Pawn classification." },
        { "EdibleSpawner class",               scan.edibleSpawnerClassObj,     false,
          "Map zone overlay source." },
        { "GetCharacterData (native body)",    scan.getCharacterDataBody,      false,
          "Diagnostic only." },
        { "GetCharacterData (UFunction)",      scan.getCharacterDataFuncObj,   false,
          "Diagnostic only." },
        { "SaveManager CDO",                   scan.saveManagerCDO,            true,
          "Snapshot capture and restore both call through it." },
        { "StringToPlayerData (UFunction)",    scan.stringToPlayerDataFuncObj, true,
          "Restore path." },
        { "PlayerDataToString (UFunction)",    scan.playerDataToStringFuncObj, true,
          "Capture path." },
        { "LoadPlayer (UFunction)",            scan.loadPlayerFuncObj,         true,
          "Restore path." },
        { "RequestRespawn (UFunction)",        scan.requestRespawnFuncObj,     true,
          "Restore and admin spawn." },
        { "RequestRespawn (native body)",      scan.requestRespawnBody,        false,
          "Hook target." },
        { "TryToRespawn (UFunction)",          scan.tryToRespawnFuncObj,       false,
          "Alternate respawn path." },
        { "AddSpawnRequest (UFunction)",       scan.addSpawnRequestFuncObj,    true,
          "Admin dino creation." },
        { "AddSpawnRequest (native body)",     scan.addSpawnRequestBody,       false,
          "Diagnostic hook." },
        { "SetHealth (UFunction, on class)",   scan.setHealthCharFuncObj,      false,
          "Owner-qualified — name collides." },
        { "DestroyCorpse (UFunction)",         scan.destroyCorpseFuncObj,      false,
          "Admin restore cleanup." },
        { "ApplyDamage (native body, on class)", scan.applyDamageBody,         false,
          "Kill feed PRIMARY attribution. Owner-qualified: the engine's own "
          "UGameplayStatics::ApplyDamage shares the name. A miss falls back "
          "to the server-log kill records, so the kill feed degrades rather "
          "than breaks." },
        { "SurvivalGameMode class",            scan.survivalGameModeClassObj,  false,
          "Game mode instance lookup." },
        { "GameMode instance",                 scan.gameModeInstance,          false,
          "Resolved from the class above." },
    };

    int resolved = 0, missing = 0, criticalMissing = 0;
    for (const auto& t : targets) {
        if (t.addr) ++resolved;
        else { ++missing; if (t.critical) ++criticalMissing; }
    }

    std::ostringstream o;
    o << "ETUM — Offset Health Report\n";
    for (size_t i = 0; i < 78; ++i) o << '=';
    o << "\n";
    o << "Written at startup, overwritten each run. Describes THIS process only.\n";
    o << "Image base: " << Hex(scan.imageBase) << "\n";
    o << "Scan targets: " << resolved << " resolved, " << missing << " missing ("
      << criticalMissing << " critical)\n";

    if (criticalMissing > 0) {
        o << "\n*** " << criticalMissing << " CRITICAL TARGET(S) DID NOT RESOLVE. ***\n";
        o << "*** Re-dump offsets with UE4SS; the entries marked BROKEN below are the ones to fix. ***\n";
    } else if (missing > 0) {
        o << "\nAll critical targets resolved. Missing entries below are optional.\n";
    } else {
        o << "\nEverything resolved.\n";
    }

    WriteSection(o, "TIER 1 — UFunction / class scan targets (resolved at runtime)");
    o << "These are FACTS: the scanner either found them in GUObjectArray or it\n"
         "did not. RVA is the form to compare against a UE4SS dump.\n\n";
    for (const auto& t : targets) {
        const char* state = t.addr ? "ok     "
                                   : (t.critical ? "BROKEN " : "missing");
        o << "  [" << state << "] " << t.name << "\n";
        o << "      addr=" << Hex(t.addr) << "  rva=" << RvaOf(t.addr, scan.imageBase) << "\n";
        if (t.note && *t.note) o << "      " << t.note << "\n";
    }

    WriteSection(o, "TIER 2 — class field offsets (offsets.ini, admin-editable)");
    o << "Values IN USE this run. These cannot be validated at runtime — a wrong\n"
         "one reads plausible garbage rather than failing — so they are listed for\n"
         "comparison against a dump, not checked.\n\n";
    o << "  [ATIPlayerController]\n";
    o << "      SteamId              = " << Hex(off.ti_SteamId) << "\n";
    o << "      Pawn                 = " << Hex(off.ctrl_Pawn) << "\n";
    o << "  [ATICharacterBase]\n";
    o << "      SteamId              = " << Hex(off.char_SteamId) << "\n";
    o << "      PlayerName           = " << Hex(off.char_PlayerName)
      << "   <-- UNVERIFIED on this build: reads empty in practice.\n"
         "                                     Names come from PlayerStore instead.\n";
    o << "      CustomizerData       = " << Hex(off.char_CustomizerData) << "\n";
    o << "  [UObject]\n";
    o << "      ClassPrivate         = " << Hex(off.obj_ClassPrivate) << "\n";

    WriteSection(o, "TIER 3 — struct layouts (compiled in, NOT admin-editable)");
    o << "mod_dino_apply.cpp's spawn:: block — the layout of AddSpawnRequest's\n"
         "SpawnData. Deliberately not in offsets.ini: an admin cannot verify a\n"
         "struct offset, and a wrong one corrupts a spawn rather than failing\n"
         "cleanly. Listed here because nothing else lists them, and they break on\n"
         "a patch exactly like everything above.\n\n"
         "  Re-check these against /Script/TheIsle.TISpawnData in a fresh dump:\n"
         "      RequestTime      = 0x00   (float)\n"
         "      Controller       = 0x08   (UObject*)\n"
         "      SteamId          = 0x10   (FString)\n"
         "      Class            = 0x20   (FString)\n"
         "      bKeepActualLoc   = 0x30   (bool)\n"
         "      bLoadOnly        = 0x31   (bool)\n"
         "      bDefaultSpawn    = 0x32   (bool)\n"
         "      SpawnLocation    = 0x38   (FVector, 3x double)\n"
         "      CustomizerData   = 0x50   (CustomizerDataBase, 200 bytes)\n"
         "      Nest             = 0x118  (UObject*)\n"
         "      EggIndex         = 0x120  (int32)\n"
         "      ZoneName         = 0x128  (FText, 16 bytes)\n"
         "\n"
         "  Also compiled in, same caveat:\n"
         "      UObject::NamePrivate FName index = 0x18\n"
         "        (mod_killfeed.cpp kObjFNameIndex, mod_offset_scanner.cpp)\n";

    WriteSection(o, "WHAT TO DO AFTER A GAME PATCH");
    o << "  1. Run the game server with UE4SS and generate a fresh object dump.\n"
         "  2. Fix every TIER 1 entry marked BROKEN — look up the function by name\n"
         "     in the dump. Owner-qualified entries must match the RIGHT class.\n"
         "  3. Re-check TIER 2 against the dump's class field offsets and edit\n"
         "     offsets.ini. Nothing here fails loudly, so this step is easy to skip\n"
         "     and expensive to have skipped.\n"
         "  4. Re-check TIER 3 against the dump's struct definitions. Editing these\n"
         "     means editing source.\n";

    // ── Write it ─────────────────────────────────────────────────────────
    const std::wstring path = reportsDir + L"\\offset_health.txt";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        LOG_WARN("[OffsetReport] Could not open %ls for writing.", path.c_str());
        return false;
    }
    const std::string body = o.str();
    out.write(body.data(), (std::streamsize)body.size());
    out.close();

    if (criticalMissing > 0) {
        LOG_WARN("[OffsetReport] %d CRITICAL scan target(s) did not resolve — see %ls",
            criticalMissing, path.c_str());
    } else {
        LOG_BASIC("[OffsetReport] Wrote %ls — %d resolved, %d missing (all optional).",
            path.c_str(), resolved, missing);
    }
    return true;
}

} // namespace ETUM::offset_report
