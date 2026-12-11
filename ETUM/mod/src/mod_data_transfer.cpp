// ============================================================
// PURPOSE: mod_data_transfer.h implementation. See that header's AI notes.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fstream>
#include <map>
#include <mutex>

#include "mod_data_transfer.h"
#include "mod_companion_bans.h"
#include "mod_json_value.h"
#include "mod_party.h"
#include "mod_companion_affiliates.h"
#include "mod_dino_skins.h"
#include "mod_dino_folders.h"
#include "mod_player_store.h"
#include "mod_logger.h"
#include "mod_config.h" // InjConfig g_cfg — paDir (report file location)

namespace ETUM { extern InjConfig g_cfg; } // [standing convention] no header-level extern

namespace ETUM::transfer {

namespace {
bool JsonSameValue(const ETUM::json::JsonValue& a, const ETUM::json::JsonValue& b)
{
    using T = ETUM::json::JsonValue::Type;
    if (a.type != b.type) return false;
    switch (a.type) {
    case T::Null:   return true;
    case T::Bool:   return a.boolVal == b.boolVal;
    case T::Number: return a.numVal == b.numVal;
    case T::String: return a.strVal == b.strVal;
    case T::Array:
        if (a.arrVal.size() != b.arrVal.size()) return false;
        for (size_t i = 0; i < a.arrVal.size(); ++i) if (!JsonSameValue(a.arrVal[i], b.arrVal[i])) return false;
        return true;
    case T::Object:
        if (a.objVal.size() != b.objVal.size()) return false;
        for (const auto& [k, v] : a.objVal) {
            auto it = b.objVal.find(k);
            if (it == b.objVal.end() || !JsonSameValue(v, it->second)) return false;
        }
        return true;
    }
    return false;
}
} // anonymous namespace

bool JsonValid(const std::string& text)
{
    ETUM::json::JsonValue v;
    return !text.empty() && ETUM::json::Parse(text, v);
}

bool JsonEquivalent(const std::string& a, const std::string& b)
{
    ETUM::json::JsonValue x, y;
    if (!ETUM::json::Parse(a, x) || !ETUM::json::Parse(b, y)) return false;
    return JsonSameValue(x, y);
}

bool ParseDirection(const std::string& s, Direction& out)
{
    if (s == "file_to_mysql") { out = Direction::FileToMysql; return true; }
    if (s == "mysql_to_file") { out = Direction::MysqlToFile; return true; }
    return false;
}

const char* DirectionName(Direction d)
{
    return d == Direction::FileToMysql ? "file_to_mysql" : "mysql_to_file";
}

namespace {

std::mutex g_transferMtx; // one transfer (or delete) at a time

struct PendingDelete {
    Direction                dir = Direction::FileToMysql;
    std::vector<std::string> keys;
};
std::map<std::string, PendingDelete> g_pending; // key = group id; guarded by g_transferMtx

std::string WideToUtf8(const std::wstring& ws)
{
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), (int)ws.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), (int)ws.size(), out.data(), n, nullptr, nullptr);
    return out;
}

// Returns the written path (UTF-8), or empty on failure.
std::string WriteDetailReport(const DataGroup& g, Direction dir, const Outcome& o)
{
    std::wstring dir_ = ETUM::g_cfg.paDir + L"\\transfer_reports";
    CreateDirectoryW(dir_.c_str(), nullptr); // already-exists is fine; paDir itself always exists

    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t stamp[32];
    swprintf_s(stamp, L"%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    std::wstring wid(g.id.begin(), g.id.end());
    std::wstring wdir(DirectionName(dir), DirectionName(dir) + strlen(DirectionName(dir)));
    std::wstring path = dir_ + L"\\" + wid + L"_" + wdir + L"_" + stamp + L".txt";

    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) {
        LOG_WARN("[Transfer] could not open detail report for writing: %ls", path.c_str());
        return {};
    }
    f << "ETUM data transfer report\n"
      << "group:     " << g.id << " (" << g.label << ")\n"
      << "direction: " << DirectionName(dir) << "\n"
      << "moved=" << o.moved << " merged=" << o.merged << " identical=" << o.identical
      << " skipped=" << o.skipped << " failed=" << o.failed << "\n\n";
    for (const auto& line : o.detail) f << line << "\n";
    return WideToUtf8(path);
}

std::vector<DataGroup> BuildGroups()
{
    std::vector<DataGroup> v;

    // ── Stage 1 groups ─────────────────────
    // Remaining stage-1 groups (affiliates, skin catalog, live dino), then
    // dino lives/snapshots/meta, then PlayerStore's datasets, are added
    // here as they are built — one push_back each, nothing else to wire.
    {
        DataGroup g;
        g.id = "bans";
        g.label = "Bans";
        g.description = "Merges: a ban is added alongside what the destination already has; only an exact "
                        "duplicate is skipped silently.";
        g.count        = [](Counts& c) { ETUM::companion::g_companionBans.TransferCount(c); };
        g.transfer     = [](Direction d, Outcome& o) { ETUM::companion::g_companionBans.Transfer(d, o); };
        g.deleteSource = [](Direction d, const std::vector<std::string>& k) {
            return ETUM::companion::g_companionBans.TransferDeleteSource(d, k); };
        v.push_back(std::move(g));
    }
    {
        DataGroup g;
        g.id = "party_codes";
        g.label = "Party codes";
        g.description = "No merge: a player with a different code on each side is skipped and reported.";
        g.count        = [](Counts& c) { ETUM::companion::g_partyCodes.TransferCount(c); };
        g.transfer     = [](Direction d, Outcome& o) { ETUM::companion::g_partyCodes.Transfer(d, o); };
        g.deleteSource = [](Direction d, const std::vector<std::string>& k) {
            return ETUM::companion::g_partyCodes.TransferDeleteSource(d, k); };
        v.push_back(std::move(g));
    }
    {
        DataGroup g;
        g.id = "affiliates";
        g.label = "Affiliates";
        g.description = "No merge: a creator that exists on both sides with different contents is skipped and reported.";
        g.count        = [](Counts& c) { ETUM::companion::g_companionAffiliates.TransferCount(c); };
        g.transfer     = [](Direction d, Outcome& o) { ETUM::companion::g_companionAffiliates.Transfer(d, o); };
        g.deleteSource = [](Direction d, const std::vector<std::string>& k) {
            return ETUM::companion::g_companionAffiliates.TransferDeleteSource(d, k); };
        v.push_back(std::move(g));
    }
    {
        DataGroup g;
        g.id = "skin_catalog";
        g.label = "Skin catalog";
        g.description = "No merge: shop, legacy and content-creator skins move tier-for-tier; a skin that differs "
                        "or sits in a different tier on the other side is skipped and reported.";
        g.count        = [](Counts& c) { ETUM::companion::g_skinPresets.TransferCount(c); };
        g.transfer     = [](Direction d, Outcome& o) { ETUM::companion::g_skinPresets.Transfer(d, o); };
        g.deleteSource = [](Direction d, const std::vector<std::string>& k) {
            return ETUM::companion::g_skinPresets.TransferDeleteSource(d, k); };
        v.push_back(std::move(g));
    }
    {
        DataGroup g;
        g.id = "live_dino";
        g.label = "Live dino";
        g.description = "No merge: one record per player; a player whose live dino differs between the two sides is skipped "
                        "and reported (this data is rewritten constantly in-game, so some differences are expected).";
        g.count        = [](Counts& c) { ETUM::dino_folders::LiveDinoTransferCount(c); };
        g.transfer     = [](Direction d, Outcome& o) { ETUM::dino_folders::LiveDinoTransfer(d, o); };
        g.deleteSource = [](Direction d, const std::vector<std::string>& k) {
            return ETUM::dino_folders::LiveDinoTransferDeleteSource(d, k); };
        v.push_back(std::move(g));
    }
    {
        DataGroup g;
        g.id = "dino_lives";
        g.label = "Dino lives, snapshots and names";
        g.description = "No merge: each dino moves whole (state, every capture, custom name/favorite). A dino on both "
                        "sides with a different state or different captures is skipped and reported.";
        g.count        = [](Counts& c) { ETUM::dino_folders::DinoLivesTransferCount(c); };
        g.transfer     = [](Direction d, Outcome& o) { ETUM::dino_folders::DinoLivesTransfer(d, o); };
        g.deleteSource = [](Direction d, const std::vector<std::string>& k) {
            return ETUM::dino_folders::DinoLivesTransferDeleteSource(d, k); };
        v.push_back(std::move(g));
    }
    for (const auto& ds : ETUM::PlayerStore::TransferDatasets()) {
        DataGroup g;
        g.id = ds.id;
        g.label = ds.label;
        g.description = ds.description;
        const std::string id = ds.id; // by value — the lambdas outlive this loop
        g.count        = [id](Counts& c) { ETUM::g_playerStore.TransferCount(id, c); };
        g.transfer     = [id](Direction d, Outcome& o) { ETUM::g_playerStore.Transfer(id, d, o); };
        g.deleteSource = [id](Direction d, const std::vector<std::string>& k) {
            return ETUM::g_playerStore.TransferDeleteSource(id, d, k); };
        v.push_back(std::move(g));
    }
    return v;
}

} // anonymous namespace

const std::vector<DataGroup>& Groups()
{
    static const std::vector<DataGroup> s_groups = BuildGroups(); // thread-safe local static init
    return s_groups;
}

const DataGroup* FindGroup(const std::string& id)
{
    for (const auto& g : Groups()) if (g.id == id) return &g;
    return nullptr;
}

static std::string g_transferRequester; // guarded by g_transferMtx (set only inside RunTransfer)
const std::string& TransferRequester() { return g_transferRequester; }

TransferResult RunTransfer(const DataGroup& g, Direction dir, const std::string& requesterSteam64)
{
    std::lock_guard<std::mutex> lock(g_transferMtx);
    g_transferRequester = requesterSteam64;
    struct ClearRequester { ~ClearRequester() { g_transferRequester.clear(); } } clearRequester;
    TransferResult res;

    g_pending.erase(g.id); // a new transfer supersedes any unanswered delete prompt for this group

    g.transfer(dir, res.outcome);
    Outcome& o = res.outcome;

    LOG_DIAG("[Transfer] group=%s dir=%s moved=%zu merged=%zu identical=%zu skipped=%zu failed=%zu fatal=%d",
        g.id.c_str(), DirectionName(dir), o.moved, o.merged, o.identical, o.skipped, o.failed, (int)o.fatal);

    if (o.fatal) return res;

    if (o.skipped + o.failed > 1)
        res.reportPath = WriteDetailReport(g, dir, o);

    if (!o.transferredKeys.empty()) {
        PendingDelete pd;
        pd.dir = dir;
        pd.keys = o.transferredKeys;
        g_pending[g.id] = std::move(pd);
        res.deletePending = true;
    }
    return res;
}

bool ConfirmDeleteSource(const std::string& groupId, bool confirm, size_t& outDeleted, size_t& outPending)
{
    std::lock_guard<std::mutex> lock(g_transferMtx);
    outDeleted = 0; outPending = 0;

    auto it = g_pending.find(groupId);
    if (it == g_pending.end()) return false;
    outPending = it->second.keys.size();

    const DataGroup* g = FindGroup(groupId);
    if (confirm && g) {
        outDeleted = g->deleteSource(it->second.dir, it->second.keys);
        LOG_DIAG("[Transfer] group=%s source delete confirmed: removed %zu of %zu transferred item(s)",
            groupId.c_str(), outDeleted, outPending);
    } else {
        LOG_DIAG("[Transfer] group=%s source delete declined/discarded (%zu item(s) left in place)",
            groupId.c_str(), outPending);
    }
    g_pending.erase(it);
    return true;
}

} // namespace ETUM::transfer
