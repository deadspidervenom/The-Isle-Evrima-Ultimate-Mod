// ============================================================
// mod_skin_animation.cpp - see mod_skin_animation.h
//
// Storage and protocol helpers for SkinAnimation, and the animator thread.
// ============================================================
#include <Windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include "mod_skin_animation.h"
#include "mod_dino_skins.h"
#include "mod_ini_reader.h"
#include "mod_json_value.h"
#include "mod_memory.h"
#include "mod_config.h"
#include "mod_companion_config.h"
#include "mod_features.h"
#include "mod_presence.h"
#include "mod_companion_admin.h"
#include "mod_logger.h"

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::companion {

SkinAnimator g_skinAnimator;

bool IsSkinFieldKey(const std::string& key)
{
    for (const char* k : kSkinFieldKeys) if (key == k) return true;
    return false;
}

namespace {
std::string F(float v)
{
    char b[32];
    _snprintf_s(b, sizeof(b), _TRUNCATE, "%.5f", v);
    return b;
}
std::string JsonStr(const std::string& s)   // type ids are fixed ascii, but never emit unescaped data
{
    std::string o = "\"";
    for (char c : s) { if (c == '"' || c == '\\') o += '\\'; if ((unsigned char)c >= 0x20) o += c; }
    return o + "\"";
}
float Clamp01f(double v) { return v < 0.0 ? 0.f : (v > 1.0 ? 1.f : (float)v); }
} // namespace

// ── JSON ────────────────────────────────────────────────────────────────

std::string BuildSkinAnimationJson(const SkinAnimation& anim)
{
    std::string out = "{";
    bool first = true;
    for (const char* key : kSkinFieldKeys) {
        auto it = anim.fields.find(key);
        if (it == anim.fields.end() || !it->second.Active()) continue;
        const FieldAnimation& f = it->second;
        if (!first) out += ",";
        first = false;
        out += "\"" + std::string(key) + "\":{\"type\":" + JsonStr(f.type) +
               ",\"durationMs\":" + std::to_string(f.durationMs) +
               ",\"phaseMs\":" + std::to_string(f.phaseMs) + ",\"colors\":[";
        for (size_t i = 0; i < f.colors.size(); ++i) {
            if (i) out += ",";
            out += "{\"r\":" + F(f.colors[i].r) + ",\"g\":" + F(f.colors[i].g) +
                   ",\"b\":" + F(f.colors[i].b) + ",\"a\":" + F(f.colors[i].a) + "}";
        }
        out += "]}";
    }
    return out + "}";
}

bool ParseSkinAnimationJson(const std::string& text, size_t maxColors, SkinAnimation& out, std::string& err)
{
    out.fields.clear();
    ETUM::json::JsonValue root;
    if (!ETUM::json::Parse(text, root)) { err = "BAD_ANIMATION"; return false; }
    return ParseSkinAnimationNode(root, maxColors, out, err);
}

size_t MaxAnimationColorsFor(const std::wstring& steamId64)
{
    if (g_companionAdmins.IsAdmin(steamId64)) return kAdminMaxColors;
    return std::min<size_t>(std::max<size_t>(g_companionCfg.animatedSkinMaxColors, kMinAnimColors), kAdminMaxColors);
}

bool ParseSkinAnimationNode(const ETUM::json::JsonValue& root, size_t maxColors, SkinAnimation& out, std::string& err)
{
    out.fields.clear();
    if (!root.isObject()) { err = "BAD_ANIMATION"; return false; }

    maxColors = std::min(std::max(maxColors, kMinAnimColors), kAdminMaxColors);
    SkinAnimation result;
    for (const auto& [key, v] : root.objVal) {
        if (!IsSkinFieldKey(key))  { err = "ANIMATION_FIELD"; return false; }
        if (!v.isObject())         { err = "BAD_ANIMATION";   return false; }

        FieldAnimation f;
        f.type = v.str("type", "");
        if (!FindAnimType(f.type)) { err = "ANIMATION_TYPE"; return false; }

        const double dur = v.num("durationMs", 6000.0);
        if (dur < (double)kMinDurationMs || dur > (double)kMaxDurationMs) { err = "ANIMATION_DURATION"; return false; }
        f.durationMs = (uint32_t)dur;
        const double ph = v.num("phaseMs", 0.0);
        f.phaseMs = (ph < 0.0) ? 0u : (uint32_t)((uint64_t)ph % f.durationMs);

        const ETUM::json::JsonValue* arr = v.arr("colors");
        if (!arr || arr->arrVal.size() < kMinAnimColors || arr->arrVal.size() > maxColors) { err = "ANIMATION_COLORS"; return false; }
        for (const auto& c : arr->arrVal) {
            if (!c.isObject()) { err = "BAD_ANIMATION"; return false; }
            AnimColor col;
            col.r = Clamp01f(c.num("r", 0.0)); col.g = Clamp01f(c.num("g", 0.0));
            col.b = Clamp01f(c.num("b", 0.0)); col.a = Clamp01f(c.num("a", 1.0));
            f.colors.push_back(col);
        }
        result.fields[key] = std::move(f);
    }
    out = std::move(result);
    return true;
}

std::string BuildAnimationTypesJson()
{
    size_t n = 0;
    const AnimTypeInfo* t = AnimTypes(n);
    std::string out = "[";
    for (size_t i = 0; i < n; ++i) {
        if (i) out += ",";
        out += "{\"id\":" + JsonStr(t[i].id) + ",\"label\":" + JsonStr(t[i].label) +
               ",\"sharp\":" + (t[i].sharp ? "true" : "false") + "}";
    }
    return out + "]";
}

// ── ini ─────────────────────────────────────────────────────────────────

void ReadSkinAnimationFromIni(const ini::IniReader& r, SkinAnimation& out)
{
    out.fields.clear();
    for (const char* key : kSkinFieldKeys) {
        const std::string k = key;
        const int64_t count = r.getInt("animation", (k + "_Count").c_str(), 0);
        if (count < (int64_t)kMinAnimColors || count > (int64_t)kAdminMaxColors) continue;

        FieldAnimation f;
        f.type = r.getString("animation", (k + "_Type").c_str(), "breathe");
        if (!FindAnimType(f.type)) {
            LOG_WARN("[Companion][Skins] animation for %hs: unknown type '%hs' - field left static", key, f.type.c_str());
            continue;
        }
        f.durationMs = (uint32_t)std::min<int64_t>(std::max<int64_t>(r.getInt("animation", (k + "_DurationMs").c_str(), 6000), kMinDurationMs), kMaxDurationMs);
        f.phaseMs    = (uint32_t)(std::max<int64_t>(r.getInt("animation", (k + "_PhaseMs").c_str(), 0), 0) % f.durationMs);
        for (int64_t i = 1; i <= count; ++i) {
            const std::string p = k + "_C" + std::to_string(i);
            AnimColor c;
            c.r = Clamp01f(r.getFloat("animation", (p + "_R").c_str(), 0.0));
            c.g = Clamp01f(r.getFloat("animation", (p + "_G").c_str(), 0.0));
            c.b = Clamp01f(r.getFloat("animation", (p + "_B").c_str(), 0.0));
            c.a = Clamp01f(r.getFloat("animation", (p + "_A").c_str(), 1.0));
            f.colors.push_back(c);
        }
        out.fields[key] = std::move(f);
    }
}

void WriteSkinAnimationToIni(ini::IniReader& w, const SkinAnimation& anim)
{
    for (const char* key : kSkinFieldKeys) {
        auto it = anim.fields.find(key);
        if (it == anim.fields.end() || !it->second.Active()) continue;
        const std::string k = key;
        const FieldAnimation& f = it->second;
        w.setString("animation", (k + "_Type").c_str(), f.type);
        w.setString("animation", (k + "_DurationMs").c_str(), std::to_string(f.durationMs));
        w.setString("animation", (k + "_PhaseMs").c_str(), std::to_string(f.phaseMs));
        w.setString("animation", (k + "_Count").c_str(), std::to_string(f.colors.size()));
        for (size_t i = 0; i < f.colors.size(); ++i) {
            const std::string p = k + "_C" + std::to_string(i + 1);
            w.setString("animation", (p + "_R").c_str(), F(f.colors[i].r));
            w.setString("animation", (p + "_G").c_str(), F(f.colors[i].g));
            w.setString("animation", (p + "_B").c_str(), F(f.colors[i].b));
            w.setString("animation", (p + "_A").c_str(), F(f.colors[i].a));
        }
    }
}

// ── MySQL columns ───────────────────────────────────────────────────────

std::vector<AnimColumnCell> BuildSkinAnimationColumns(const SkinAnimation& anim)
{
    std::vector<AnimColumnCell> cells;
    auto sq = [](const std::string& s) { return "'" + s + "'"; };   // type ids are fixed ascii - validated against the registry
    for (const char* key : kSkinFieldKeys) {
        auto it = anim.fields.find(key);
        if (it == anim.fields.end() || !it->second.Active()) continue;
        const std::string p = std::string("anim_") + key;
        const FieldAnimation& f = it->second;
        cells.push_back({ p + "_type", "VARCHAR(16)", sq(f.type) });
        cells.push_back({ p + "_duration_ms", "INT", std::to_string(f.durationMs) });
        cells.push_back({ p + "_phase_ms", "INT", std::to_string(f.phaseMs) });
        for (size_t i = 0; i < f.colors.size(); ++i) {
            const std::string c = p + "_c" + std::to_string(i + 1) + "_";
            cells.push_back({ c + "r", "DOUBLE", F(f.colors[i].r) });
            cells.push_back({ c + "g", "DOUBLE", F(f.colors[i].g) });
            cells.push_back({ c + "b", "DOUBLE", F(f.colors[i].b) });
            cells.push_back({ c + "a", "DOUBLE", F(f.colors[i].a) });
        }
    }
    return cells;
}

// Colours arrive one channel at a time, in column order, so a FieldAnimation is rebuilt
// incrementally: coloursis grown to fit and FinishSkinAnimationColumns drops any field that
// ended up with a type but fewer than two colours.
void ApplySkinAnimationColumn(SkinAnimation& anim, const std::string& columnName, const std::string& value)
{
    static const std::string kPfx = "anim_";
    if (columnName.compare(0, kPfx.size(), kPfx) != 0 || value.empty()) return;
    const std::string rest = columnName.substr(kPfx.size());
    for (const char* key : kSkinFieldKeys) {
        const std::string k = std::string(key) + "_";
        if (rest.compare(0, k.size(), k) != 0) continue;
        const std::string what = rest.substr(k.size());
        FieldAnimation& f = anim.fields[key];
        if (what == "type")             f.type = value;
        else if (what == "duration_ms") f.durationMs = (uint32_t)std::strtoul(value.c_str(), nullptr, 10);
        else if (what == "phase_ms")    f.phaseMs = (uint32_t)std::strtoul(value.c_str(), nullptr, 10);
        else if (what.size() >= 4 && what[0] == 'c') {
            const size_t us = what.find('_');
            if (us == std::string::npos || us + 2 != what.size()) return;
            const size_t idx = (size_t)std::strtoul(what.substr(1, us - 1).c_str(), nullptr, 10);
            if (idx < 1 || idx > kAdminMaxColors) return;
            if (f.colors.size() < idx) f.colors.resize(idx);
            const float v = Clamp01f(std::strtod(value.c_str(), nullptr));
            switch (what[us + 1]) {
                case 'r': f.colors[idx - 1].r = v; break;
                case 'g': f.colors[idx - 1].g = v; break;
                case 'b': f.colors[idx - 1].b = v; break;
                case 'a': f.colors[idx - 1].a = v; break;
                default: break;
            }
        }
        return;
    }
}

void FinishSkinAnimationColumns(SkinAnimation& anim)
{
    for (auto it = anim.fields.begin(); it != anim.fields.end(); ) {
        FieldAnimation& f = it->second;
        if (f.durationMs < kMinDurationMs) f.durationMs = kMinDurationMs;
        if (f.durationMs > kMaxDurationMs) f.durationMs = kMaxDurationMs;
        if (!FindAnimType(f.type) || !f.Active()) it = anim.fields.erase(it);
        else ++it;
    }
}

// ── The animator ────────────────────────────────────────────────────────
//
// One small thread. Every skin_animation_interval_ms it walks the online players and, for each one
// who (a) has the animation unlock, (b) has animation switched on, (c) has an animated preset as
// their active skin, and (d) is standing in a pawn the skin was applied to, computes the colour each
// animated field should show right now and writes ONLY the fields whose 8-bit colour changed.
//
// Writes come from this thread, the same posture the heartbeat thread's auto-reapply already has: a
// direct float write, no ProcessEvent. The pawn is re-read from the controller on every pass and
// ApplyFieldToLivePawn re-checks that it is a dinosaur, so a respawn or free-cam switch between two
// passes is caught rather than written through.

struct SkinAnimator::Impl {
    std::thread             th;
    std::atomic<bool>       running{ false };
    std::mutex              cvMtx;
    std::condition_variable cv;
};

namespace {
struct Track {
    uintptr_t                        pawn = 0;
    std::map<std::string, uint32_t>  last;   // field key -> quantised colour last written
};
std::mutex                                  g_trackMtx;
std::unordered_map<std::wstring, Track>     g_tracks;

// Why a player is (not) being animated, logged ONCE when it changes - never per pass, so it can stay
// on. Animator thread only, so no lock. "" = animating. Without this a skin that doesn't move gives no
// clue which of eight conditions failed.
std::unordered_map<std::wstring, std::string> g_lastReason;
std::string g_lastGlobalReason;

void NoteReason(const std::wstring& steam, const std::string& reason, const std::string& extra = std::string())
{
    auto it = g_lastReason.find(steam);
    if (it != g_lastReason.end() && it->second == reason) return;
    g_lastReason[steam] = reason;
    if (reason.empty())
        LOG_BASIC("[SkinAnimator] %ls: animating %hs", steam.c_str(), extra.c_str());
    else
        LOG_BASIC("[SkinAnimator] %ls: not animating - %hs%hs%hs", steam.c_str(), reason.c_str(),
                  extra.empty() ? "" : " ", extra.c_str());
}

void AnimatorTick()
{
    const auto& cfg = g_companionCfg;
    const auto ids = ETUM::g_presence.allSteamIds();
    // Optional (default OFF): skip the pass while only one player is online. It saves almost nothing - a
    // lone player still sees their own dino - and made a skin look broken when testing alone.
    if (cfg.skinAnimationNeedOtherPlayers && ids.size() < 2) {
        if (g_lastGlobalReason != "alone") {
            g_lastGlobalReason = "alone";
            LOG_BASIC("[SkinAnimator] idle: skin_animation_need_other_players is on and only %zu player(s) online", ids.size());
        }
        return;
    }
    g_lastGlobalReason.clear();

    const uint64_t now = GetTickCount64();
    size_t active = 0;
    for (const auto& steam : ids) {
        const PlayerSkinsState state = g_playerSkins.GetOrLoad(steam);
        if (!HasAnimatedSkinsAccess(steam, state)) { NoteReason(steam, "animated skins not unlocked"); continue; }
        if (!state.animationEnabled)               { NoteReason(steam, "the player switched animation off"); continue; }
        if (!state.activeSkin.hasActive) { NoteReason(steam, "no skin applied"); continue; }

        // The animation to play: an owned PRESET's, or the active CUSTOM slot's (player-made).
        std::optional<SkinPresetRecord> preset;
        const SkinAnimation* animation = nullptr;
        std::string skinLabel;
        if (state.activeSkin.type == "preset") {
            if (std::find(state.ownedPresetFileNames.begin(), state.ownedPresetFileNames.end(), state.activeSkin.presetId)
                == state.ownedPresetFileNames.end()) { NoteReason(steam, "applied preset isn't in their owned list", state.activeSkin.presetId); continue; }
            preset = g_skinPresets.FindByFileName(state.activeSkin.presetId);
            if (!preset.has_value())       { NoteReason(steam, "applied preset not found in the registry", state.activeSkin.presetId); continue; }
            if (preset->animation.Empty()) { NoteReason(steam, "applied preset has no animation", state.activeSkin.presetId); continue; }
            animation = &preset->animation;
            skinLabel = state.activeSkin.presetId;
        } else if (state.activeSkin.type == "custom") {
            const int32_t idx = state.activeSkin.slotIndex;
            if (idx < 0 || (size_t)idx >= state.customSlots.size() || !state.customSlots[idx].saved) { NoteReason(steam, "applied custom slot isn't saved"); continue; }
            if (state.customSlots[idx].animation.Empty()) { NoteReason(steam, "applied custom slot has no animation", "slot " + std::to_string(idx)); continue; }
            animation = &state.customSlots[idx].animation;
            skinLabel = "custom slot " + std::to_string(idx);
        } else { NoteReason(steam, "unknown skin type applied"); continue; }

        const auto rec = ETUM::g_presence.findBySteamId(steam);
        if (!rec.has_value() || !rec->controllerAddr) { NoteReason(steam, "no controller (player not fully in the world)"); continue; }
        uintptr_t pawn = 0;
        mem::safeRead(rec->controllerAddr + ETUM::g_cfg.offsets.ctrl_Pawn, pawn);
        if (!pawn) { NoteReason(steam, "no live dino"); continue; }

        std::map<std::string, uint32_t> last;
        {
            std::lock_guard<std::mutex> lk(g_trackMtx);
            auto it = g_tracks.find(steam);
            if (it == g_tracks.end() || it->second.pawn != pawn) {
                NoteReason(steam, "this dino wasn't given the skin by apply/auto-reapply - apply it again");
                continue;   // not a pawn we applied the skin to
            }
            last = it->second.last;
        }
        if (cfg.skinAnimationMaxActive && active >= cfg.skinAnimationMaxActive) { NoteReason(steam, "over skin_animation_max_active"); continue; }
        ++active;
        NoteReason(steam, "", skinLabel + " (" + std::to_string(animation->fields.size()) + " field(s))");

        std::vector<std::pair<std::string, AnimColor>> writes;
        for (const auto& [key, f] : animation->fields) {
            if (!f.Active()) continue;
            const AnimColor c = EvaluateFieldAnimation(f, now);
            const uint32_t q = QuantizeColor(c);
            auto lt = last.find(key);
            if (lt != last.end() && lt->second == q) continue;   // nothing a client could see changed
            writes.emplace_back(key, c);
            last[key] = q;
        }
        if (writes.empty()) continue;

        bool ok = true;
        for (const auto& [key, c] : writes) {
            std::string err;
            if (!ApplyFieldToLivePawn(pawn, key, c.r, c.g, c.b, c.a, err)) {
                ok = false;
                NoteReason(steam, "write failed", key + ": " + err);
                break;
            }
        }
        std::lock_guard<std::mutex> lk(g_trackMtx);
        auto it = g_tracks.find(steam);
        if (it == g_tracks.end()) continue;
        if (ok) it->second.last = std::move(last);
        else    g_tracks.erase(it);   // pawn went away or isn't a dinosaur any more - stop until a skin is applied again
    }

    // forget players who left, so a returning player starts from a clean track
    for (auto it = g_lastReason.begin(); it != g_lastReason.end(); ) {
        if (std::find(ids.begin(), ids.end(), it->first) == ids.end()) it = g_lastReason.erase(it);
        else ++it;
    }
    std::lock_guard<std::mutex> lk(g_trackMtx);
    for (auto it = g_tracks.begin(); it != g_tracks.end(); ) {
        if (std::find(ids.begin(), ids.end(), it->first) == ids.end()) it = g_tracks.erase(it);
        else ++it;
    }
}
} // namespace

bool HasAnimatedSkinsAccess(const std::wstring& steamId64, const PlayerSkinsState& state)
{
    return state.animatedSkinsUnlocked || g_companionAdmins.IsAdmin(steamId64);
}

void SkinAnimatorNoteApplied(const std::wstring& steamId64, uintptr_t pawnAddr)
{
    std::lock_guard<std::mutex> lk(g_trackMtx);
    Track& t = g_tracks[steamId64];
    t.pawn = pawnAddr;
    t.last.clear();   // a fresh static apply overwrote every field: write the animated ones again on the next pass
}

void SkinAnimator::start()
{
    if (m_impl) return;
    LOG_BASIC("[SkinAnimator] started: every %u ms, max %u animated at once, skip-when-alone %hs",
        (unsigned)g_companionCfg.skinAnimationIntervalMs, (unsigned)g_companionCfg.skinAnimationMaxActive,
        g_companionCfg.skinAnimationNeedOtherPlayers ? "on" : "off");
    m_impl = new Impl();
    m_impl->running = true;
    m_impl->th = std::thread(&SkinAnimator::threadFunc, this);
}

void SkinAnimator::stop()
{
    if (!m_impl) return;
    {
        std::lock_guard<std::mutex> lk(m_impl->cvMtx);
        m_impl->running = false;
    }
    m_impl->cv.notify_all();
    if (m_impl->th.joinable()) m_impl->th.join();
    delete m_impl;
    m_impl = nullptr;
}

void SkinAnimator::threadFunc()
{
    while (m_impl->running) {
        const uint32_t interval = std::min<uint32_t>(std::max<uint32_t>(g_companionCfg.skinAnimationIntervalMs, 30), 5000);
        {
            std::unique_lock<std::mutex> lk(m_impl->cvMtx);
            m_impl->cv.wait_for(lk, std::chrono::milliseconds(interval), [this] { return !m_impl->running.load(); });
        }
        if (!m_impl->running) break;
        if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::AnimatedSkins)) continue;
        AnimatorTick();
    }
}

} // namespace ETUM::companion
