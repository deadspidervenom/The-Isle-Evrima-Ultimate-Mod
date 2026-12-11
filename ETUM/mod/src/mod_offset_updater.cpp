// ============================================================
// PURPOSE: File and logging side of the automatic offsets.ini update.
//          See mod_offset_updater.h for the rules, and
//          mod_offset_updater_core.h for the parsing.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "mod_offset_updater.h"
#include "mod_offset_updater_core.h"
#include "mod_logger.h"

namespace ETUM {
namespace offsetupdate {

namespace {

bool FileExists(const std::wstring& path)
{
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool ReadWholeFile(const std::wstring& path, std::string& out)
{
    std::ifstream f(std::filesystem::path(path), std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

// "2026-11-26 18:30" in local time, or "unknown".
std::string LastWriteText(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return "unknown";
    FILETIME local; SYSTEMTIME st;
    if (!FileTimeToLocalFileTime(&d.ftLastWriteTime, &local) || !FileTimeToSystemTime(&local, &st))
        return "unknown";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u",
                  (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
                  (unsigned)st.wHour, (unsigned)st.wMinute);
    return buf;
}

// "20261126_183000" in local time.
std::wstring BackupSuffix()
{
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t buf[32];
    swprintf_s(buf, L"%04u%02u%02u_%02u%02u%02u",
                  (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
                  (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond);
    return buf;
}

}   // namespace

bool TryAutoUpdate(const std::wstring& paDir, uint32_t peTimestamp)
{
    const std::wstring ue4ssDir = paDir + L"\\..\\ue4ss";
    const std::wstring logPath  = ue4ssDir + L"\\UE4SS.log";
    std::wstring       dumpPath = ue4ssDir + L"\\UE4SS_ObjectDump.txt";
    if (!FileExists(dumpPath)) dumpPath = ue4ssDir + L"\\ObjectDump.txt";
    const std::wstring iniPath  = paDir + L"\\offsets.ini";

    if (!FileExists(logPath) || !FileExists(dumpPath)) {
        LOG_WARN("Automatic offsets update skipped: UE4SS.log and UE4SS_ObjectDump.txt "
                 "must both be in %ls", ue4ssDir.c_str());
        return false;
    }

    // ── UE4SS.log: the three RVAs ───────────────────────────────────────────
    // The log's own "MainExe @" address is used to turn each scanned address into an RVA,
    // so the log does not have to come from this run. It must come from the same game build
    // as the running exe; getting that right is up to whoever runs the server.
    LogData log;
    {
        std::ifstream f(std::filesystem::path(logPath), std::ios::binary);
        if (!f) { LOG_WARN("Automatic offsets update skipped: cannot open %ls", logPath.c_str()); return false; }
        log = ParseLog(f);
    }
    if (!log.haveBase || !log.guobjects || !log.fnameToString || !log.processEvent) {
        LOG_WARN("Automatic offsets update skipped: UE4SS.log does not contain the image base "
                 "and all three scanned addresses (GUObjectArray, FName::ToString, ProcessEvent).");
        return false;
    }

    // ── UE4SS_ObjectDump.txt: class member offsets ──────────────────────────
    DumpValues dump;
    {
        std::ifstream f(std::filesystem::path(dumpPath), std::ios::binary);
        if (!f) { LOG_WARN("Automatic offsets update skipped: cannot open %ls", dumpPath.c_str()); return false; }
        dump = ParseDump(f);
    }
    if (dump.empty()) {
        LOG_WARN("Automatic offsets update skipped: no class member offsets found in %ls",
                 dumpPath.c_str());
        return false;
    }

    Plan plan = BuildPlan(log, dump, peTimestamp);
    int rvaCount = 0;
    for (const Entry& e : plan.entries) if (e.section == "rva") ++rvaCount;
    if (rvaCount != 3) {
        for (const std::string& w : plan.warnings) LOG_WARN("Automatic offsets update: %s", w.c_str());
        LOG_WARN("Automatic offsets update skipped: GObjects, FNameToString and ProcessEvent "
                 "must all be resolved.");
        return false;
    }
    for (const std::string& w : plan.warnings) LOG_WARN("Automatic offsets update: %s", w.c_str());

    // ── Rewrite offsets.ini ─────────────────────────────────────────────────
    std::string iniText;
    if (!ReadWholeFile(iniPath, iniText)) {
        LOG_WARN("Automatic offsets update skipped: cannot read %ls", iniPath.c_str());
        return false;
    }
    ApplyResult res = ApplyToIni(iniText, plan.entries);
    for (const std::string& m : res.missing)
        LOG_WARN("Automatic offsets update: %s is not in offsets.ini, so the built-in default is "
                 "still used for it.", m.c_str());

    const std::wstring backup = iniPath + L".bak_" + BackupSuffix();
    if (!CopyFileW(iniPath.c_str(), backup.c_str(), TRUE)) {
        LOG_ERR("Automatic offsets update skipped: could not save a backup to %ls (error %lu).",
                backup.c_str(), (unsigned long)GetLastError());
        return false;
    }

    const std::wstring tmpPath = iniPath + L".tmp";
    {
        std::ofstream o(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
        o.write(res.text.data(), (std::streamsize)res.text.size());
        o.flush();
        if (!o) {
            LOG_ERR("Automatic offsets update failed: could not write %ls", tmpPath.c_str());
            DeleteFileW(tmpPath.c_str());
            return false;
        }
    }
    if (!MoveFileExW(tmpPath.c_str(), iniPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        LOG_ERR("Automatic offsets update failed: could not replace %ls (error %lu). "
                "The original is unchanged.", iniPath.c_str(), (unsigned long)GetLastError());
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    LOG_BASIC("Automatic offsets update: offsets.ini rewritten from UE4SS.log and %ls "
              "(%u value(s) changed). Backup: %ls",
              dumpPath.c_str(), (unsigned)res.changes.size(), backup.c_str());
    for (const std::string& c : res.changes) LOG_BASIC("  %s", c.c_str());
    LOG_BASIC("The RVAs came from the log last written %s and the class member offsets from "
              "the object dump last written %s. Both must have been generated on this game build.",
              LastWriteText(logPath).c_str(), LastWriteText(dumpPath).c_str());
    LOG_BASIC("[UNetConnection] RemoteAddr was not changed: it is not in the dump.");
    return true;
}

}   // namespace offsetupdate
}   // namespace ETUM
