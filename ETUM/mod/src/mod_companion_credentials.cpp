// ============================================================
// PURPOSE: CompanionCredentialStore + shared suspicious-activity log helper
//          implementation. See mod_companion_credentials.h.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fstream>
#include <sstream>
#include <vector>

#include "mod_companion_credentials.h"
#include "mod_companion_json.h"
#include "mod_presence.h"
#include "mod_player_store.h"
#include "mod_memory.h"
#include "mod_logger.h"

namespace ETUM::companion {

    CompanionCredentialStore g_companionCredentials;

    static std::string WideToUtf8Narrow(const std::wstring& ws)
    {
        std::string out; out.reserve(ws.size());
        for (wchar_t c : ws) out.push_back((char)(c & 0x7F));
        return out;
    }
    static std::wstring Utf8ToWide(const std::string& s)
    {
        std::wstring out; out.reserve(s.size());
        for (char c : s) out.push_back((wchar_t)(unsigned char)c);
        return out;
    }
    static std::string UtcNowIso()
    {
        SYSTEMTIME st; GetSystemTime(&st);
        char buf[32];
        snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return buf;
    }
    static bool IsLoopbackIp(const std::string& ip)
    {
        return ip == "127.0.0.1" || ip == "::1" || ip.rfind("127.", 0) == 0;
    }

    static std::string ReadFileUtf8Raw(const std::wstring& path)
    {
        HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) return {};
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 8 * 1024 * 1024) {
            CloseHandle(hFile);
            return {};
        }
        std::string buf((size_t)sz.QuadPart, '\0');
        DWORD read = 0;
        BOOL ok = ReadFile(hFile, buf.data(), (DWORD)sz.QuadPart, &read, nullptr);
        CloseHandle(hFile);
        if (!ok) return {};
        buf.resize(read);
        return buf;
    }

    // ── Init ──────────────────────────────────────────────────────────────────

    void CompanionCredentialStore::Init(const std::wstring& playersDir, bool voipEnabled)
    {
        std::unique_lock<std::shared_mutex> lk(m_mtx);
        m_playersDir = playersDir;
        m_voipEnabled = voipEnabled;
        m_cache.clear();
        LOG_DIAG("CompanionCredentialStore: initialized (read-through over player_data.json), "
            "playersDir=%ls voipEnabled=%d", playersDir.c_str(), (int)voipEnabled);
    }

    // ── Disk read-through ─────────────────────────────────────────────────────
    // player_data.json is a single flat JSON object (see mod_player_store.cpp) —
    // the same hand-rolled flat parser used for the companion NDJSON protocol
    // parses it fine.

    std::optional<CompanionCredentialRecord> CompanionCredentialStore::ReadFromDisk(const std::wstring& steamId64) const
    {
        std::wstring path = m_playersDir + L"\\" + steamId64 + L"\\player_data.json";
        std::string content = ReadFileUtf8Raw(path);
        if (content.empty()) return std::nullopt;

        json::FlatObject obj;
        if (!json::ParseFlatObject(content, obj)) return std::nullopt;

        CompanionCredentialRecord rec;
        rec.steamId64 = steamId64;
        rec.mumbleHash = json::GetString(obj, "mumbleHash");
        rec.machineHash = json::GetString(obj, "machineHash");
        rec.hashSource = HashSourceFromName(json::GetString(obj, "hashSource", "machine"));
        rec.lastKnownIp = json::GetString(obj, "lastKnownIp");
        rec.adminLink = json::GetBool(obj, "adminLink", false);
        rec.everSeen = true; // the file existing at all means we've connected at least once
        return rec;
    }

    // Unconditionally re-reads and overwrites the cache
    // entry — the normal Find() cache-hit path is exactly what makes a
    // manual player_data.json edit invisible to an already-running server
    // process. Used by VerifyAuth only; every other caller keeps using
    // Find()'s cache-first behavior, since they're not the security check
    // an admin would be trying to fix by hand-editing the file.
    std::optional<CompanionCredentialRecord> CompanionCredentialStore::RefreshFromDisk(const std::wstring& steamId64)
    {
        auto onDisk = ReadFromDisk(steamId64);
        if (!onDisk.has_value()) return std::nullopt;

        if (onDisk->mumbleHash.empty()) {
            std::string recovered = ScanSessionsForLastMumbleHash(steamId64);
            if (!recovered.empty()) onDisk->mumbleHash = recovered;
        }
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = *onDisk;
        return onDisk;
    }

    // [New] Fallback for a player whose player_data.json predates the
    // credential fields (or a fresh companion-only contact before any
    // companion write has happened) — scan sessions.ndjson for the most recent
    // "mumble_link" event and recover its certHash as a starting mumbleHash.
    // Read-only, best-effort; malformed/missing file -> empty string.
    std::string CompanionCredentialStore::ScanSessionsForLastMumbleHash(const std::wstring& steamId64) const
    {
        std::wstring path = m_playersDir + L"\\" + steamId64 + L"\\sessions.ndjson";
        std::ifstream f(path);
        if (!f.is_open()) return {};

        std::string lastHash;
        std::string line;
        while (std::getline(f, line)) {
            if (line.find("\"event\":\"mumble_link\"") == std::string::npos) continue;
            json::FlatObject obj;
            if (!json::ParseFlatObject(line, obj)) continue;
            std::string h = json::GetString(obj, "certHash");
            if (!h.empty()) lastHash = h; // keep scanning — last one wins (most recent)
        }
        return lastHash;
    }

    void CompanionCredentialStore::WriteThrough(const CompanionCredentialRecord& rec) const
    {
        ETUM::g_playerStore.onCompanionCredentialUpdate(
            rec.steamId64, rec.mumbleHash, rec.machineHash,
            HashSourceName(rec.hashSource), rec.lastKnownIp);
    }

    std::optional<CompanionCredentialRecord> CompanionCredentialStore::Find(const std::wstring& steamId64)
    {
        {
            std::shared_lock<std::shared_mutex> rl(m_mtx);
            auto it = m_cache.find(steamId64);
            if (it != m_cache.end()) return it->second;
        }

        auto onDisk = ReadFromDisk(steamId64);
        if (onDisk.has_value()) {
            if (onDisk->mumbleHash.empty()) {
                std::string recovered = ScanSessionsForLastMumbleHash(steamId64);
                if (!recovered.empty()) onDisk->mumbleHash = recovered;
            }
            std::unique_lock<std::shared_mutex> wl(m_mtx);
            m_cache[steamId64] = *onDisk;
            return onDisk;
        }
        return std::nullopt;
    }

    bool CompanionCredentialStore::EnsureRecord(const std::wstring& steamId64)
    {
        if (Find(steamId64).has_value()) return false;

        CompanionCredentialRecord rec;
        rec.steamId64 = steamId64;
        rec.hashSource = HashSource::Machine;
        {
            std::unique_lock<std::shared_mutex> wl(m_mtx);
            m_cache[steamId64] = rec;
        }
        WriteThrough(rec);
        return true;
    }

    void CompanionCredentialStore::RecordSeen(const std::wstring& steamId64, const std::string& observedIp,
        const std::string& presentedMumbleHash, const std::string& presentedMachineHash)
    {
        CompanionCredentialRecord rec;
        {
            std::unique_lock<std::shared_mutex> lk(m_mtx);
            auto& r = m_cache[steamId64];
            r.steamId64 = steamId64;
            if (!presentedMumbleHash.empty())  r.mumbleHash = presentedMumbleHash;
            if (!presentedMachineHash.empty()) r.machineHash = presentedMachineHash;
            if (mem::isPlausibleIpString(observedIp)) r.lastKnownIp = observedIp;
            r.everSeen = true;
            rec = r;
        }
        WriteThrough(rec);
    }

    // ── SyncFromPresence — server decides hashSource, not the app ──────────────
    void CompanionCredentialStore::SyncFromPresence(const std::wstring& steamId64)
    {
        HashSource newSource = HashSource::Machine;
        std::string mumbleHash;

        if (m_voipEnabled) {
            auto presenceRec = ETUM::g_presence.findBySteamId(steamId64);
            if (presenceRec.has_value() && presenceRec->isLinked && !presenceRec->activeMumbleHash.empty()) {
                newSource = HashSource::Mumble;
                mumbleHash = presenceRec->activeMumbleHash;
            }
            else {
                // Not currently linked live — if we already have a stored/recovered
                // mumble hash (from a prior session or sessions.ndjson), keep
                // expecting Mumble rather than dropping back to Machine on every
                // brief disconnect; only a server with VOIP fully disabled forces
                // Machine unconditionally (see the else branch below).
                auto cached = Find(steamId64);
                if (cached.has_value() && !cached->mumbleHash.empty()) {
                    newSource = HashSource::Mumble;
                    mumbleHash = cached->mumbleHash;
                }
            }
        }
        // else: m_voipEnabled == false -> newSource stays Machine unconditionally,
        // regardless of any Mumble link state — this is the server-operator
        // decision point requested: VOIP disabled means machine-hash-only, full stop.

        CompanionCredentialRecord rec;
        {
            std::unique_lock<std::shared_mutex> lk(m_mtx);
            auto& r = m_cache[steamId64];
            r.steamId64 = steamId64;
            r.hashSource = newSource;
            if (!mumbleHash.empty()) r.mumbleHash = mumbleHash;
            rec = r;
        }
        WriteThrough(rec);
    }

    void CompanionCredentialStore::BootstrapFromIpLink(const std::wstring& steamId64,
        const std::string& observedIp, const std::string& presentedMachineHash)
    {
        bool isNew = !Find(steamId64).has_value();
        if (isNew) {
            CompanionCredentialRecord rec;
            rec.steamId64 = steamId64;
            rec.machineHash = presentedMachineHash;
            rec.hashSource = HashSource::Machine;
            if (mem::isPlausibleIpString(observedIp)) rec.lastKnownIp = observedIp;
            rec.everSeen = true;
            {
                std::unique_lock<std::shared_mutex> lk(m_mtx);
                m_cache[steamId64] = rec;
            }
            WriteThrough(rec);
            LOG_BASIC("Companion credential bootstrapped for %ls via IP-link (ip=%s)",
                steamId64.c_str(), observedIp.c_str());
        }
        else if (mem::isPlausibleIpString(observedIp)) {
            CompanionCredentialRecord rec;
            {
                std::unique_lock<std::shared_mutex> lk(m_mtx);
                auto& r = m_cache[steamId64];
                r.lastKnownIp = observedIp;
                rec = r;
            }
            WriteThrough(rec);
        }

        SyncFromPresence(steamId64); // decides hashSource server-side, persists
    }

    // ── VerifyAuth — combined hash + IP check, server-decided source ───────────
    bool CompanionCredentialStore::VerifyAuth(const std::wstring& steamId64,
        const std::string& presentedMumbleHash, const std::string& presentedMachineHash,
        const std::string& observedIp, bool ipMatchEnabled, bool allowLoopbackAlways,
        AuthFailReason& outReason)
    {
        outReason = AuthFailReason::None;

        // Force a fresh disk read before deciding
        // anything — see RefreshFromDisk's own comment and this method's
        // header doc. Falls through to Find()'s cache/synthetic behavior
        // if there's genuinely no file on disk yet (a brand new record
        // that's never been written through).
        auto recOpt = RefreshFromDisk(steamId64);
        if (!recOpt.has_value()) recOpt = Find(steamId64);
        if (!recOpt.has_value()) {
            outReason = AuthFailReason::UnknownSteamId;
            return false;
        }
        const auto& rec = *recOpt;

        // A full bypass of the hash
        // check, not an additional way to pass it — see the field's own
        // comment (mod_companion_credentials.h) for why this exists and
        // why it deliberately does NOT relax the IP check the same way.
        // ipMatchEnabled/allowLoopbackAlways are still honored the normal
        // way for the loopback exemption, but IP match itself is NOT
        // optional here even when ipMatchEnabled is off server-wide —
        // adminLink trades the hash check for a MANDATORY IP check, it
        // doesn't trade it for nothing.
        if (rec.adminLink) {
            bool loopbackExempt = allowLoopbackAlways && IsLoopbackIp(observedIp);
            if (loopbackExempt) return true;
            if (rec.lastKnownIp.empty() || rec.lastKnownIp != observedIp) {
                outReason = AuthFailReason::IpMismatch;
                return false;
            }
            return true;
        }

        // hashSource is ALWAYS forced to Machine when voip is disabled server-wide,
        // regardless of whatever was last persisted (covers the operator flipping
        // voip_enabled off after mumble hashes were already on file).
        HashSource effectiveSource = m_voipEnabled ? rec.hashSource : HashSource::Machine;

        bool hashOk = false;
        if (effectiveSource == HashSource::Mumble) {
            hashOk = !rec.mumbleHash.empty() && !presentedMumbleHash.empty()
                && rec.mumbleHash == presentedMumbleHash;
        }
        else {
            hashOk = !rec.machineHash.empty() && !presentedMachineHash.empty()
                && rec.machineHash == presentedMachineHash;
        }
        if (!hashOk) {
            outReason = AuthFailReason::HashMismatch;
            return false;
        }

        if (ipMatchEnabled) {
            bool loopbackExempt = allowLoopbackAlways && IsLoopbackIp(observedIp);
            if (!loopbackExempt && !rec.lastKnownIp.empty() && rec.lastKnownIp != observedIp) {
                outReason = AuthFailReason::IpMismatch;
                return false;
            }
        }

        return true;
    }

    void CompanionCredentialStore::MarkUnresolvedMismatch(const std::wstring& steamId64)
    {
        std::unique_lock<std::shared_mutex> lk(m_mtx);
        m_unresolvedMismatch.insert(steamId64);
    }
    bool CompanionCredentialStore::HasUnresolvedMismatch(const std::wstring& steamId64) const
    {
        std::shared_lock<std::shared_mutex> lk(m_mtx);
        return m_unresolvedMismatch.count(steamId64) != 0;
    }

    static bool LineMentionsAuthFailFor(const std::string& line,
        const std::string& steamIdNarrow, const std::string& ip)
    {
        bool isAuthFailShaped = (line.find("AUTH_FAIL") != std::string::npos)
            || (line.find("Attempted login as unknown SteamID") != std::string::npos);
        if (!isAuthFailShaped) return false;
        if (line.find(steamIdNarrow) == std::string::npos) return false;
        if (line.find(ip) == std::string::npos) return false;
        return true;
    }

    static void ClearResolvedAuthFailEntries(const std::wstring& sharedLogPath,
        const std::string& steamIdNarrow, const std::string& ip)
    {
        HANDLE hFile = CreateFileW(sharedLogPath.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) return; // no log yet — nothing to clear

        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 16 * 1024 * 1024) {
            CloseHandle(hFile);
            return;
        }
        std::string buf((size_t)sz.QuadPart, '\0');
        DWORD readBytes = 0;
        BOOL ok = ReadFile(hFile, buf.data(), (DWORD)sz.QuadPart, &readBytes, nullptr);
        CloseHandle(hFile);
        if (!ok) return;
        buf.resize(readBytes);

        std::vector<std::string> keptLines;
        bool anyRemoved = false;
        size_t lineStart = 0;
        while (lineStart <= buf.size()) {
            size_t nl = buf.find('\n', lineStart);
            std::string rawLine = (nl == std::string::npos)
                ? buf.substr(lineStart)
                : buf.substr(lineStart, nl - lineStart);
            if (!rawLine.empty()) {
                std::string line = rawLine;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) {
                    if (LineMentionsAuthFailFor(line, steamIdNarrow, ip))
                        anyRemoved = true;
                    else
                        keptLines.push_back(line);
                }
            }
            if (nl == std::string::npos) break;
            lineStart = nl + 1;
        }

        if (!anyRemoved) return; // nothing matched — leave file untouched

        std::string rebuilt;
        rebuilt.reserve(buf.size());
        for (auto& l : keptLines) { rebuilt += l; rebuilt += "\r\n"; }

        // Atomic replace — same temp-file + MoveFileExW discipline used
        // elsewhere in this project (mod_ini_reader.cpp's writeFileAtomic,
        // mod_player_store.cpp's overwriteFile).
        std::wstring tmp = sharedLogPath + L".tmp";
        HANDLE hTmp = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (hTmp == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        BOOL wok = WriteFile(hTmp, rebuilt.c_str(), (DWORD)rebuilt.size(), &written, nullptr);
        CloseHandle(hTmp);
        if (!wok || written != (DWORD)rebuilt.size()) { DeleteFileW(tmp.c_str()); return; }

        MoveFileExW(tmp.c_str(), sharedLogPath.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }

    bool CompanionCredentialStore::ResolveIfPending(const std::wstring& steamId64, const std::string& newIp,
        const std::wstring& sharedLogPath)
    {
        bool wasPending = false;
        {
            std::unique_lock<std::shared_mutex> lk(m_mtx);
            auto it = m_unresolvedMismatch.find(steamId64);
            if (it == m_unresolvedMismatch.end()) return false;
            m_unresolvedMismatch.erase(it);
            wasPending = true;

            auto& r = m_cache[steamId64];
            if (mem::isPlausibleIpString(newIp)) r.lastKnownIp = newIp;
        }
        if (wasPending) {
            // [Behavior change] Previously appended a permanent "RESOLVED"
            // marker line (append-only design). Now actively clears the
            // original AUTH_FAIL/unknown-SteamID entries for this steamId+ip
            // pair from the shared log — a confirmed hash+ip re-verification
            // means the mismatch is fully resolved, so nothing about it needs
            // to persist for admin review any more. VALIDATION_FAIL
            // entries are a separate subsystem and are never touched by this.
            ClearResolvedAuthFailEntries(sharedLogPath, WideToUtf8Narrow(steamId64), newIp);

            CompanionCredentialRecord rec;
            {
                std::shared_lock<std::shared_mutex> rl(m_mtx);
                rec = m_cache[steamId64];
            }
            WriteThrough(rec);
        }
        return wasPending;
    }


    // ── Shared log helper (unchanged) ───────────────────────────────────────────
    void AppendSharedSuspiciousLog(const std::wstring& sharedLogPath, const std::string& line)
    {
        HANDLE hFile = CreateFileW(sharedLogPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            LOG_ERR("AppendSharedSuspiciousLog: could not open %ls (err=%lu)",
                sharedLogPath.c_str(), GetLastError());
            return;
        }
        std::string data = line + "\r\n";
        DWORD written = 0;
        WriteFile(hFile, data.c_str(), (DWORD)data.size(), &written, nullptr);
        CloseHandle(hFile);
    }

    // ── [New] per-player, per-IP report path ────────────────────────────────────
    std::wstring PersonalSuspiciousLogPath(const std::wstring& reportsDir,
        const std::string& ip,
        const std::wstring& steamId64)
    {
        std::wstring wIp(ip.begin(), ip.end()); // IPs are ASCII; safe narrow->wide
        // Sanitize ':' (IPv6) out of the folder name — Windows can't have ':' in
        // a path component. Replace with '_'.
        for (auto& c : wIp) if (c == L':') c = L'_';
        if (wIp.empty()) wIp = L"unknown_ip";
        return reportsDir + L"\\" + wIp + L"\\" + steamId64 + L"_suspicious_activity.log";
    }

} // namespace ETUM::companion