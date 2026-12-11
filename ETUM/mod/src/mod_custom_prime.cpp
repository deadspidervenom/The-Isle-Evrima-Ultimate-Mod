#include <Windows.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "mod_custom_prime.h"
#include "mod_config.h"
#include "mod_dino_restore.h"
#include "mod_features.h"
#include "mod_ini_reader.h"
#include "mod_json_value.h"
#include "mod_companion_json.h"
#include "mod_presence.h"
#include "mod_snapshot.h"
#include "mod_map_zones.h"
#include "mod_companion_server.h"
#include "mod_companion_points.h"
#include "mod_companion_affiliates.h"
#include "mod_memory.h"
#include "mod_logger.h"

namespace ETUM { extern InjConfig g_cfg; }   // defined in mod_config.cpp, same as the other modules use

namespace ETUM::custom_prime {

namespace {

// ATIDinosaurBase::EligiblePrimeElderData. The ten condition bytes follow in order.
constexpr uintptr_t kPrimeDataOffset = 0x2274;
constexpr int       kSlots = 10;
constexpr size_t    kMaxZones = 32;

enum class Task {
    None, Mumble, App, MumbleAndApp, WatchCreator, PlayMinutes, InGroup, CustomZones, PointsThisLife,
    VisitZones, WalkDistance, StaminaIntervals, FastFeast, ShelterTime, HealFracture, StoredDino,
    DefeatPlayers, SecretMutation, RiskSurvive,
};

struct TaskKey { const char* key; Task task; int defaultAmount; };
const TaskKey kTasks[] = {
    { "connected_mumble",         Task::Mumble,           0 },
    { "connected_app",            Task::App,              0 },
    { "connected_mumble_and_app", Task::MumbleAndApp,     0 },
    { "watch_creator",            Task::WatchCreator,     10 },   // minutes
    { "play_minutes",             Task::PlayMinutes,      30 },   // minutes
    { "in_group",                 Task::InGroup,          0 },
    { "custom_zones",             Task::CustomZones,      0 },    // 0 = the number set in the app
    { "points_this_life",         Task::PointsThisLife,   500 },  // points
    { "visit_zones",              Task::VisitZones,       3 },    // zones
    { "walk_distance",            Task::WalkDistance,     10 },   // kilometres
    { "stamina_intervals",        Task::StaminaIntervals, 5 },    // cycles
    { "fast_feast",               Task::FastFeast,        1 },    // cycles
    { "shelter_time",             Task::ShelterTime,      10 },   // minutes
    { "heal_fracture",            Task::HealFracture,     1 },    // times
    { "stored_dino_minutes",      Task::StoredDino,       30 },   // minutes
    { "defeat_players",           Task::DefeatPlayers,    1 },    // different players
    { "secret_mutation",          Task::SecretMutation,   1 },    // mutations
    { "risk_survive",             Task::RiskSurvive,      1 },    // times
};

// Zone kinds for visit_zones, as a bit mask.
enum : unsigned { kSanctuary = 1, kMass = 2, kSpecies = 4, kYours = 8, kMigration = 16, kAllKinds = 31 };

struct SlotCfg {
    Task        task = Task::None;
    std::string key  = "none";
    int         amount = 0;
    unsigned    kinds = kAllKinds;
};

struct Options {
    int  staminaLowPct = 10, staminaHighPct = 90;
    int  fastBelowPct = 25,  feastAbovePct = 90;
    int  riskHp = 10, riskBlood = 10;
    int  riskMode = 2;                 // 0 hp, 1 blood, 2 either, 3 both
    int  riskSurviveSec = 30;
    std::vector<std::string> secretNames;   // empty = any gated mutation
};

struct Zone {
    int         id = 0;
    std::string name;
    int         shape = 0;            // 0 circle, 1 box
    double      x = 0, y = 0;
    double      rx = 5000, ry = 5000; // circle radius is rx; box half extents are rx, ry
    std::string color = "#FF8C00";
};

struct Life {
    bool      init = false;
    uintptr_t pawn = 0;               // the dinosaur Evaluate last saw, so Guard acts only on it
    int32_t   lifeId = 0;
    std::array<bool, kSlots> done{};
    int64_t   watchBase = 0, playBase = 0;
    int64_t   pointsEarned = 0;
    std::set<std::wstring> victims;
    double    distanceCm = 0;
    bool      stamLow = false;  int stamCycles = 0;
    bool      fasted = false;   int feasts = 0;
    double    shelterSec = 0;
    bool      hadFracture = false; int heals = 0;
    bool      riskSeen = false; int64_t riskAt = 0; int risks = 0;
    bool      fromStorage = false;
    std::set<std::string> mutBaseline;
    std::set<std::string> mutCurrent;
    std::set<int>         visitedCustom;
    std::map<std::string, unsigned> zoneVisits;   // "x:y" -> kinds mask
    int32_t   groupId = 0;
    // not saved
    bool      haveLast = false; double lastX = 0, lastY = 0; ULONGLONG lastTick = 0;
    bool      dirty = false;    ULONGLONG lastSave = 0;
    std::array<ULONGLONG, kSlots> lastBlockLog{};   // rate-limits the "blocked" log line
};

std::mutex                              g_mtx;
std::array<SlotCfg, kSlots>             g_slots;
Options                                 g_opt;
std::vector<Zone>                       g_zones;
int                                     g_zonesRequired = 0;   // 0 = all
std::unordered_map<std::wstring, Life>  g_life;
std::unordered_map<std::wstring, ULONGLONG> g_pendingLoad;
std::wstring                            g_zonesPath;
std::array<std::wstring, kSlots>        g_names;               // notification wording per slot

// ── small helpers ───────────────────────────────────────────────────────

std::string Trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a])) ++a;
    while (b > a && isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> Split(const std::string& s, char sep)
{
    std::vector<std::string> out; std::string cur;
    for (char c : s) { if (c == sep) { out.push_back(Trim(cur)); cur.clear(); } else cur += c; }
    out.push_back(Trim(cur));
    out.erase(std::remove_if(out.begin(), out.end(), [](const std::string& x) { return x.empty(); }), out.end());
    return out;
}

std::string Plural(int n, const char* one, const char* many) { return n == 1 ? one : many; }

unsigned ParseKinds(const std::string& text)
{
    unsigned m = 0;
    for (auto& t : Split(text, ',')) {
        std::string l; for (char c : t) l += (char)tolower((unsigned char)c);
        if (l == "any" || l == "all") m |= kAllKinds;
        else if (l == "sanctuary") m |= kSanctuary;
        else if (l == "mass_migration" || l == "mass") m |= kMass;
        else if (l == "species_migration" || l == "species") m |= kSpecies;
        else if (l == "your_zone" || l == "personal") m |= kYours;
        else if (l == "migration") m |= kMigration;
        else LOG_WARN("[CustomPrime] zone_kinds: '%s' is not a known zone kind, ignored.", t.c_str());
    }
    return m ? m : kAllKinds;
}

std::string KindsLabel(unsigned m)
{
    if (m == kAllKinds) return "";
    std::vector<std::string> p;
    if (m & kSanctuary) p.push_back("Sanctuary");
    if (m & kMass)      p.push_back("Mass Migration");
    if (m & kSpecies)   p.push_back("Species Migration");
    if (m & kYours)     p.push_back("Personal Migration");
    if (m & kMigration) p.push_back("Migration");
    std::string s;
    for (size_t i = 0; i < p.size(); ++i) { if (i) s += "/"; s += p[i]; }
    return s;
}

// ── names and descriptions shown to players ─────────────────────────────

int ZonesNeeded(const SlotCfg& c)   // under g_mtx
{
    const int total = (int)g_zones.size();
    if (total == 0) return 0;
    int want = c.amount > 0 ? c.amount : g_zonesRequired;
    if (want <= 0 || want > total) return total;
    return want;
}

std::string Name(const SlotCfg& c)
{
    char b[120];
    const int n = c.amount;
    switch (c.task) {
    case Task::Mumble:         return "Connected to Mumble";
    case Task::App:            return "Connected to the Companion App";
    case Task::MumbleAndApp:   return "Connected to Mumble and the App";
    case Task::WatchCreator:   return "Watched a Content Creator";
    case Task::PlayMinutes:    snprintf(b, sizeof(b), "Played %d %s", n, n == 1 ? "Minute" : "Minutes"); return b;
    case Task::InGroup:        return "Joined a Group";
    case Task::CustomZones:    return "Visited the Custom Zones";
    case Task::PointsThisLife: snprintf(b, sizeof(b), "Earned %d %s", n, n == 1 ? "Point" : "Points"); return b;
    case Task::VisitZones: {
        const std::string k = KindsLabel(c.kinds);
        snprintf(b, sizeof(b), "Visited %d %s%s", n, k.empty() ? "" : (k + " ").c_str(), n == 1 ? "Zone" : "Zones"); return b;
    }
    case Task::WalkDistance:   snprintf(b, sizeof(b), "Walked %d km", n); return b;
    case Task::StaminaIntervals: snprintf(b, sizeof(b), "Did %d Stamina %s", n, n == 1 ? "Interval" : "Intervals"); return b;
    case Task::FastFeast:      return "Fasted, Then Feasted";
    case Task::ShelterTime:    snprintf(b, sizeof(b), "Sheltered %d %s", n, n == 1 ? "Minute" : "Minutes"); return b;
    case Task::HealFracture:   return "Healed a Broken Bone";
    case Task::StoredDino:     snprintf(b, sizeof(b), "Played a Stored Dino %d %s", n, n == 1 ? "Minute" : "Minutes"); return b;
    case Task::DefeatPlayers:  snprintf(b, sizeof(b), "Defeated %d %s", n, n == 1 ? "Player" : "Players"); return b;
    case Task::SecretMutation: return "Unlocked a Secret Mutation";
    case Task::RiskSurvive:    return "Survived a Close Call";
    default:                   return "";
    }
}

std::string HowTo(const SlotCfg& c)   // under g_mtx
{
    char b[260];
    const int n = c.amount;
    switch (c.task) {
    case Task::Mumble:         return "Link your account and join Mumble voice while this dinosaur is alive.";
    case Task::App:            return "Open the Companion App and sign in while this dinosaur is alive.";
    case Task::MumbleAndApp:   return "Be on Mumble voice and signed in to the Companion App at the same time.";
    case Task::WatchCreator:   snprintf(b, sizeof(b), "Watch content creators in the app for %d %s with this dinosaur.", n, Plural(n, "minute", "minutes").c_str()); return b;
    case Task::PlayMinutes:    snprintf(b, sizeof(b), "Play for %d %s with this dinosaur.", n, Plural(n, "minute", "minutes").c_str()); return b;
    case Task::InGroup:        return "Join an in-game group with this dinosaur.";
    case Task::CustomZones:    snprintf(b, sizeof(b), "Visit %d of the marked zones on the map with this dinosaur.", ZonesNeeded(c)); return b;
    case Task::PointsThisLife: snprintf(b, sizeof(b), "Earn %d %s with this dinosaur. Spending does not count against it.", n, Plural(n, "point", "points").c_str()); return b;
    case Task::VisitZones: {
        const std::string k = KindsLabel(c.kinds);
        snprintf(b, sizeof(b), "Enter %d different %s%s with this dinosaur.", n, k.empty() ? "" : (k + " ").c_str(), Plural(n, "zone", "zones").c_str()); return b;
    }
    case Task::WalkDistance:   snprintf(b, sizeof(b), "Travel %d km on foot in total with this dinosaur.", n); return b;
    case Task::StaminaIntervals:
        snprintf(b, sizeof(b), "Drain stamina below %d%% and recover it above %d%%, %d %s.", g_opt.staminaLowPct, g_opt.staminaHighPct, n, Plural(n, "time", "times").c_str()); return b;
    case Task::FastFeast:
        snprintf(b, sizeof(b), "Let hunger or thirst fall below %d%%, then fill both above %d%%%s.", g_opt.fastBelowPct, g_opt.feastAbovePct,
                 n > 1 ? (", " + std::to_string(n) + " times").c_str() : ""); return b;
    case Task::ShelterTime:    snprintf(b, sizeof(b), "Spend %d %s sheltered (in a cave or other shelter) in total.", n, Plural(n, "minute", "minutes").c_str()); return b;
    case Task::HealFracture:   snprintf(b, sizeof(b), "Break a bone, then let it heal%s.", n > 1 ? (", " + std::to_string(n) + " times").c_str() : ""); return b;
    case Task::StoredDino:     snprintf(b, sizeof(b), "Load a dino from Dino Storage, then play it for %d %s.", n, Plural(n, "minute", "minutes").c_str()); return b;
    case Task::DefeatPlayers:  snprintf(b, sizeof(b), "Defeat %d different %s with this dinosaur.", n, Plural(n, "player", "players").c_str()); return b;
    case Task::SecretMutation: return "Unlock one of the mutations the game gates behind a task, such as drinking saltwater or jumping.";
    case Task::RiskSurvive: {
        std::string what = g_opt.riskMode == 0 ? "HP" : g_opt.riskMode == 1 ? "blood" : g_opt.riskMode == 3 ? "HP and blood" : "HP or blood";
        snprintf(b, sizeof(b), "Drop to %d %s or lower, then survive for %d seconds.", g_opt.riskMode == 1 ? g_opt.riskBlood : g_opt.riskHp, what.c_str(), g_opt.riskSurviveSec); return b;
    }
    default:                   return "";
    }
}

// What a check needs from outside the life record.
struct Ctx { bool mumble = false, app = false; int64_t watchNow = 0, playNow = 0; };

struct Check { bool met = false; std::string text; };

Check CheckSlot(const SlotCfg& c, const Life& l, const Ctx& x)   // under g_mtx
{
    Check r; char b[120];
    const int n = c.amount;
    auto frac = [&](double have, double need, const char* unit) {
        snprintf(b, sizeof(b), "%.0f / %.0f %s", std::min(have, need), need, unit);
        r.text = b; r.met = have >= need;
    };
    switch (c.task) {
    case Task::Mumble:       r.met = x.mumble; r.text = x.mumble ? "Connected" : "Not connected to Mumble"; break;
    case Task::App:          r.met = x.app; r.text = x.app ? "Connected" : "App not connected"; break;
    case Task::MumbleAndApp: r.met = x.mumble && x.app;
                             r.text = std::string(x.mumble ? "Mumble: yes" : "Mumble: no") + ", " + (x.app ? "App: yes" : "App: no"); break;
    case Task::WatchCreator: frac(std::max<int64_t>(0, x.watchNow - l.watchBase) / 60.0, n, "minutes"); break;
    case Task::PlayMinutes:  frac(std::max<int64_t>(0, x.playNow - l.playBase) / 60.0, n, "minutes"); break;
    case Task::InGroup:      r.met = l.groupId != 0; r.text = r.met ? "In a group" : "Not in a group"; break;
    case Task::CustomZones: {
        const int need = ZonesNeeded(c); int have = 0;
        for (const auto& z : g_zones) if (l.visitedCustom.count(z.id)) ++have;
        r.met = need > 0 && have >= need; snprintf(b, sizeof(b), "%d / %d zones", have, need); r.text = b; break;
    }
    case Task::PointsThisLife: frac((double)l.pointsEarned, n, "points"); break;
    case Task::VisitZones: {
        int have = 0;
        for (const auto& kv : l.zoneVisits) if (kv.second & c.kinds) ++have;
        frac(have, n, "zones"); break;
    }
    case Task::WalkDistance: frac(l.distanceCm / 100000.0, n, "km"); break;
    case Task::StaminaIntervals: frac(l.stamCycles, n, "intervals"); break;
    case Task::FastFeast:    frac(l.feasts, n, n == 1 ? "time" : "times"); break;
    case Task::ShelterTime:  frac(l.shelterSec / 60.0, n, "minutes"); break;
    case Task::HealFracture: frac(l.heals, n, n == 1 ? "time" : "times"); break;
    case Task::StoredDino:
        if (!l.fromStorage) { r.met = false; r.text = "Load a stored dino first"; }
        else frac(std::max<int64_t>(0, x.playNow - l.playBase) / 60.0, n, "minutes");
        break;
    case Task::DefeatPlayers: frac((double)l.victims.size(), n, "players"); break;
    case Task::SecretMutation: {
        int have = 0;
        for (const auto& m : l.mutCurrent) {
            if (l.mutBaseline.count(m)) continue;
            if (!g_opt.secretNames.empty() &&
                std::find(g_opt.secretNames.begin(), g_opt.secretNames.end(), m) == g_opt.secretNames.end()) continue;
            ++have;
        }
        frac(have, n, "mutations"); break;
    }
    case Task::RiskSurvive:  frac(l.risks, n, n == 1 ? "time" : "times"); break;
    default: break;
    }
    return r;
}

// ── storage ─────────────────────────────────────────────────────────────

std::string Narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Widen(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

bool ReadAll(const std::wstring& path, std::string& out)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    char buf[4096]; size_t n;
    out.clear();
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

// Write to a temp file then rename, so a crash never leaves half a file.
bool WriteAtomic(const std::wstring& path, const std::string& data)
{
    const std::wstring tmp = path + L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || !f) return false;
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    if (!ok) { DeleteFileW(tmp.c_str()); return false; }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

std::string Num(double v) { char b[40]; snprintf(b, sizeof(b), "%.0f", v); return b; }

std::string ZonesToJson()   // under g_mtx
{
    std::string a = "[";
    for (size_t i = 0; i < g_zones.size(); ++i) {
        const Zone& z = g_zones[i];
        if (i) a += ",";
        a += "{\"id\":" + std::to_string(z.id) +
             ",\"name\":\"" + ETUM::companion::json::JsonEscape(z.name) + "\"" +
             ",\"shape\":\"" + (z.shape == 1 ? "box" : "circle") + "\"" +
             ",\"x\":" + Num(z.x) + ",\"y\":" + Num(z.y) +
             ",\"rx\":" + Num(z.rx) + ",\"ry\":" + Num(z.ry) +
             ",\"color\":\"" + ETUM::companion::json::JsonEscape(z.color) + "\"}";
    }
    return a + "]";
}

bool ValidColor(const std::string& c)
{
    if (c.size() != 7 || c[0] != '#') return false;
    for (size_t i = 1; i < 7; ++i) if (!isxdigit((unsigned char)c[i])) return false;
    return true;
}

// Parses and validates an array of zones. On success replaces `out`.
bool ParseZones(const ETUM::json::JsonValue& arr, std::vector<Zone>& out, std::string& err)
{
    if (!arr.isArray()) { err = "zones must be an array"; return false; }
    if (arr.arrVal.size() > kMaxZones) { err = "too many zones (max 32)"; return false; }
    std::vector<Zone> zs;
    std::set<int> used;
    for (const auto& e : arr.arrVal) {
        if (!e.isObject()) { err = "zone entry is not an object"; return false; }
        Zone z;
        z.name = e.str("name", "Zone");
        if (z.name.size() > 40) z.name.resize(40);
        if (z.name.empty()) z.name = "Zone";
        z.shape = (e.str("shape", "circle") == "box") ? 1 : 0;
        z.x = e.num("x"); z.y = e.num("y");
        z.rx = e.num("rx", 5000); z.ry = e.num("ry", z.rx);
        if (!std::isfinite(z.x) || !std::isfinite(z.y) || std::fabs(z.x) > 2.0e6 || std::fabs(z.y) > 2.0e6)
        { err = "zone position out of range"; return false; }
        if (!(z.rx >= 500 && z.rx <= 500000 && z.ry >= 500 && z.ry <= 500000))
        { err = "zone size out of range (500 to 500000)"; return false; }
        if (z.shape == 0) z.ry = z.rx;
        z.color = e.str("color", "#FF8C00");
        if (!ValidColor(z.color)) z.color = "#FF8C00";
        z.id = (int)e.num("id", 0);
        if (z.id <= 0 || used.count(z.id)) z.id = 0;
        if (z.id) used.insert(z.id);
        zs.push_back(z);
    }
    int next = 1;
    for (auto& z : zs) {
        if (z.id) continue;
        while (used.count(next)) ++next;
        z.id = next; used.insert(next);
    }
    out = std::move(zs);
    return true;
}

bool SaveZonesFile()   // under g_mtx
{
    if (g_zonesPath.empty()) return false;
    std::string txt = "{\"required\":" + std::to_string(g_zonesRequired) + ",\"zones\":" + ZonesToJson() + "}";
    return WriteAtomic(g_zonesPath, txt);
}

void LoadZonesFile()   // under g_mtx
{
    g_zones.clear(); g_zonesRequired = 0;
    std::string txt;
    if (g_zonesPath.empty() || !ReadAll(g_zonesPath, txt)) return;
    ETUM::json::JsonValue root;
    if (!ETUM::json::Parse(txt, root) || !root.isObject()) {
        LOG_WARN("[CustomPrime] custom_zones.json could not be read, starting with no zones.");
        return;
    }
    g_zonesRequired = (int)root.num("required", 0);
    if (const auto* a = root.arr("zones")) {
        std::string err;
        if (!ParseZones(*a, g_zones, err)) { LOG_WARN("[CustomPrime] custom_zones.json: %s", err.c_str()); g_zones.clear(); }
    }
}

std::wstring LifeFile(const std::wstring& steam)
{
    return ETUM::g_cfg.playersDir + L"\\" + steam + L"\\custom_prime.txt";
}

std::string Join(const std::set<std::string>& s, char sep)
{
    std::string o; bool first = true;
    for (const auto& x : s) { if (!first) o += sep; first = false; o += x; }
    return o;
}

void SaveLife(const std::wstring& steam, Life& l)   // under g_mtx
{
    CreateDirectoryW((ETUM::g_cfg.playersDir + L"\\" + steam).c_str(), nullptr);
    std::ostringstream t;
    t << "life=" << l.lifeId << "\n";
    // Done flags are stored with the task and amount they were earned under, so
    // changing a slot's task in the ini does not carry a stale completion over.
    t << "done=";
    bool first = true;
    for (int i = 0; i < kSlots; ++i) {
        if (!l.done[i] || g_slots[i].task == Task::None) continue;
        if (!first) t << ","; first = false;
        t << (i + 1) << ":" << g_slots[i].key << ":" << g_slots[i].amount << ":" << g_slots[i].kinds;
    }
    t << "\nwatchBase=" << l.watchBase << "\nplayBase=" << l.playBase << "\npoints=" << l.pointsEarned << "\n";
    t << "victims=";
    first = true;
    for (const auto& v : l.victims) { if (!first) t << ","; first = false; t << Narrow(v); }
    t << "\ndistCm=" << (long long)l.distanceCm
      << "\nstamLow=" << l.stamLow << "\nstamCycles=" << l.stamCycles
      << "\nfasted=" << l.fasted << "\nfeasts=" << l.feasts
      << "\nshelterSec=" << (long long)l.shelterSec
      << "\nhadFracture=" << l.hadFracture << "\nheals=" << l.heals
      << "\nriskSeen=" << l.riskSeen << "\nriskAt=" << l.riskAt << "\nrisks=" << l.risks
      << "\nfromStorage=" << l.fromStorage
      << "\nmutBase=" << Join(l.mutBaseline, '|') << "\n";
    t << "zones=";
    first = true;
    for (int id : l.visitedCustom) { if (!first) t << ","; first = false; t << id; }
    t << "\nzv=";
    first = true;
    for (const auto& kv : l.zoneVisits) { if (!first) t << ";"; first = false; t << kv.first << "=" << kv.second; }
    t << "\n";
    WriteAtomic(LifeFile(steam), t.str());
    l.dirty = false;
    l.lastSave = GetTickCount64();
}

// Restores a saved life if it belongs to this dinosaur.
bool LoadLife(const std::wstring& steam, int32_t lifeId, Life& l)   // under g_mtx
{
    std::string t;
    if (!ReadAll(LifeFile(steam), t)) return false;
    Life r; bool haveLife = false;
    std::istringstream in(t);
    std::string line;
    while (std::getline(in, line)) {
        size_t eq = line.find('='); if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (!v.empty() && v.back() == '\r') v.pop_back();
        if (k == "life") { r.lifeId = (int32_t)atoll(v.c_str()); haveLife = true; }
        else if (k == "done") {
            for (auto& e : Split(v, ',')) {
                auto p = Split(e, ':');
                if (p.size() < 4) continue;
                int slot = atoi(p[0].c_str()) - 1;
                if (slot < 0 || slot >= kSlots) continue;
                const SlotCfg& c = g_slots[slot];
                if (c.task != Task::None && c.key == p[1] && c.amount == atoi(p[2].c_str()) && c.kinds == (unsigned)atoi(p[3].c_str()))
                    r.done[slot] = true;
            }
        }
        else if (k == "watchBase") r.watchBase = atoll(v.c_str());
        else if (k == "playBase") r.playBase = atoll(v.c_str());
        else if (k == "points") r.pointsEarned = atoll(v.c_str());
        else if (k == "victims") for (auto& e : Split(v, ',')) r.victims.insert(Widen(e));
        else if (k == "distCm") r.distanceCm = (double)atoll(v.c_str());
        else if (k == "stamLow") r.stamLow = v == "1";
        else if (k == "stamCycles") r.stamCycles = atoi(v.c_str());
        else if (k == "fasted") r.fasted = v == "1";
        else if (k == "feasts") r.feasts = atoi(v.c_str());
        else if (k == "shelterSec") r.shelterSec = (double)atoll(v.c_str());
        else if (k == "hadFracture") r.hadFracture = v == "1";
        else if (k == "heals") r.heals = atoi(v.c_str());
        else if (k == "riskSeen") r.riskSeen = v == "1";
        else if (k == "riskAt") r.riskAt = atoll(v.c_str());
        else if (k == "risks") r.risks = atoi(v.c_str());
        else if (k == "fromStorage") r.fromStorage = v == "1";
        else if (k == "mutBase") for (auto& e : Split(v, '|')) r.mutBaseline.insert(e);
        else if (k == "zones") for (auto& e : Split(v, ',')) { int id = atoi(e.c_str()); if (id > 0) r.visitedCustom.insert(id); }
        else if (k == "zv") for (auto& e : Split(v, ';')) {
            size_t q = e.find('='); if (q == std::string::npos) continue;
            r.zoneVisits[e.substr(0, q)] = (unsigned)atoi(e.c_str() + q + 1);
        }
    }
    if (!haveLife || r.lifeId != lifeId) return false;
    r.init = true;
    l = r;
    return true;
}

int64_t WatchTotal(const std::wstring& steam)
{
    int64_t total = 0;
    for (const auto& a : ETUM::companion::g_companionAffiliates.ListAll()) {
        const std::string id = a.fileName.empty() ? a.name : a.fileName;
        total += ETUM::companion::g_creatorWatchTime.GetOrLoad(steam, id).rawSec;
    }
    return total;
}

// ── geometry ────────────────────────────────────────────────────────────

bool InCustomZone(const Zone& z, double px, double py)
{
    const double dx = px - z.x, dy = py - z.y;
    if (z.shape == 1) return std::fabs(dx) <= z.rx && std::fabs(dy) <= z.ry;
    return dx * dx + dy * dy <= z.rx * z.rx;
}

bool PointInPolygon(const std::vector<std::pair<double, double>>& poly, double px, double py)
{
    bool inside = false;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
        const double xi = poly[i].first, yi = poly[i].second, xj = poly[j].first, yj = poly[j].second;
        if (((yi > py) != (yj > py)) && (px < (xj - xi) * (py - yi) / (yj - yi) + xi)) inside = !inside;
    }
    return inside;
}

bool InGameZone(const ETUM::companion::MapZone& z, double px, double py)
{
    using ETUM::companion::ZoneShape;
    const double dx = px - z.worldX, dy = py - z.worldY;
    switch (z.shape) {
    case ZoneShape::Sphere: return dx * dx + dy * dy <= z.radius * z.radius;
    case ZoneShape::Box:    return std::fabs(dx) <= z.extentX && std::fabs(dy) <= z.extentY;
    case ZoneShape::Spline: return z.outline.size() >= 3 && PointInPolygon(z.outline, px, py);
    default:                return false;
    }
}

// Game zones are re-read at most every few seconds; the list itself is already cached by the tracker.
std::vector<ETUM::companion::MapZone> CachedZones()
{
    static std::mutex m; static ULONGLONG at = 0; static std::vector<ETUM::companion::MapZone> zones;
    std::lock_guard<std::mutex> lk(m);
    const ULONGLONG now = GetTickCount64();
    if (now - at > 3000) { zones = ETUM::companion::g_mapZones.GetZones(); at = now; }
    return zones;
}

} // namespace

// ── public API ──────────────────────────────────────────────────────────

void Load(const std::wstring& iniPath)
{
    std::array<SlotCfg, kSlots> slots;
    Options opt;
    ETUM::ini::IniReader r;
    const bool haveIni = r.load(iniPath);

    if (haveIni) {
        opt.staminaLowPct  = (int)r.getInt("options", "stamina_low_percent", 10);
        opt.staminaHighPct = (int)r.getInt("options", "stamina_high_percent", 90);
        opt.fastBelowPct   = (int)r.getInt("options", "fast_below_percent", 25);
        opt.feastAbovePct  = (int)r.getInt("options", "feast_above_percent", 90);
        opt.riskHp         = std::max(1, (int)r.getInt("options", "risk_hp", 10));
        opt.riskBlood      = std::max(1, (int)r.getInt("options", "risk_blood", 10));
        opt.riskSurviveSec = std::max(1, (int)r.getInt("options", "risk_survive_seconds", 30));
        const std::string mode = r.getString("options", "risk_mode", "either");
        opt.riskMode = _stricmp(mode.c_str(), "hp") == 0 ? 0 : _stricmp(mode.c_str(), "blood") == 0 ? 1 : _stricmp(mode.c_str(), "both") == 0 ? 3 : 2;
        opt.secretNames = Split(r.getString("options", "secret_mutations",
            "Enhanced Digestion,Heightened Ghrelin,Multichambered Lungs,Reinforced Tendons,Reniculate Kidneys"), ',');

        for (int i = 0; i < kSlots; ++i) {
            char sec[16]; snprintf(sec, sizeof(sec), "slot%d", i + 1);
            std::string want = r.getString(sec, "condition", "");
            // Older files had a single [custom_prime] condition, which meant condition 6.
            if (want.empty() && i == 5) want = r.getString("custom_prime", "condition", "none");
            if (want.empty()) want = "none";
            bool found = false;
            for (const auto& t : kTasks) {
                if (_stricmp(want.c_str(), t.key) != 0) continue;
                slots[i].task = t.task; slots[i].key = t.key;
                slots[i].amount = (int)r.getInt(sec, "amount", t.defaultAmount);
                if (slots[i].amount < 0) slots[i].amount = t.defaultAmount;
                if (slots[i].amount == 0 && t.defaultAmount > 0) slots[i].amount = t.defaultAmount;
                found = true; break;
            }
            if (!found && _stricmp(want.c_str(), "none") != 0)
                LOG_WARN("[CustomPrime] slot%d: condition '%s' is not a known option, so that slot is left alone.", i + 1, want.c_str());
            if (slots[i].task == Task::VisitZones)
                slots[i].kinds = ParseKinds(r.getString(sec, "zone_kinds", "any"));
        }
    } else {
        LOG_BASIC("[CustomPrime] %ls not found, custom prime conditions stay idle.", iniPath.c_str());
    }

    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_slots = slots;
        g_opt = opt;
        g_life.clear();
        g_zonesPath = ETUM::g_cfg.miscDir + L"\\custom_zones.json";
        LoadZonesFile();
        for (int i = 0; i < kSlots; ++i) {
            const std::string n = Name(g_slots[i]);
            g_names[i] = Widen(n);
        }
        for (int i = 0; i < kSlots; ++i)
            if (g_slots[i].task == Task::CustomZones && g_zones.empty()) {
                LOG_WARN("[CustomPrime] slot%d uses custom_zones but no zones exist yet. Add them in the app's map (admin).", i + 1);
                break;
            }
    }
    for (int i = 0; i < kSlots; ++i)
        if (slots[i].task != Task::None) LOG_BASIC("[CustomPrime] Condition %d: %s (amount %d).", i + 1, slots[i].key.c_str(), slots[i].amount);
}

bool SlotActive(int slot)
{
    if (slot < 0 || slot >= kSlots) return false;
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::CustomPrimeCondition)) return false;
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_slots[slot].task != Task::None;
}

bool Active()
{
    for (int i = 0; i < kSlots; ++i) if (SlotActive(i)) return true;
    return false;
}

void Evaluate(const std::wstring& steamId64, uintptr_t pawn,
              const ETUM::dino_restore::DinoFullSnapshot& snap)
{
    if (!pawn || !Active()) return;

    Ctx x;
    {
        auto rec = ETUM::g_presence.findBySteamId(steamId64);
        x.mumble = rec && rec->isLinked && !rec->activeMumbleHash.empty();
        x.app = ETUM::companion::g_companionServer.HasAuthenticatedSession(steamId64);
    }
    x.watchNow = WatchTotal(steamId64);
    x.playNow  = ETUM::companion::g_companionPlaytime.GetOrLoad(steamId64);

    // Zone visits need the live zone list and, for "your" zone, the player's assigned zone.
    bool needZones = false;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        for (const auto& s : g_slots) if (s.task == Task::VisitZones) needZones = true;
    }
    std::vector<ETUM::companion::MapZone> gameZones;
    uintptr_t myZone = 0;
    if (needZones) {
        gameZones = CachedZones();
        if (auto ps = ETUM::g_snapshots.get(steamId64)) myZone = ps->migrationZone;
    }

    std::array<bool, kSlots> done{};
    std::array<bool, kSlots> active{};
    std::vector<int> justDone;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        const ULONGLONG now = GetTickCount64();
        Life& l = g_life[steamId64];

        if (!l.init || l.lifeId != snap.id) {
            Life fresh;
            fresh.lifeId = snap.id;
            if (!LoadLife(steamId64, snap.id, fresh)) {
                fresh.init = true;
                fresh.watchBase = x.watchNow;
                fresh.playBase  = x.playNow;
                for (const auto& m : snap.mutationRequirements.unlockRequiredMutations) fresh.mutBaseline.insert(m);
                auto it = g_pendingLoad.find(steamId64);
                if (it != g_pendingLoad.end()) {
                    fresh.fromStorage = (now - it->second) <= 10ull * 60ull * 1000ull;
                    g_pendingLoad.erase(it);
                }
                SaveLife(steamId64, fresh);
            }
            l = fresh;
        }

        // ── per-capture updates: every counter moves here ───────────────
        l.pawn = pawn;
        const double dt = l.lastTick ? std::min(30.0, (now - l.lastTick) / 1000.0) : 0.0;
        l.lastTick = now;
        bool urgent = false;
        l.groupId = snap.groupId;

        l.mutCurrent.clear();
        for (const auto& m : snap.mutationRequirements.unlockRequiredMutations) l.mutCurrent.insert(m);

        // distance: ignore jumps no dinosaur could make in the time that passed (respawn, teleport)
        if (l.haveLast && dt > 0) {
            const double d = std::hypot(snap.locX - l.lastX, snap.locY - l.lastY);
            if (d <= 8000.0 * dt + 500.0) l.distanceCm += d;
        }
        l.lastX = snap.locX; l.lastY = snap.locY; l.haveLast = true;

        if (snap.isSheltered) l.shelterSec += dt;

        if (snap.maxStamina > 0) {
            const double pct = snap.stamina * 100.0 / snap.maxStamina;
            if (pct <= g_opt.staminaLowPct) l.stamLow = true;
            else if (l.stamLow && pct >= g_opt.staminaHighPct) { l.stamLow = false; ++l.stamCycles; urgent = true; }
        }
        if (snap.maxHunger > 0 && snap.maxThirst > 0) {
            const double h = snap.hunger * 100.0 / snap.maxHunger, th = snap.thirst * 100.0 / snap.maxThirst;
            if (h <= g_opt.fastBelowPct || th <= g_opt.fastBelowPct) l.fasted = true;
            else if (l.fasted && h >= g_opt.feastAbovePct && th >= g_opt.feastAbovePct) { l.fasted = false; ++l.feasts; urgent = true; }
        }
        {
            const auto& ne = snap.negativeEffects;
            const bool broken = ne.isHeadFractured || ne.isBodyFractured || ne.isLegsFractured;
            if (broken) l.hadFracture = true;
            else if (l.hadFracture) { l.hadFracture = false; ++l.heals; urgent = true; }
        }
        {
            const bool hpLow    = snap.health > 0 && snap.health <= g_opt.riskHp;
            const bool bloodLow = snap.blood  > 0 && snap.blood  <= g_opt.riskBlood;
            const bool lowNow = g_opt.riskMode == 0 ? hpLow : g_opt.riskMode == 1 ? bloodLow : g_opt.riskMode == 3 ? (hpLow && bloodLow) : (hpLow || bloodLow);
            const int64_t epoch = (int64_t)time(nullptr);
            if (lowNow && !l.riskSeen) { l.riskSeen = true; l.riskAt = epoch; urgent = true; }
            else if (!lowNow && l.riskSeen && snap.health > 0 && epoch - l.riskAt >= g_opt.riskSurviveSec) {
                l.riskSeen = false; ++l.risks; urgent = true;
            }
        }
        if (needZones) {
            for (const auto& z : gameZones) {
                if (!InGameZone(z, snap.locX, snap.locY)) continue;
                unsigned mask = 0;
                if (z.isSanctuary)       mask |= kSanctuary;
                if (z.isMassMigration)   mask |= kMass;
                if (!z.speciesMigrationDinoTypes.empty()) mask |= kSpecies;
                if (myZone && z.actorPtr == myZone) mask |= kYours;
                if (z.isMigrating)       mask |= kMigration;
                if (!mask) continue;
                char key[64]; snprintf(key, sizeof(key), "%.0f:%.0f", z.worldX, z.worldY);
                unsigned& cur = l.zoneVisits[key];
                if ((cur | mask) != cur) { cur |= mask; urgent = true; }
            }
        }
        for (const auto& z : g_zones)
            if (!l.visitedCustom.count(z.id) && InCustomZone(z, snap.locX, snap.locY)) { l.visitedCustom.insert(z.id); urgent = true; }

        // ── slots ────────────────────────────────────────────────────────
        for (int i = 0; i < kSlots; ++i) {
            const SlotCfg& c = g_slots[i];
            active[i] = c.task != Task::None;
            if (!active[i]) continue;
            if (!l.done[i] && CheckSlot(c, l, x).met) { l.done[i] = true; urgent = true; justDone.push_back(i); }
            done[i] = l.done[i];
        }

        if (urgent) SaveLife(steamId64, l);
        else if (now - l.lastSave > 30000) SaveLife(steamId64, l);   // distance, shelter and play time
    }

    for (int i : justDone) LOG_BASIC("[CustomPrime] %ls completed custom condition %d.", steamId64.c_str(), i + 1);

    for (int i = 0; i < kSlots; ++i) {
        if (!active[i]) continue;
        const uintptr_t addr = pawn + kPrimeDataOffset + (uintptr_t)i;
        uint8_t cur = 0;
        if (!mem::safeRead(addr, cur)) continue;
        const uint8_t want = done[i] ? 1 : 0;
        if (cur != want) mem::safeWrite<uint8_t>(addr, want);
    }
}

void Guard(const std::wstring& steamId64, uintptr_t pawn)
{
    if (!pawn) return;

    std::array<bool, kSlots> active{}, done{};
    bool anyActive = false, anyUndone = false;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        auto it = g_life.find(steamId64);
        // Only a dinosaur Evaluate has already seen: its completion state is known.
        if (it == g_life.end() || !it->second.init || it->second.pawn != pawn) return;
        for (int i = 0; i < kSlots; ++i) {
            active[i] = g_slots[i].task != Task::None;
            if (!active[i]) continue;
            done[i] = it->second.done[i];
            anyActive = true;
            if (!done[i]) anyUndone = true;
        }
    }
    if (!anyActive) return;
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::CustomPrimeCondition)) return;

    for (int i = 0; i < kSlots; ++i) {
        if (!active[i]) continue;
        const uintptr_t addr = pawn + kPrimeDataOffset + (uintptr_t)i;
        uint8_t cur = 0;
        if (!mem::safeRead(addr, cur)) continue;
        const uint8_t want = done[i] ? 1 : 0;
        if (cur == want) continue;
        mem::safeWrite<uint8_t>(addr, want);
        if (cur != 0 && !done[i]) {
            // The game's own logic set this condition. It is not ours to give.
            std::lock_guard<std::mutex> lk(g_mtx);
            auto it = g_life.find(steamId64);
            const ULONGLONG now = GetTickCount64();
            if (it != g_life.end() && now - it->second.lastBlockLog[i] > 60000) {
                it->second.lastBlockLog[i] = now;
                LOG_DIAG("[CustomPrime] %ls: undid the game's own condition %d, which a custom task replaces.", steamId64.c_str(), i + 1);
            }
        }
    }

    // The game raises the eligible flag when it sees all ten conditions. With a
    // replaced condition still incomplete that cannot be right, so clear it.
    if (anyUndone) {
        const uintptr_t eligAddr = pawn + kPrimeDataOffset + 10;
        uint8_t elig = 0;
        if (mem::safeRead(eligAddr, elig) && elig != 0) mem::safeWrite<uint8_t>(eligAddr, 0);
    }
}

void OnPointsEarned(const std::wstring& steamId64, int64_t delta)
{
    if (delta <= 0) return;
    std::lock_guard<std::mutex> lk(g_mtx);
    bool used = false;
    for (const auto& s : g_slots) if (s.task == Task::PointsThisLife) used = true;
    if (!used) return;
    auto it = g_life.find(steamId64);
    if (it == g_life.end()) return;
    it->second.pointsEarned += delta;
    SaveLife(steamId64, it->second);
}

void OnPlayerKill(const std::wstring& killer, const std::wstring& victim)
{
    if (killer.empty() || victim.empty() || killer == victim) return;
    std::lock_guard<std::mutex> lk(g_mtx);
    bool used = false;
    for (const auto& s : g_slots) if (s.task == Task::DefeatPlayers) used = true;
    if (!used) return;
    auto it = g_life.find(killer);
    if (it == g_life.end()) return;
    if (it->second.victims.insert(victim).second) SaveLife(killer, it->second);
}

void NoteStorageLoad(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    g_pendingLoad[steamId64] = GetTickCount64();
}

std::string BuildInfoJson(const std::wstring& steamId64, bool isAdmin)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::CustomPrimeCondition))
        return "{\"enabled\":false}";
    bool any = false, zonesActive = false;
    for (const auto& s : g_slots) { if (s.task != Task::None) any = true; if (s.task == Task::CustomZones) zonesActive = true; }
    if (!any) return "{\"enabled\":false}";

    Ctx x;
    auto it = g_life.find(steamId64);
    const bool haveLife = it != g_life.end();
    if (haveLife) {
        auto rec = ETUM::g_presence.findBySteamId(steamId64);
        x.mumble = rec && rec->isLinked && !rec->activeMumbleHash.empty();
        x.app = ETUM::companion::g_companionServer.HasAuthenticatedSession(steamId64);
        x.watchNow = WatchTotal(steamId64);
        x.playNow  = ETUM::companion::g_companionPlaytime.GetOrLoad(steamId64);
    }

    std::string o = "{\"enabled\":true,\"slots\":[";
    bool first = true;
    const SlotCfg* firstZones = nullptr;
    for (int i = 0; i < kSlots; ++i) {
        const SlotCfg& c = g_slots[i];
        if (c.task == Task::None) continue;
        if (c.task == Task::CustomZones && !firstZones) firstZones = &c;
        if (!first) o += ","; first = false;
        o += "{\"slot\":" + std::to_string(i + 1) +
             ",\"key\":\"" + c.key + "\"" +
             ",\"name\":\"" + ETUM::companion::json::JsonEscape(Name(c)) + "\"" +
             ",\"howTo\":\"" + ETUM::companion::json::JsonEscape(HowTo(c)) + "\"";
        if (haveLife) {
            const Life& l = it->second;
            o += ",\"progress\":\"" + ETUM::companion::json::JsonEscape(l.done[i] ? "Complete" : CheckSlot(c, l, x).text) + "\"";
            o += std::string(",\"done\":") + (l.done[i] ? "true" : "false");
        }
        o += "}";
    }
    o += "]";

    if (haveLife && firstZones) {
        o += ",\"visited\":[";
        bool f2 = true;
        for (int id : it->second.visitedCustom) { if (!f2) o += ","; f2 = false; o += std::to_string(id); }
        o += "]";
    }
    o += ",\"required\":" + std::to_string(g_zonesRequired);
    if (zonesActive || isAdmin) o += ",\"zones\":" + ZonesToJson();
    o += std::string(",\"zonesActive\":") + (zonesActive ? "true" : "false");
    return o + "}";
}

bool SetZones(const std::string& zonesJson, int required, std::string& err)
{
    ETUM::json::JsonValue arr;
    if (!ETUM::json::Parse(zonesJson, arr)) { err = "zones is not valid JSON"; return false; }
    std::vector<Zone> zs;
    if (!ParseZones(arr, zs, err)) return false;
    if (required < 0) required = 0;
    std::lock_guard<std::mutex> lk(g_mtx);
    g_zones = std::move(zs);
    g_zonesRequired = required;
    if (!SaveZonesFile()) { err = "could not write custom_zones.json"; return false; }
    LOG_BASIC("[CustomPrime] Custom zones updated: %zu zone(s), %d required.", g_zones.size(), g_zonesRequired);
    return true;
}

const wchar_t* SlotName(int slot)
{
    if (slot < 0 || slot >= kSlots) return L"";
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_names[slot].c_str();
}
const wchar_t* LossMessage() { return L""; }

} // namespace ETUM::custom_prime
