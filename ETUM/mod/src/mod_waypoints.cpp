// ============================================================
// PURPOSE: mod_waypoints.h implementation.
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
#include <cmath>
#include <chrono>

#include "mod_waypoints.h"
#include "mod_companion_config.h"
#include "mod_companion_json.h"
#include "mod_logger.h"

namespace ETUM::companion {

WaypointStore g_waypoints;

namespace {

// Same "8-bit-safe, SteamID64s are always plain ASCII" narrowing the other
// small registries use (mod_party.cpp, mod_companion_bans.cpp).
std::string WideToNarrow(const std::wstring& ws)
{
    std::string out;
    out.reserve(ws.size());
    for (wchar_t c : ws) out.push_back((char)(c & 0x7F));
    return out;
}

std::wstring NarrowToWide(const std::string& s)
{
    return std::wstring(s.begin(), s.end());
}

long long NowMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

} // anonymous namespace

// Mirrors dino_folders::PlayerRoot's layout rather than calling it —
// dino_folders doesn't export PlayerRoot, and duplicating one string join
// is cheaper than widening that header's API for a single caller.
std::wstring WaypointStore::pathFor(const std::wstring& steamId64)
{
    return g_companionCfg.playersDir + L"\\" + steamId64 + L"\\waypoints.ndjson";
}

void WaypointStore::loadPlayer(const std::wstring& steamId64)
{
    // Caller holds m_mtx.
    if (m_loaded[steamId64]) return;
    m_loaded[steamId64] = true;
    m_nextId[steamId64] = 1;

    std::ifstream f(pathFor(steamId64), std::ios::binary);
    if (!f.is_open()) return; // no file yet is the normal empty state

    auto& list = m_byPlayer[steamId64];
    std::string line;
    size_t skipped = 0, duplicates = 0;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        json::FlatObject obj;
        if (!json::ParseFlatObject(line, obj)) { ++skipped; continue; }

        Waypoint wp;
        wp.id          = (uint64_t)json::GetNumber(obj, "id", 0.0);
        wp.label       = NarrowToWide(json::GetString(obj, "label"));
        wp.worldX      = json::GetNumber(obj, "worldX", 0.0);
        wp.worldY      = json::GetNumber(obj, "worldY", 0.0);
        wp.createdAtMs = (long long)json::GetNumber(obj, "createdAtMs", 0.0);
        // Absent in files written before sharing existed, and defaulting
        // to private is the correct migration: a waypoint saved when
        // everything was implicitly party-visible must not silently stay
        // visible under a model where sharing is opt-in.
        wp.shared      = json::GetBool(obj, "shared", false);

        if (wp.id == 0 || wp.label.empty()) { ++skipped; continue; }
        if (!std::isfinite(wp.worldX) || !std::isfinite(wp.worldY)) { ++skipped; continue; }

        // Drop records that duplicate one
        // already loaded. Earlier builds could genuinely persist two
        // identical waypoints, and those files are still on disk — so
        // however the live double-add is happening, a player who hit it
        // once would keep seeing the pair on every future login no matter
        // what is fixed upstream. Cleaning at load makes that self-heal.
        //
        // Matched on label plus position, NOT id: two records with
        // different ids and identical everything else is exactly the shape
        // the bug produces.
        bool dup = false;
        for (const auto& seen : list) {
            if (seen.label != wp.label) continue;
            if (std::fabs(seen.worldX - wp.worldX) > 1.0) continue;
            if (std::fabs(seen.worldY - wp.worldY) > 1.0) continue;
            dup = true;
            break;
        }
        if (dup) { ++duplicates; continue; }

        list.push_back(wp);
        if (wp.id >= m_nextId[steamId64]) m_nextId[steamId64] = wp.id + 1;
    }

    // A bad line costs one waypoint, not the file — records are
    // independent, unlike PartyCodeStore's single JSON object.
    LOG_DIAG("[Waypoints] Loaded %zu waypoint(s) for %ls (%zu unparseable line(s) skipped, "
        "%zu duplicate(s) dropped)",
        list.size(), steamId64.c_str(), skipped, duplicates);

    // Rewrite immediately so the cleanup is permanent rather than redone on
    // every login, and so the file on disk matches what the player sees.
    if (duplicates > 0) {
        LOG_WARN("[Waypoints] Removed %zu duplicate waypoint(s) from %ls's stored file. "
            "These were persisted by an earlier build; the file has been rewritten.",
            duplicates, steamId64.c_str());
        persistPlayer(steamId64);
    }
}

bool WaypointStore::persistPlayer(const std::wstring& steamId64)
{
    // Caller holds m_mtx.
    std::wstring path = pathFor(steamId64);

    // The player folder normally exists already (live_dino.json and
    // dino_snapshots live there), but a player who has never had a dino
    // captured may not have one yet. CreateDirectoryW on an existing path
    // is a cheap no-op.
    std::wstring dir = g_companionCfg.playersDir + L"\\" + steamId64;
    CreateDirectoryW(g_companionCfg.playersDir.c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);

    std::wstring tmpPath = path + L".tmp";
    {
        std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        auto it = m_byPlayer.find(steamId64);
        if (it != m_byPlayer.end()) {
            for (const auto& wp : it->second) {
                f << "{\"id\":" << wp.id
                  << ",\"label\":\"" << json::JsonEscape(WideToNarrow(wp.label)) << "\""
                  << ",\"worldX\":" << wp.worldX
                  << ",\"worldY\":" << wp.worldY
                  << ",\"createdAtMs\":" << wp.createdAtMs
                  << ",\"shared\":" << (wp.shared ? "true" : "false")
                  << "}\n";
            }
        }
    }
    // Atomic replace — same convention as PartyCodeStore::persist.
    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        LOG_WARN("[Waypoints] MoveFileExW failed replacing %ls (err=%lu)", path.c_str(), GetLastError());
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

uint64_t WaypointStore::Add(const std::wstring& steamId64, const std::wstring& label,
                            double worldX, double worldY, bool shared, size_t maxPerPlayer,
                            bool* outWasDuplicate)
{
    if (outWasDuplicate) *outWasDuplicate = false;
    if (steamId64.empty() || label.empty()) return 0;
    if (!std::isfinite(worldX) || !std::isfinite(worldY)) return 0;

    std::lock_guard<std::mutex> lock(m_mtx);
    loadPlayer(steamId64);

    auto& list = m_byPlayer[steamId64];

    // Collapse an add that is effectively a
    // repeat of one just made: same label, same spot, within a few
    // seconds. Two waypoints identical to that precision are not something
    // a player can meaningfully want — the coordinates come from a single
    // mouse position, so a genuine second placement differs by at least a
    // pixel, which is over a hundred world units at any usable zoom.
    //
    // This is deliberately a server-side backstop rather than another
    // client-side guard. Duplicates survived both a refresh gate and a
    // client re-entrancy guard, which means the cause is still not
    // understood; enforcing it at the only place that actually creates
    // records makes the outcome correct regardless of which layer is
    // misbehaving. The caller logs when it fires, so the underlying cause
    // stays visible rather than being papered over.
    constexpr long long kDuplicateWindowMs = 3000;
    constexpr double    kSamePlaceEpsilon  = 1.0; // world units
    const long long nowMs = NowMs();
    for (const auto& wp : list) {
        if (wp.label != label) continue;
        if (nowMs - wp.createdAtMs > kDuplicateWindowMs) continue;
        if (std::fabs(wp.worldX - worldX) > kSamePlaceEpsilon) continue;
        if (std::fabs(wp.worldY - worldY) > kSamePlaceEpsilon) continue;
        // Returns the EXISTING id and reports success: from the player's
        // point of view the waypoint they asked for is there, which is
        // true, and an error would be both confusing and wrong.
        if (outWasDuplicate) *outWasDuplicate = true;
        return wp.id;
    }

    if (maxPerPlayer > 0 && list.size() >= maxPerPlayer) return 0;

    Waypoint wp;
    wp.id          = m_nextId[steamId64]++;
    wp.label       = label;
    wp.worldX      = worldX;
    wp.worldY      = worldY;
    wp.createdAtMs = nowMs;
    wp.shared      = shared;
    list.push_back(wp);

    persistPlayer(steamId64);
    return wp.id;
}

bool WaypointStore::SetShared(const std::wstring& steamId64, uint64_t id, bool shared)
{
    if (steamId64.empty() || id == 0) return false;
    std::lock_guard<std::mutex> lock(m_mtx);
    loadPlayer(steamId64);

    auto it = m_byPlayer.find(steamId64);
    if (it == m_byPlayer.end()) return false;

    for (auto& wp : it->second) {
        if (wp.id != id) continue;
        if (wp.shared == shared) return true; // already in that state — no rewrite
        wp.shared = shared;
        persistPlayer(steamId64);
        return true;
    }
    return false;
}

bool WaypointStore::Delete(const std::wstring& steamId64, uint64_t id)
{
    if (steamId64.empty() || id == 0) return false;
    std::lock_guard<std::mutex> lock(m_mtx);
    loadPlayer(steamId64);

    auto it = m_byPlayer.find(steamId64);
    if (it == m_byPlayer.end()) return false;

    auto& list = it->second;
    auto found = std::find_if(list.begin(), list.end(),
        [id](const Waypoint& w) { return w.id == id; });
    if (found == list.end()) return false;

    list.erase(found);
    persistPlayer(steamId64);
    return true;
}

std::vector<Waypoint> WaypointStore::GetForPlayer(const std::wstring& steamId64) const
{
    std::lock_guard<std::mutex> lock(m_mtx);
    // loadPlayer populates the caches, so the const_cast is confined to
    // this one call rather than making every cache member mutable.
    const_cast<WaypointStore*>(this)->loadPlayer(steamId64);
    auto it = m_byPlayer.find(steamId64);
    return it != m_byPlayer.end() ? it->second : std::vector<Waypoint>();
}

void WaypointStore::ClearPlayer(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lock(m_mtx);
    loadPlayer(steamId64);
    if (m_byPlayer.erase(steamId64) > 0) persistPlayer(steamId64);
}

} // namespace ETUM::companion
