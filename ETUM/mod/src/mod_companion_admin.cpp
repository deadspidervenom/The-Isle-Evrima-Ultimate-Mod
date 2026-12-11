// ============================================================
// PURPOSE: AdminRegistry (Game.ini AdminsSteamIDs parser) and
//          AdminStatusCache implementation. See mod_companion_admin.h.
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
#include <algorithm>
#include <cctype>

#include "mod_companion_admin.h"
#include "mod_logger.h"
#include "mod_memory.h"

namespace ETUM::companion {

AdminRegistry     g_companionAdmins;
AdminStatusCache  g_companionAdminStatus;

// ── Local helpers ─────────────────────────────────────────────────────────

static std::string TrimAscii(const std::string& s)
{
    auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static bool IsSectionHeader(const std::string& trimmed, std::string& outSectionLower)
{
    if (trimmed.size() < 2 || trimmed.front() != '[' || trimmed.back() != ']') return false;
    outSectionLower = trimmed.substr(1, trimmed.size() - 2);
    std::transform(outSectionLower.begin(), outSectionLower.end(), outSectionLower.begin(),
        [](unsigned char c) { return (char)std::tolower(c); });
    return true;
}

// Splits a comma-separated fallback line into individual SteamID tokens.
static void SplitCommaList(const std::string& value, std::unordered_set<std::wstring>& out)
{
    std::stringstream ss(value);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        tok = TrimAscii(tok);
        if (tok.empty()) continue;
        std::wstring w(tok.begin(), tok.end());
        if (mem::isValidSteamId(w))
            out.insert(w);
        else
            LOG_WARN("AdminRegistry: skipping non-SteamID-shaped token '%s' in "
                "AdminsSteamIDs comma list", tok.c_str());
    }
}

// ── AdminRegistry ─────────────────────────────────────────────────────────

bool AdminRegistry::Reload(const std::wstring& gameIniFullPath)
{
    // Target section, matched case-insensitively (Game.ini's own casing has
    // varied historically across engine versions/community configs).
    static const std::string kTargetSection = "/script/theisle.tigamestatebase";
    static const std::string kTargetKey     = "adminssteamids";

    std::ifstream f;
    // Game.ini is a plain narrow-text file on disk; open via wide path for
    // correctness on non-ASCII server install paths.
    f.open(gameIniFullPath, std::ios::in);
    if (!f.is_open()) {
        LOG_WARN("AdminRegistry: could not open Game.ini at %ls — admin list "
            "unchanged (previous %zu entries retained)", gameIniFullPath.c_str(), Count());
        return false;
    }

    std::unordered_set<std::wstring> parsed;
    std::string line;
    std::string currentSectionLower;
    bool inTargetSection = false;

    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string trimmed = TrimAscii(line);
        if (trimmed.empty() || trimmed[0] == ';') continue;

        std::string sectionLower;
        if (IsSectionHeader(trimmed, sectionLower)) {
            currentSectionLower = sectionLower;
            inTargetSection = (currentSectionLower == kTargetSection);
            continue;
        }
        if (!inTargetSection) continue;

        auto eq = trimmed.find('=');
        if (eq == std::string::npos) continue;
        std::string key = TrimAscii(trimmed.substr(0, eq));
        std::transform(key.begin(), key.end(), key.begin(),
            [](unsigned char c) { return (char)std::tolower(c); });
        if (key != kTargetKey) continue;

        std::string value = TrimAscii(trimmed.substr(eq + 1));
        if (value.empty()) continue;

        if (value.find(',') != std::string::npos) {
            // Defensive shorthand form in the header.
            SplitCommaList(value, parsed);
        }
        else {
            std::wstring w(value.begin(), value.end());
            if (mem::isValidSteamId(w))
                parsed.insert(w);
            else
                LOG_WARN("AdminRegistry: skipping non-SteamID-shaped AdminsSteamIDs "
                    "value '%s' in Game.ini", value.c_str());
        }
    }

    {
        std::unique_lock<std::shared_mutex> lk(m_mtx);
        m_adminIds = std::move(parsed);
        m_lastLoadedPath = gameIniFullPath;
        m_lastReloadMs = GetTickCount64();
    }

    LOG_DIAG("AdminRegistry: reloaded %zu admin SteamID(s) from %ls", Count(), gameIniFullPath.c_str());
    return true;
}

bool AdminRegistry::IsAdmin(const std::wstring& steamId64) const
{
    std::shared_lock<std::shared_mutex> lk(m_mtx);
    return m_adminIds.find(steamId64) != m_adminIds.end();
}

size_t AdminRegistry::Count() const
{
    std::shared_lock<std::shared_mutex> lk(m_mtx);
    return m_adminIds.size();
}

// ── AdminStatusCache ──────────────────────────────────────────────────────

void AdminStatusCache::Set(const std::wstring& steamId64, bool isAdmin)
{
    std::unique_lock<std::shared_mutex> lk(m_mtx);
    m_status[steamId64] = isAdmin;
}

bool AdminStatusCache::Get(const std::wstring& steamId64) const
{
    std::shared_lock<std::shared_mutex> lk(m_mtx);
    auto it = m_status.find(steamId64);
    return it == m_status.end() ? false : it->second;
}

} // namespace ETUM::companion
