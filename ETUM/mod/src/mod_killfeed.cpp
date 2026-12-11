// ============================================================
// PURPOSE: mod_killfeed.h implementation. See that file's AI notes for
//          why attribution is a cache bridging a synchronous hook to a
//          polled death edge, rather than anything hooking death itself.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <algorithm>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include <fstream>

#include "mod_killfeed.h"
#include "mod_custom_prime.h"
#include "mod_config.h"
#include "mod_companion_config.h"
#include "mod_companion_json.h"
#include "mod_dino_restore.h"      // GetCachedSpecies — the same species string every other panel shows
#include "mod_memory.h"
#include "mod_offset_scanner.h"    // OffsetScanner::ResolveFNameToStringA — naming an AI attacker's blueprint class
#include "mod_player_store.h"       // PeekDisplayName — player names, resolved at the death edge not the hook
#include "mod_logger.h"

// g_cfg is defined in mod_main.cpp, not in mod_config.h — every other
// translation unit that needs it re-declares it, same as mod_dino_restore.cpp
// and mod_hooks.cpp already do.
namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::killfeed {

// ETUM::companion::json is a SIBLING namespace, not reachable via
// unqualified lookup from ETUM::killfeed — same situation as
// mod_dino_folders.cpp's own alias, see that file's comment for why.
namespace json = ETUM::companion::json;

namespace {

// UObject::NamePrivate's FName comparison index. The sibling offset,
// ClassPrivate, is already an admin-tunable config value
// (ETUM::g_cfg.offsets.obj_ClassPrivate) and is read from there rather than
// hardcoded here; this one has no config field, and mirrors
// mod_offset_scanner.cpp's own file-static OFF_OBJ_FNAME_IDX. Duplicated
// rather than exported because it is one integer of bog-standard Epic
// layout needed for exactly one purpose here (naming an AI attacker's
// blueprint class); widening the scanner's public surface for that would
// be the larger change.
constexpr uintptr_t kObjFNameIndex = 0x18;

std::string ToNarrow(const std::wstring& s)
{
    // Naive per-character narrowing — the same convention used everywhere
    // else in this project for steamId/name-shaped strings. ASCII-only; a
    // non-ASCII player name mangles on the round trip, which is the known
    // pre-existing limitation of this pattern, not a new gap here.
    std::string out;
    out.reserve(s.size());
    for (wchar_t c : s) out.push_back(static_cast<char>(c & 0x7F));
    return out;
}

std::wstring ToWide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

// "BP_Deinosuchus_C" -> "Deinosuchus".
//
// NOT dino_folders::ExtractSpeciesName: that one takes a full class PATH
// and reads the parent folder segment out of it ("/Game/.../Deinosuchus/
// BP_Deinosuchus.BP_Deinosuchus_C" -> "Deinosuchus"). A UObject's own FName
// is the bare leaf, which that function would resolve to "UnknownSpecies".
// Players never reach this — their species comes from the capture cache,
// which is already the path-based answer; this is only for AI attackers,
// where a bare class FName is all there is.
std::wstring SpeciesFromClassFName(const std::string& classFName)
{
    if (classFName.empty()) return {};
    std::string s = classFName;
    if (s.rfind("BP_", 0) == 0) s = s.substr(3);
    if (s.size() > 2 && s.compare(s.size() - 2, 2, "_C") == 0) s = s.substr(0, s.size() - 2);
    return s.empty() ? std::wstring() : ToWide(s);
}

// classPtr -> resolved species name.
//
// Class objects are stable for the process lifetime, so this is a pure
// memo: one FName resolve per distinct AI species ever seen, instead of one
// per bite. ResolveFNameToStringA walks the engine's FName machinery and is
// not something to run on every hit of a swarm fight.
std::mutex                                     s_speciesByClassMtx;
std::unordered_map<uintptr_t, std::wstring>    s_speciesByClass;

std::wstring SpeciesForClassPtr(uintptr_t classPtr)
{
    if (!classPtr) return {};
    {
        std::lock_guard<std::mutex> lk(s_speciesByClassMtx);
        auto it = s_speciesByClass.find(classPtr);
        if (it != s_speciesByClass.end()) return it->second;
    }

    uint32_t nameIdx = 0;
    std::wstring resolved;
    if (mem::safeRead(classPtr + kObjFNameIndex, nameIdx) && nameIdx) {
        resolved = SpeciesFromClassFName(OffsetScanner::ResolveFNameToStringA(nameIdx));
    }

    std::lock_guard<std::mutex> lk(s_speciesByClassMtx);
    // Cached even when empty — a class whose name won't resolve now won't
    // resolve on the next bite either, and re-trying per hit is exactly the
    // cost this cache exists to avoid.
    s_speciesByClass[classPtr] = resolved;
    return resolved;
}

// ── Hit cache ───────────────────────────────────────────────────────────

std::mutex                                     s_cacheMtx;
std::unordered_map<uintptr_t, HitRecord>       s_cache;   // victim pawn ptr -> last hit

// Per-player last-seen-alive vitals. Keyed by steam id rather than by pawn
// pointer (unlike the hit cache): this is written by the capture loop,
// which is thinking in players, and read at the death edge, which has the
// steam id in hand. No pointer-reuse hazard either, for the same reason.
struct LiveVitalsEntry {
    float    blood     = 0.f;
    float    bloodPeak = 0.f;
    bool     bleeding  = false;
    uint64_t atTickMs  = 0;
};
std::mutex                                        s_liveVitalsMtx;
std::unordered_map<std::wstring, LiveVitalsEntry> s_liveVitals;

// Logged kills from the server log, keyed by
// victim steam id. Separate map from the hit cache above on purpose: the
// two sources have different keys, different lifetimes, and a death may
// legitimately have one, both, or neither.
struct LoggedKillEntry {
    LoggedKill kill;
    uint64_t   atTickMs = 0;
};
std::mutex                                          s_loggedMtx;
std::unordered_map<std::wstring, LoggedKillEntry>   s_logged;

std::mutex s_statsMtx;
Stats      s_stats;

// A hard ceiling so a pathological session (or a bug in the victim filter)
// can't grow this without bound between sweeps. Well above any plausible
// concurrent-player count — reaching it means something is wrong, so it
// logs rather than silently trimming.
// (the limit is companion.ini [killfeed] max_cache_entries)

uint64_t AttributionWindowMs()
{
    return (uint64_t)ETUM::companion::g_companionCfg.killfeedAttributionWindowMs;
}

uint64_t CacheTtlMs()
{
    // The TTL is deliberately longer than the attribution window: an entry
    // that has aged out of the window is still worth keeping briefly so
    // TakeLastHitter can tell "a hit happened, but too long ago" apart from
    // "no hit was ever recorded", which is the difference between a useful
    // DIAG line and a silent miss when this is being debugged live.
    uint64_t ttl = (uint64_t)ETUM::companion::g_companionCfg.killfeedCacheTtlMs;
    uint64_t win = AttributionWindowMs();
    return ttl > win ? ttl : win + 1000ull;
}

std::wstring KillLogPath()
{
    return ETUM::companion::g_companionCfg.reportsDir + L"\\killfeed.ndjson";
}

// Same append shape as PlayerStore::appendLine — FILE_APPEND_DATA with
// FILE_SHARE_READ, so an admin tailing the file from outside doesn't block
// the server writing to it.
bool AppendLine(const std::wstring& path, const std::string& line)
{
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    std::string data = line + "\n";
    DWORD written = 0;
    bool ok = WriteFile(h, data.c_str(), (DWORD)data.size(), &written, nullptr) != FALSE;
    CloseHandle(h);
    return ok && written == (DWORD)data.size();
}

// Keeps the kill log from growing forever on a long-lived server.
//
// Trims by REWRITING the newest half rather than deleting the file: an
// admin investigating a griefer wants history, and dropping the whole log
// the moment it hits a size limit is the one failure mode that makes this
// feature useless exactly when it matters. Checked on append (a cheap
// GetFileSize) and only actually rewrites when over the cap, which at kill
// frequency is rare.
void TrimKillLogIfOversized()
{
    const uint64_t capBytes = ETUM::companion::g_companionCfg.killfeedLogMaxBytes;
    if (capBytes == 0) return; // 0 = never trim, an explicit operator choice

    const std::wstring path = KillLogPath();

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    bool gotSize = GetFileSizeEx(h, &size) != FALSE;
    CloseHandle(h);
    if (!gotSize || (uint64_t)size.QuadPart <= capBytes) return;

    std::vector<std::string> lines;
    {
        std::ifstream in(path, std::ios::binary);
        if (!in) return;
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) lines.push_back(std::move(line));
        }
    }
    if (lines.size() < 2) return;

    const size_t keepFrom = lines.size() / 2;
    std::string rebuilt;
    for (size_t i = keepFrom; i < lines.size(); ++i) { rebuilt += lines[i]; rebuilt += "\n"; }

    // Temp file + MoveFileExW, same atomic-replace pattern as
    // PlayerStore::overwriteFile — a crash mid-trim must not be able to
    // leave a half-written log.
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out.write(rebuilt.data(), (std::streamsize)rebuilt.size());
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        LOG_WARN("[KillFeed] Kill log trim failed to replace %ls — log left oversized, not truncated.",
            path.c_str());
        return;
    }
    LOG_BASIC("[KillFeed] Kill log exceeded %llu bytes — trimmed to the newest %zu of %zu entries.",
        (unsigned long long)capBytes, lines.size() - keepFrom, lines.size());
}

std::string SerializeDeath(const DeathRecord& r)
{
    std::ostringstream o;
    o << "{"
      << "\"atEpochMs\":" << r.atEpochMs << ","
      << "\"victimSteamId\":\"" << json::JsonEscape(ToNarrow(r.victimSteamId64)) << "\","
      << "\"victimName\":\"" << json::JsonEscape(ToNarrow(r.victimName)) << "\","
      << "\"victimSpecies\":\"" << json::JsonEscape(ToNarrow(r.victimSpecies)) << "\","
      << "\"victimBaseName\":\"" << json::JsonEscape(ToNarrow(r.victimBaseName)) << "\","
      << "\"victimGrowth\":" << r.victimGrowth << ","
      << "\"attributed\":" << (r.attributed ? "true" : "false") << ","
      << "\"killerSteamId\":\"" << json::JsonEscape(ToNarrow(r.killer.steamId64)) << "\","
      << "\"killerName\":\"" << json::JsonEscape(ToNarrow(r.killer.name)) << "\","
      << "\"killerSpecies\":\"" << json::JsonEscape(ToNarrow(r.killer.species)) << "\","
      << "\"killerIsPlayer\":" << (r.killer.isPlayer ? "true" : "false") << ","
      << "\"howDied\":\"" << json::JsonEscape(r.howDied) << "\""
      << "}";
    return o.str();
}

bool ParseDeath(const std::string& line, DeathRecord& out)
{
    // Flat object, no nesting — deliberately, so the project's existing
    // flat wire parser can read it back without pulling in the tree parser.
    json::FlatObject obj;
    if (!json::ParseFlatObject(line, obj)) return false;

    out = DeathRecord{};
    out.atEpochMs        = (uint64_t)json::GetNumber(obj, "atEpochMs", 0.0);
    out.victimSteamId64  = ToWide(json::GetString(obj, "victimSteamId"));
    out.victimName       = ToWide(json::GetString(obj, "victimName"));
    out.victimSpecies    = ToWide(json::GetString(obj, "victimSpecies"));
    out.victimBaseName   = ToWide(json::GetString(obj, "victimBaseName"));
    out.victimGrowth     = json::GetNumber(obj, "victimGrowth", 0.0);
    out.attributed       = json::GetBool(obj, "attributed", false);
    out.killer.steamId64 = ToWide(json::GetString(obj, "killerSteamId"));
    out.killer.name      = ToWide(json::GetString(obj, "killerName"));
    out.killer.species   = ToWide(json::GetString(obj, "killerSpecies"));
    out.killer.isPlayer  = json::GetBool(obj, "killerIsPlayer", false);
    out.howDied          = json::GetString(obj, "howDied");

    // A record with no victim is not usable by anything downstream —
    // treat it as a corrupt line rather than surfacing a blank row.
    return !out.victimSteamId64.empty();
}

} // anonymous namespace

// ── ResolveCombatant ────────────────────────────────────────────────────

bool ResolveCombatant(uintptr_t charPtr, Combatant& out)
{
    out = Combatant{};
    if (!charPtr) return false;
    if (!mem::safeReadBytes(charPtr, 0x10)) return false;   // must at least look like a live UObject

    const auto& off = ETUM::g_cfg.offsets;

    std::wstring steamId = mem::readFStringW(charPtr + off.char_SteamId);
    if (mem::isValidSteamId(steamId)) {
        out.steamId64 = steamId;
        out.isPlayer  = true;
        // Name is NOT read off the pawn. Two reasons, and the second is
        // why this changed:
        //
        //   1. This runs once per bite, server-wide, and an FString read is
        //      the most expensive thing on that path.
        //   2. It didn't work. char_PlayerName defaults to 0x1AE8 and
        //      offsets.ini repeats that value, but the SIBLING field on the
        //      same class (SteamId) had to be corrected from 0xAA8 to 0xAC0
        //      for this build — so the PlayerName offset next to it is
        //      unverified at best, and it came back empty in practice,
        //      which is what made every kill read "Killed by another
        //      player".
        //
        // Names are resolved at the DEATH edge instead, from
        // PlayerStore::PeekDisplayName — the same source the rest of the
        // app uses. That is a file read, which is fine once per death and
        // unthinkable once per hit. It also works for an attacker who has
        // since logged out, which reading their pawn never could.
        // The capture loop already resolved this player's species from the
        // full class path (mod_dino_restore.cpp's s_speciesCache). Reusing
        // it keeps the killfeed's species string identical to the one every
        // other panel shows for the same dino, instead of a second,
        // separately-derived answer that could disagree.
        out.species   = ETUM::dino_restore::GetCachedSpecies(steamId);
        if (out.species.empty()) {
            uintptr_t classPtr = 0;
            if (mem::safeRead(charPtr + off.obj_ClassPrivate, classPtr))
                out.species = SpeciesForClassPtr(classPtr);
        }
        return true;
    }

    // No valid steam id => AI. That is a successful resolve, not a failure:
    // "killed by a wild Deinosuchus" is a real answer and the whole reason
    // this branch exists.
    uintptr_t classPtr = 0;
    if (mem::safeRead(charPtr + off.obj_ClassPrivate, classPtr))
        out.species = SpeciesForClassPtr(classPtr);
    out.isPlayer = false;
    out.name = out.species;   // an AI has no name of its own; its species is its label
    return true;
}

// ── RecordHit ───────────────────────────────────────────────────────────

void RecordHit(uintptr_t victimCharPtr, const std::wstring& victimSteamId64,
               const Combatant& attacker)
{
    if (!victimCharPtr || victimSteamId64.empty()) return;

    const uint64_t now = GetTickCount64();

    HitRecord rec;
    rec.attacker        = attacker;
    rec.victimSteamId64 = victimSteamId64;
    rec.atTickMs        = now;

    size_t sizeAfter = 0;
    {
        std::lock_guard<std::mutex> lk(s_cacheMtx);
        // Last hitter wins — the design doc's own multi-attacker rule. An
        // assignment rather than an insert-if-absent, deliberately.
        s_cache[victimCharPtr] = std::move(rec);
        sizeAfter = s_cache.size();
    }

    {
        std::lock_guard<std::mutex> lk(s_statsMtx);
        ++s_stats.hitsRecorded;
        s_stats.cacheSize = sizeAfter;
    }

    if (sizeAfter > (size_t)ETUM::companion::g_companionCfg.killFeedMaxCacheEntries) {
        // Not trimmed here: this runs on a combat code path and eviction is
        // the heartbeat's job (SweepExpired). Crossing this line means the
        // victim filter in the hook is letting non-players through, which
        // is a bug to see in the log rather than to paper over.
        static uint64_t s_lastWarnMs = 0;
        if (now - s_lastWarnMs > 60000ull) {
            s_lastWarnMs = now;
            LOG_WARN("[KillFeed] Hit cache at %zu entries (> %zu) — expected to stay near the "
                "online-player count. Check that the ApplyDamage hook is still dropping "
                "non-player victims.", sizeAfter, (size_t)ETUM::companion::g_companionCfg.killFeedMaxCacheEntries);
        }
    }
}

void NoteHookEntry()
{
    std::lock_guard<std::mutex> lk(s_statsMtx);
    ++s_stats.hookEntries;
}

void NoteDecodeFailure()
{
    std::lock_guard<std::mutex> lk(s_statsMtx);
    ++s_stats.decodeFailures;
}

void NoteDroppedHit()
{
    std::lock_guard<std::mutex> lk(s_statsMtx);
    ++s_stats.hitsDropped;
}

// ── TakeLastHitter ──────────────────────────────────────────────────────

bool TakeLastHitter(uintptr_t victimCharPtr, const std::wstring& victimSteamId64,
                    HitRecord& out)
{
    {
        std::lock_guard<std::mutex> lk(s_statsMtx);
        ++s_stats.deathsSeen;
    }
    if (!victimCharPtr) return false;

    HitRecord found;
    bool have = false;
    {
        std::lock_guard<std::mutex> lk(s_cacheMtx);
        auto it = s_cache.find(victimCharPtr);
        if (it != s_cache.end()) {
            found = it->second;
            have = true;
            // Erased whether or not it turns out to be usable below. An
            // entry that failed the identity or window check is stale by
            // definition and keeping it would only let it fail again
            // against some later, unrelated death on a reused pointer.
            s_cache.erase(it);
        }
    }
    if (!have) {
        // This path used to return silently, and it is the single
        // most important one to be able to see: "no hit was ever cached"
        // and "a hit was cached and then rejected" produce the same
        // "Unknown cause" with completely different causes behind it.
        //
        // The counters make one line answer the real question. hitsRecorded
        // at 0 with hitsDropped climbing means the hook fires but nothing
        // has hit a PLAYER. Both at 0 means the hook is not firing at all.
        // Both climbing means the hook works and this specific death simply
        // had no attacker — a fall, a bleed, or a damage path that doesn't
        // route through ApplyDamage.
        const Stats st = GetStats();
        LOG_DIAG("[KillFeed] No cached hit on pawn 0x%llX for %ls. "
            "hookEntries=%llu decodeFailures=%llu hitsRecorded=%llu hitsDropped=%llu "
            "cacheSize=%zu deathsSeen=%llu attributed=%llu",
            (unsigned long long)victimCharPtr, victimSteamId64.c_str(),
            (unsigned long long)st.hookEntries, (unsigned long long)st.decodeFailures,
            (unsigned long long)st.hitsRecorded, (unsigned long long)st.hitsDropped,
            st.cacheSize, (unsigned long long)st.deathsSeen,
            (unsigned long long)st.deathsAttributed);
        return false;
    }

    // Pawn-pointer reuse guard. A pointer freed on death can be
    // handed straight back to the next spawn, so an entry cached against
    // player A's pawn can legitimately be sitting on the address that is
    // now player B's. Without this check that becomes "B was killed by
    // whoever last hit A", which is a wrong accusation in an admin-facing
    // tool — the one kind of error worth spending a string compare on.
    if (!victimSteamId64.empty() && found.victimSteamId64 != victimSteamId64) {
        LOG_DIAG("[KillFeed] Cached hit on pawn 0x%llX was for %ls but the death edge is for %ls "
            "— pointer reuse, dropping the attribution.",
            (unsigned long long)victimCharPtr, found.victimSteamId64.c_str(), victimSteamId64.c_str());
        return false;
    }

    const uint64_t age = GetTickCount64() - found.atTickMs;
    if (age > AttributionWindowMs()) {
        LOG_DIAG("[KillFeed] Last hit on %ls was %llums ago (window %llums) — leaving this death "
            "unattributed.", victimSteamId64.c_str(),
            (unsigned long long)age, (unsigned long long)AttributionWindowMs());
        return false;
    }

    out = found;
    {
        std::lock_guard<std::mutex> lk(s_statsMtx);
        ++s_stats.deathsAttributed;
    }
    return true;
}

// ── FormatHowDied ───────────────────────────────────────────────────────

std::wstring ToWideName(const std::string& s) { return ToWide(s); }

std::string ResolvePlayerName(const std::wstring& steamId64)
{
    if (steamId64.empty()) return {};
    // player_data.json's displayName — the same source the companion
    // server's own handlers use. Empty for someone who has never connected
    // far enough to have one recorded.
    std::string name = ETUM::g_playerStore.PeekDisplayName(steamId64);
    if (!name.empty()) return name;
    return ToNarrow(steamId64);   // never leave a row with no label at all
}

std::string FormatHowDied(const HitRecord& hit)
{
    // Delegates to FormatHowDiedFrom so a death worded by the hook and the
    // same death worded from the server log can never come out differently.
    //
    // The player-name lookup happens HERE rather than in the hook: the hit
    // cache carries only a steam id (see ResolveCombatant for why nothing is
    // read off the attacker's pawn), and PeekDisplayName is a file read —
    // fine once per death, unthinkable once per bite.
    Combatant c = hit.attacker;
    if (c.isPlayer) c.name = ToWideName(ResolvePlayerName(c.steamId64));
    return FormatHowDiedFrom(c);
}

// ── Pre-death sampling ──────────────────────────────────────────────────

void NoteLiveVitals(const std::wstring& steamId64, float blood, bool bleeding)
{
    if (steamId64.empty()) return;
    if (!ETUM::companion::g_companionCfg.killfeedEnabled) return;

    std::lock_guard<std::mutex> lk(s_liveVitalsMtx);
    auto& e = s_liveVitals[steamId64];
    e.blood     = blood;
    e.bleeding  = bleeding;
    e.atTickMs  = GetTickCount64();
    // Monotonic within a life; reset when the entry is claimed at death.
    // This is the denominator — see PreDeathVitals for why it is observed
    // rather than assumed.
    if (blood > e.bloodPeak) e.bloodPeak = blood;
}

bool TakePreDeathVitals(const std::wstring& steamId64, PreDeathVitals& out)
{
    out = PreDeathVitals{};
    if (steamId64.empty()) return false;

    LiveVitalsEntry e;
    {
        std::lock_guard<std::mutex> lk(s_liveVitalsMtx);
        auto it = s_liveVitals.find(steamId64);
        if (it == s_liveVitals.end()) return false;
        e = it->second;
        s_liveVitals.erase(it);
    }

    out.have      = true;
    out.blood     = e.blood;
    out.bloodPeak = e.bloodPeak;
    out.bleeding  = e.bleeding;
    out.ageMs     = GetTickCount64() - e.atTickMs;
    return true;
}

// ── InferEnvironmentalCause ─────────────────────────────────────────────

std::string InferEnvironmentalCause(const DeathVitals& v)
{
    const auto& cfg = ETUM::companion::g_companionCfg;
    if (!cfg.killfeedInferEnvironmentalCause) return {};

    // Two thresholds because only two of the four vitals carry a max.
    //
    // Fractions where a max exists: maxHunger is per-dino and growth-scaled
    // (428.467 on a real capture, nowhere near a round number), so any
    // absolute cutoff would mean something quite different on a hatchling
    // than on an adult.
    //
    // An absolute floor where it doesn't: oxygen and blood have no max
    // field in the snapshot. Guessing a denominator for them (maxStamina
    // for oxygen, health for blood — both tempting, since those are the
    // values they match at full) would be inventing a relationship the
    // snapshot doesn't state. A stat that actually killed someone is at or
    // within rounding of zero, so a small floor answers the question
    // without needing a max at all.
    const double pct   = (double)cfg.killfeedDepletionThresholdPct / 100.0;
    const double floorV = (double)cfg.killfeedDepletionFloor;

    // A missing or zero max means the field wasn't read properly on this
    // snapshot, NOT that the stat is empty — dividing by it would make
    // every such death look like starvation. Skipped rather than guessed.
    const bool haveHunger = (v.maxHunger > 0.f);
    const bool haveThirst = (v.maxThirst > 0.f);

    const double hungerFrac = haveHunger ? (double)v.hunger / (double)v.maxHunger : 1.0;
    const double thirstFrac = haveThirst ? (double)v.thirst / (double)v.maxThirst : 1.0;

    const bool drowned    = ((double)v.oxygen <= floorV);
    const bool starved    = haveHunger && hungerFrac <= pct;
    const bool dehydrated = haveThirst && thirstFrac <= pct;

    // Blood, in two strengths. See PreDeathVitals for why the post-mortem
    // reading alone was never going to work.
    //
    // STRONG — the blood value itself says so:
    //   the corpse still reads empty (kept as a belt-and-braces case; if
    //   blood ever does survive death on some path, this catches it), OR
    //   the last reading taken while ALIVE was under blood_critical_pct of
    //   the highest blood ever seen on this dino.
    // The fraction is deliberately looser than the hunger/thirst one: those
    // are read at the moment they mattered, whereas the blood sample can be
    // up to a full poll interval before death, so it catches a dino on its
    // way to zero rather than at zero.
    //
    // WEAK — the dino was actively bleeding at the last live sample and had
    //   lost blood, but not enough to be conclusive on its own. A minor
    //   bleed can be running while something else does the actual killing,
    //   so this ranks BELOW starvation and thirst rather than above them.
    const double bloodPct = (double)cfg.killfeedBloodCriticalPct / 100.0;
    // The peak is only a usable denominator once blood has actually
    // been seen HIGHER than it is now. A dino first sampled while already
    // hurt has peak == current, which makes the ratio a permanent 1.000 and
    // silently disables this whole check — visible in a real log as
    // "blood 2.8 peak 2.8 frac 1.000". Requiring a strictly greater peak
    // makes the check either meaningful or absent, never falsely reassuring.
    const bool haveBloodScale = v.preDeath.have && v.preDeath.bloodPeak > v.preDeath.blood;
    const double bloodFrac = haveBloodScale
        ? (double)v.preDeath.blood / (double)v.preDeath.bloodPeak
        : 1.0;

    const bool strongBled = ((double)v.blood <= floorV)
                         || (haveBloodScale && bloodFrac <= bloodPct);
    const bool weakBled   = v.preDeath.have && v.preDeath.bleeding
                         && v.preDeath.blood < v.preDeath.bloodPeak;

    // Acute causes win over chronic ones when more than one meter is empty.
    // Drowning or bleeding out is what actually ended the life; an empty
    // food or water bar can sit at zero for a long time alongside it
    // without being the thing that did it. The reverse is not true — you
    // don't starve to death with a full stomach — so this ordering can
    // only ever discard the less specific of two true statements.
    if (drowned)    return "Drowned";
    if (strongBled) return "Bled out";

    if (starved && dehydrated) {
        // Both genuinely empty, neither acute. Naming only one would be
        // picking a winner between two equally true statements.
        return "Starved and dehydrated";
    }
    if (starved)    return "Starved to death";
    if (dehydrated) return "Died of thirst";

    // Nothing conclusive, but the dino was bleeding and losing blood at the
    // last look. Better than "Unknown cause", and honest about being the
    // weaker read.
    if (weakBled) return "Bled out";

    LOG_DIAG("[KillFeed] No killer and no depleted vital — recording as \"%hs\". "
        "hunger %.1f/%.1f=%.3f, thirst %.1f/%.1f=%.3f, oxygen %.1f, blood(corpse) %.1f; "
        "pre-death: have=%d blood %.1f peak %.1f frac %.3f bleeding=%d age %llums; "
        "pct=%.3f bloodPct=%.3f floor=%.2f",
        kUnknownCause,
        v.hunger, v.maxHunger, hungerFrac, v.thirst, v.maxThirst, thirstFrac,
        v.oxygen, v.blood,
        (int)v.preDeath.have, v.preDeath.blood, v.preDeath.bloodPeak, bloodFrac,
        (int)v.preDeath.bleeding, (unsigned long long)v.preDeath.ageMs,
        pct, bloodPct, floorV);
    return {};
}

// ── Second source: logged kills ─────────────────────────────────────────

void RecordLoggedKill(const std::wstring& victimSteamId64, const LoggedKill& kill)
{
    if (victimSteamId64.empty()) return;
    if (!ETUM::companion::g_companionCfg.killfeedEnabled) return;

    LoggedKillEntry e;
    e.kill     = kill;
    e.atTickMs = GetTickCount64();

    {
        std::lock_guard<std::mutex> lk(s_loggedMtx);
        // Last one wins. A player can only die once per life, so a second
        // record for the same id means they respawned and died again before
        // the first was claimed — the newer is right either way.
        s_logged[victimSteamId64] = std::move(e);
    }

    LOG_DIAG("[KillFeed] Logged kill filed for %ls — killer='%ls' species='%ls' player=%d",
        victimSteamId64.c_str(), kill.killer.name.c_str(),
        kill.killer.species.c_str(), (int)kill.killer.isPlayer);
}

bool TakeLoggedKill(const std::wstring& victimSteamId64, LoggedKill& out)
{
    if (victimSteamId64.empty()) return false;

    LoggedKillEntry found;
    bool have = false;
    {
        std::lock_guard<std::mutex> lk(s_loggedMtx);
        auto it = s_logged.find(victimSteamId64);
        if (it != s_logged.end()) { found = it->second; have = true; s_logged.erase(it); }
    }
    if (!have) return false;

    const uint64_t age = GetTickCount64() - found.atTickMs;
    if (age > AttributionWindowMs()) {
        LOG_DIAG("[KillFeed] Logged kill for %ls was %llums old (window %llums) — ignoring.",
            victimSteamId64.c_str(), (unsigned long long)age,
            (unsigned long long)AttributionWindowMs());
        return false;
    }

    out = found.kill;
    return true;
}

std::string FormatHowDiedFrom(const Combatant& killer)
{
    const std::string name    = ToNarrow(killer.name);
    const std::string species = ToNarrow(killer.species);

    if (killer.isPlayer) {
        if (!name.empty() && !species.empty()) return "Killed by " + name + " (" + species + ")";
        if (!name.empty())                     return "Killed by " + name;
        return "Killed by another player";
    }
    if (!species.empty()) return "Killed by a wild " + species;
    return "Killed by wildlife";
}

// ── Kill log ────────────────────────────────────────────────────────────

void AppendDeath(const DeathRecord& rec)
{
    // Counts toward the custom "defeat players" task. Before the early returns below,
    // since that task must work even with the kill log switched off.
    if (rec.attributed && rec.killer.isPlayer)
        ETUM::custom_prime::OnPlayerKill(rec.killer.steamId64, rec.victimSteamId64);

    if (!ETUM::companion::g_companionCfg.killfeedEnabled) return;
    if (ETUM::companion::g_companionCfg.reportsDir.empty()) {
        LOG_DIAG("[KillFeed] reportsDir not set — kill log not written for %ls.",
            rec.victimSteamId64.c_str());
        return;
    }

    if (!AppendLine(KillLogPath(), SerializeDeath(rec))) {
        LOG_WARN("[KillFeed] Could not append to %ls — this death is missing from the admin "
            "lookup, but the dino's own record still has it.", KillLogPath().c_str());
        return;
    }
    TrimKillLogIfOversized();
}

std::vector<DeathRecord> QueryDeaths(const std::wstring& steamIdFilter,
                                     QueryRole role, size_t maxRows)
{
    std::vector<DeathRecord> out;
    if (maxRows == 0) return out;

    std::ifstream in(KillLogPath(), std::ios::binary);
    if (!in) return out;   // no kills logged yet is not an error

    // Read every line, then walk BACKWARDS taking matches until maxRows.
    // The whole-file read is acceptable because the log is size-capped
    // (killfeedLogMaxBytes) and this is an admin-triggered, low-frequency
    // path — the same posture FindObjectByShortName takes about its own
    // full GUObjectArray walk.
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines.push_back(std::move(line));
    }

    for (size_t i = lines.size(); i-- > 0 && out.size() < maxRows; ) {
        DeathRecord rec;
        if (!ParseDeath(lines[i], rec)) continue;

        if (!steamIdFilter.empty()) {
            const bool isVictim = (rec.victimSteamId64 == steamIdFilter);
            const bool isKiller = (rec.killer.steamId64 == steamIdFilter);
            switch (role) {
                case QueryRole::Killer: if (!isKiller) continue; break;
                case QueryRole::Victim: if (!isVictim) continue; break;
                case QueryRole::Any:    if (!isKiller && !isVictim) continue; break;
            }
        }
        out.push_back(std::move(rec));
    }
    return out;
}

// ── Maintenance ─────────────────────────────────────────────────────────

void SweepExpired()
{
    const uint64_t now = GetTickCount64();
    const uint64_t ttl = CacheTtlMs();

    size_t removed = 0, sizeAfter = 0;
    {
        std::lock_guard<std::mutex> lk(s_cacheMtx);
        for (auto it = s_cache.begin(); it != s_cache.end(); ) {
            if (now - it->second.atTickMs > ttl) { it = s_cache.erase(it); ++removed; }
            else ++it;
        }
        sizeAfter = s_cache.size();
    }
    if (removed) {
        std::lock_guard<std::mutex> lk(s_statsMtx);
        s_stats.cacheSize = sizeAfter;
    }

    // Logged kills nobody claimed — a kill line for a player whose death
    // edge never arrived (they disconnected, or the server shut down).
    {
        std::lock_guard<std::mutex> lk(s_loggedMtx);
        for (auto it = s_logged.begin(); it != s_logged.end(); ) {
            if (now - it->second.atTickMs > ttl) it = s_logged.erase(it);
            else ++it;
        }
    }

    // Pre-death samples for players who logged out without dying. Given a
    // much longer grace period than the hit cache: this entry is not a
    // fleeting combat fact, it is the running record of one dino's life,
    // and dropping it early would cost the blood peak that calibrates
    // everything. Ten minutes is far longer than any death edge could
    // legitimately lag behind its last live capture.
    const uint64_t kLiveVitalsTtlMs = (uint64_t)ETUM::companion::g_companionCfg.killFeedLiveVitalsTtlMs;   // companion.ini [killfeed] live_vitals_ttl_ms
    {
        std::lock_guard<std::mutex> lk(s_liveVitalsMtx);
        for (auto it = s_liveVitals.begin(); it != s_liveVitals.end(); ) {
            if (now - it->second.atTickMs > kLiveVitalsTtlMs) it = s_liveVitals.erase(it);
            else ++it;
        }
    }
}

Stats GetStats()
{
    std::lock_guard<std::mutex> lk(s_statsMtx);
    return s_stats;
}

} // namespace ETUM::killfeed
