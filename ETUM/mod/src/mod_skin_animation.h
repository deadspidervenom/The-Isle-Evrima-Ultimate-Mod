#pragma once
// ============================================================
// mod_skin_animation.h
//
// Animated skins. A preset can give each of the 10 colourable fields (bodyColor,
// flankColor, ...) its OWN animation: a type ("breathe", "fade", ...), a loop
// length, an optional phase offset, and 2..N colours the animation moves through.
// Fields without an animation stay the static colour the preset already carries.
//
// This header is the data model + the pure maths (no engine, no I/O), so it can be
// compiled and tested on its own. The animator thread, the ini / JSON / MySQL
// storage and the live-pawn writes are in mod_skin_animation.cpp / mod_dino_skins.*.
//
// How it reaches the game: exactly like a static skin - a direct float write into the
// pawn's FCustomizerDataBase colour block, no ProcessEvent.
// Every write replicates to every client that can see the dino, so the animator writes
// ONLY the animated fields, skips a write when nothing changed by a visible 8-bit step,
// and runs at a low, configurable rate (see skin_animation_* in companion.ini).
//
// Settled spec:
//   - each colourable field can get its own animation;
//   - an animation is 2-5 colours for a player-made skin (admin-made: no limit - see
//     kAdminMaxColors, which is a safety bound rather than a design limit);
//   - types range from smooth transitions to sharp ones.
// ============================================================
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// Forward declarations, BEFORE namespace ETUM::companion: the parse-from-node function below names
// ETUM::json::JsonValue, and they must be visible where it is first used (declaring them further down,
// after the function, is what broke the build).
namespace ETUM::json { struct JsonValue; }

namespace ETUM::companion {

struct AnimColor {
    float r = 0.f, g = 0.f, b = 0.f, a = 1.f;
};

// One field's animation. Fewer than 2 colours means "not animated".
struct FieldAnimation {
    std::string            type = "breathe";   // key in kAnimTypes below
    uint32_t               durationMs = 6000;  // one full loop
    uint32_t               phaseMs = 0;        // start offset, so fields can run out of step
    std::vector<AnimColor> colors;
    bool Active() const { return colors.size() >= 2; }
};

// Keyed by the colour field's JSON key (SkinColors / customizer: "maleDisplayColor",
// "markingsColor", "bodyColor", "flankColor", "underbellyColor", "teethColor",
// "mouthColor", "clawsColor", "detail1Color", "eyesColor").
struct SkinAnimation {
    std::map<std::string, FieldAnimation> fields;
    bool Empty() const {
        for (const auto& [k, f] : fields) if (f.Active()) return false;
        return true;
    }
};

// Bounds. kMin/kMaxPlayerColors are the player-made limits (companion.ini can lower the
// max; the min is fixed at 2 - one colour is just a static skin). kAdminMaxColors only
// bounds parsing of an admin-authored preset so a typo can't allocate without end.
// These are plain variables: companion.ini [skins] animation_* sets them at startup
// (the values here are the defaults).
inline size_t   kMinAnimColors     = 2;
inline size_t   kAdminMaxColors    = 32;
inline uint32_t kMinDurationMs     = 500;
inline uint32_t kMaxDurationMs     = 600000;

// ── Pure maths ──────────────────────────────────────────────────────────

namespace anim_detail {
inline float Clamp01(float x) { return x < 0.f ? 0.f : (x > 1.f ? 1.f : x); }
inline float EaseCos(float x)   { x = Clamp01(x); return 0.5f - 0.5f * std::cos(3.14159265358979f * x); } // slow-fast-slow
inline float EaseOut(float x)   { x = Clamp01(x); return 1.f - (1.f - x) * (1.f - x); }                    // fast then settling
inline float Smooth(float x)    { x = Clamp01(x); return x * x * (3.f - 2.f * x); }                          // smoothstep

// Deterministic "randomness" for flicker / twinkle: a pure function of (cell, seed), so the server and the
// app's preview produce the SAME flicker, and the loop repeats exactly (cell indices wrap at the loop end).
// Integer maths on purpose - identical in C++ and C#, no platform differences.
inline uint32_t Hash32(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
    return x;
}
inline float Hash01(uint32_t cell, uint32_t seed) { return (float)(Hash32(cell * 0x9E3779B1U + seed) >> 8) / 16777216.0f; }

inline void RgbToHsv(float r, float g, float b, float& h, float& s, float& v)
{
    const float mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b)), d = mx - mn;
    v = mx;
    s = mx <= 0.f ? 0.f : d / mx;
    if (d <= 0.f) { h = 0.f; return; }
    if (mx == r)      h = std::fmod((g - b) / d, 6.f);
    else if (mx == g) h = (b - r) / d + 2.f;
    else              h = (r - g) / d + 4.f;
    h /= 6.f;
    if (h < 0.f) h += 1.f;
}
inline AnimColor HsvToRgb(float h, float s, float v)
{
    h = h - std::floor(h);
    const float c = v * s, x = c * (1.f - std::fabs(std::fmod(h * 6.f, 2.f) - 1.f)), m = v - c;
    float r = 0, g = 0, b = 0;
    const int sector = (int)(h * 6.f);
    switch (sector) {
        case 0: r = c; g = x; break;
        case 1: r = x; g = c; break;
        case 2: g = c; b = x; break;
        case 3: g = x; b = c; break;
        case 4: r = x; b = c; break;
        default: r = c; b = x; break;
    }
    AnimColor o; o.r = r + m; o.g = g + m; o.b = b + m; o.a = 1.f;
    return o;
}
inline AnimColor Lerp(const AnimColor& a, const AnimColor& b, float t)
{
    AnimColor o;
    o.r = a.r + (b.r - a.r) * t;
    o.g = a.g + (b.g - a.g) * t;
    o.b = a.b + (b.b - a.b) * t;
    o.a = a.a + (b.a - a.a) * t;
    return o;
}
} // namespace anim_detail

// t in [0,1) = position in the loop; c has >= 2 colours.
using AnimFn = AnimColor (*)(const std::vector<AnimColor>& c, float t);

// fade: linear crossfade c0 -> c1 -> ... -> c(n-1) -> back to c0. Smooth, constant speed.
inline AnimColor AnimFade(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    const float pos = t * (float)n;               // n legs, the last wraps to c0
    const size_t leg = std::min((size_t)pos, n - 1);
    return anim_detail::Lerp(c[leg], c[(leg + 1) % n], pos - (float)leg);
}

// sway: like fade, but every leg eases in and out, so it lingers on each colour and
// drifts between them. Smooth, softer than fade.
inline AnimColor AnimSway(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    const float pos = t * (float)n;
    const size_t leg = std::min((size_t)pos, n - 1);
    return anim_detail::Lerp(c[leg], c[(leg + 1) % n], anim_detail::EaseCos(pos - (float)leg));
}

// breathe: a breath - c0 -> c1 -> ... -> c(n-1) and back down again (ping-pong, no wrap
// jump), each leg eased, with a short rest at the top and bottom of the breath.
inline AnimColor AnimBreathe(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    const size_t legs = 2 * (n - 1);              // up (n-1) then down (n-1)
    const float pos = t * (float)legs;
    size_t leg = std::min((size_t)pos, legs - 1);
    float x = pos - (float)leg;
    // hold at each end of a leg (10% either side), ease across the middle 80%
    x = anim_detail::Clamp01((x - 0.1f) / 0.8f);
    const float e = anim_detail::EaseCos(x);
    const size_t from = (leg < n - 1) ? leg : (legs - leg);
    const size_t to   = (leg < n - 1) ? leg + 1 : (legs - leg) - 1;
    return anim_detail::Lerp(c[from], c[to], e);
}

// pulse: a heartbeat. c0 is the resting colour; the loop has (n-1) beats, beat k flashing
// to c(k+1): a fast rise, then a slow settle back to c0.
inline AnimColor AnimPulse(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    const size_t beats = n - 1;
    const float pos = t * (float)beats;
    const size_t k = std::min((size_t)pos, beats - 1);
    const float x = pos - (float)k;
    float amt;
    if (x < 0.15f) amt = anim_detail::EaseOut(x / 0.15f);           // attack
    else           amt = 1.f - anim_detail::EaseCos((x - 0.15f) / 0.85f); // decay
    return anim_detail::Lerp(c[0], c[k + 1], amt);
}

// step: hard cuts, equal time on each colour, no blending. Sharp.
inline AnimColor AnimStep(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    return c[std::min((size_t)(t * (float)n), n - 1)];
}

// blink: sits on c0 for most of the loop, then snaps to each other colour in turn for a
// brief moment and snaps back. Sharp.
inline AnimColor AnimBlink(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    if (t < 0.7f) return c[0];
    const float x = (t - 0.7f) / 0.3f;                              // 0..1 across the blink window
    const size_t k = 1 + std::min((size_t)(x * (float)(n - 1)), n - 2);
    return c[k];
}

// heartbeat: lub-dub. c0 rests; each beat is a strong flash then a softer one, then a pause. The loop has
// (n-1) heartbeats, beat k flashing to c(k+1).
inline AnimColor AnimHeartbeat(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    const size_t beats = n - 1;
    const float pos = t * (float)beats;
    const size_t k = std::min((size_t)pos, beats - 1);
    const float x = pos - (float)k;
    auto bump = [](float y) { const float s = std::sin(3.14159265358979f * anim_detail::Clamp01(y)); return s * s; };
    float amt = 0.f;
    if (x < 0.18f)      amt = bump(x / 0.18f);
    else if (x < 0.36f) amt = 0.65f * bump((x - 0.18f) / 0.18f);
    return anim_detail::Lerp(c[0], c[k + 1], amt);
}

// bounce: ping-pong through the colours at constant speed - breathe without the easing or the rests.
inline AnimColor AnimBounce(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    const size_t legs = 2 * (n - 1);
    const float pos = t * (float)legs;
    const size_t leg = std::min((size_t)pos, legs - 1);
    const float x = pos - (float)leg;
    const size_t from = (leg < n - 1) ? leg : (legs - leg);
    const size_t to   = (leg < n - 1) ? leg + 1 : (legs - leg) - 1;
    return anim_detail::Lerp(c[from], c[to], x);
}

// ramp: climbs steadily c0 -> c(n-1), then snaps back to c0 (a sawtooth). Sharp at the reset.
inline AnimColor AnimRamp(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    const float pos = t * (float)(n - 1);
    const size_t leg = std::min((size_t)pos, n - 2);
    return anim_detail::Lerp(c[leg], c[leg + 1], pos - (float)leg);
}

// strobe: rapid hard flashes cycling through the colours, kStrobeRepeats times per loop. Sharp.
constexpr size_t kStrobeRepeats = 6;
inline AnimColor AnimStrobe(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    return c[((size_t)(t * (float)(n * kStrobeRepeats))) % n];
}

// flicker: wanders erratically between the colours, like a flame. 24 random targets per loop, smoothly
// joined, wrapping so the loop repeats seamlessly. A shorter loop flickers faster.
constexpr uint32_t kFlickerCells = 24;
inline AnimColor AnimFlicker(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    const float pos = t * (float)kFlickerCells;
    const uint32_t i = std::min((uint32_t)pos, kFlickerCells - 1);
    const float v = anim_detail::Hash01(i, 101u) + (anim_detail::Hash01((i + 1) % kFlickerCells, 101u) - anim_detail::Hash01(i, 101u)) * anim_detail::Smooth(pos - (float)i);
    const float p = anim_detail::Clamp01(v) * (float)(n - 1);
    const size_t leg = std::min((size_t)p, n - 2);
    return anim_detail::Lerp(c[leg], c[leg + 1], p - (float)leg);
}

// twinkle: rests on c0, with brief random sparkles of the other colours. 32 slots per loop, about a
// third of them sparkle. Sharp.
constexpr uint32_t kTwinkleCells = 32;
inline AnimColor AnimTwinkle(const std::vector<AnimColor>& c, float t)
{
    const size_t n = c.size();
    const float pos = t * (float)kTwinkleCells;
    const uint32_t i = std::min((uint32_t)pos, kTwinkleCells - 1);
    const float x = pos - (float)i;
    if (anim_detail::Hash01(i, 7u) < 0.33f && x > 0.2f && x < 0.8f) {
        const size_t k = 1 + std::min((size_t)(anim_detail::Hash01(i, 13u) * (float)(n - 1)), n - 2);
        return c[k];
    }
    return c[0];
}

// spectrum: rotates the FIRST colour's hue once round the colour wheel per loop. It keeps that colour's
// strength (saturation and brightness, floored so a grey or near-black first colour still shows colour);
// the other colours are not used.
inline AnimColor AnimSpectrum(const std::vector<AnimColor>& c, float t)
{
    float h, s, v;
    anim_detail::RgbToHsv(c[0].r, c[0].g, c[0].b, h, s, v);
    return anim_detail::HsvToRgb(h + t, std::max(s, 0.55f), std::max(v, 0.4f));
}

struct AnimTypeInfo {
    const char* id;
    const char* label;
    bool        sharp;     // true = hard cuts (needs a short update interval to look right)
    AnimFn      fn;
};

inline const AnimTypeInfo* AnimTypes(size_t& count)
{
    static const AnimTypeInfo kTypes[] = {
        { "fade",    "Fade",    false, &AnimFade    },
        { "sway",    "Sway",    false, &AnimSway    },
        { "breathe", "Breathe", false, &AnimBreathe },
        { "pulse",   "Pulse",   false, &AnimPulse   },
        { "step",    "Step",    true,  &AnimStep    },
        { "blink",   "Blink",   true,  &AnimBlink   },
        // added (more variety)
        { "heartbeat", "Heartbeat", false, &AnimHeartbeat },
        { "bounce",    "Bounce",    false, &AnimBounce    },
        { "flicker",   "Flicker",   false, &AnimFlicker   },
        { "spectrum",  "Spectrum",  false, &AnimSpectrum  },
        { "ramp",      "Ramp",      true,  &AnimRamp      },
        { "strobe",    "Strobe",    true,  &AnimStrobe    },
        { "twinkle",   "Twinkle",   true,  &AnimTwinkle   },
    };
    count = sizeof(kTypes) / sizeof(kTypes[0]);
    return kTypes;
}

inline const AnimTypeInfo* FindAnimType(const std::string& id)
{
    size_t n = 0;
    const AnimTypeInfo* t = AnimTypes(n);
    for (size_t i = 0; i < n; ++i) if (id == t[i].id) return &t[i];
    return nullptr;
}

// The colour a field should show at wall-clock time nowMs. Stateless: the phase is derived
// from the clock, so there is nothing to keep per player and every server restart / respawn
// lands in the right place in the loop.
inline AnimColor EvaluateFieldAnimation(const FieldAnimation& f, uint64_t nowMs)
{
    if (!f.Active()) return f.colors.empty() ? AnimColor{} : f.colors[0];
    const AnimTypeInfo* t = FindAnimType(f.type);
    const uint32_t dur = std::max<uint32_t>(f.durationMs, 1);
    const float x = (float)((nowMs + (uint64_t)f.phaseMs) % dur) / (float)dur;
    return (t ? t->fn : &AnimFade)(f.colors, x);
}

// 0..255 per channel IN sRGB (perceptual) terms - what a viewer could possibly tell apart. The animator
// skips a write when every animated field's quantised value is unchanged from the last one it wrote.
//
// This must be perceptual, not linear. The values written to the dino are LINEAR floats, and a linear
// step of 1/255 is huge in dark colours (it is about 13/255 in sRGB), so a threshold in linear terms held
// dark fades back and then released them in visible jumps - the "rough" look. In sRGB terms the threshold
// is one step a viewer can't see, wherever in the range the colour is.
inline float LinearToSrgb(float v)
{
    v = anim_detail::Clamp01(v);
    return v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}

inline uint32_t QuantizeColor(const AnimColor& c)
{
    auto q = [](float v) { return (uint32_t)(LinearToSrgb(v) * 255.f + 0.5f); };
    return (q(c.r) << 24) | (q(c.g) << 16) | (q(c.b) << 8) | q(c.a);
}

// ── Storage / protocol helpers (mod_skin_animation.cpp) ─────────────────────

// The 10 colourable fields, by JSON key - same names as SkinColors / the customizer.
constexpr const char* kSkinFieldKeys[10] = {
    "maleDisplayColor", "markingsColor", "bodyColor", "flankColor", "underbellyColor",
    "teethColor", "mouthColor", "clawsColor", "detail1Color", "eyesColor" };
bool IsSkinFieldKey(const std::string& key);

// {"bodyColor":{"type":"breathe","durationMs":6000,"phaseMs":0,"colors":[{"r":..,"g":..,"b":..,"a":..},..]}, ...}
// Only fields that are Active() are written; an empty animation is "{}".
std::string BuildSkinAnimationJson(const SkinAnimation& anim);

// Validating parse of the same shape (the app -> server direction carries it as a string field,
// "animationJson"). maxColors: kAdminMaxColors for an admin-authored preset, the companion.ini
// animated_skin_max_colors for a player-made one. On failure returns false and sets err to a
// short machine-readable reason (BAD_ANIMATION, ANIMATION_TYPE, ANIMATION_COLORS, ANIMATION_DURATION,
// ANIMATION_FIELD) - nothing is partially applied.
bool ParseSkinAnimationJson(const std::string& text, size_t maxColors, SkinAnimation& out, std::string& err);
// Same, from an already-parsed value (a custom slot's "animation" object inside the saved skins state).
bool ParseSkinAnimationNode(const ETUM::json::JsonValue& root, size_t maxColors, SkinAnimation& out, std::string& err);

// Most colours one animation may have for this player: the safety bound for admins (no design limit),
// companion.ini's animated_skin_max_colors (default 5, clamped 2..32) for everyone else. Applies to
// PLAYER-made animations (custom slots); admin-authored presets are always held only to the safety bound.
size_t MaxAnimationColorsFor(const std::wstring& steamId64);

// [{"id":"fade","label":"Fade","sharp":false},...] - sent with the preset list so the app never
// hard-codes the type list.
std::string BuildAnimationTypesJson();

// Preset ini storage: a separate [animation] section, keys "<field>_Type", "_DurationMs",
// "_PhaseMs", "_Count", "_C<i>_R/_G/_B/_A".
} // namespace ETUM::companion

namespace ETUM::ini { class IniReader; }
namespace ETUM::companion {
void ReadSkinAnimationFromIni(const ini::IniReader& r, SkinAnimation& out);
void WriteSkinAnimationToIni(ini::IniReader& w, const SkinAnimation& anim);

// MySQL storage: columns on the preset row, added on demand - anim_<field>_type,
// anim_<field>_duration_ms, anim_<field>_phase_ms, anim_<field>_c<i>_<r|g|b|a> (i from 1).
// Build the cells for one preset, and rebuild an animation from a row's anim_* columns.
struct AnimColumnCell { std::string name, type, sql; };
std::vector<AnimColumnCell> BuildSkinAnimationColumns(const SkinAnimation& anim);
void ApplySkinAnimationColumn(SkinAnimation& anim, const std::string& columnName, const std::string& value);
void FinishSkinAnimationColumns(SkinAnimation& anim);   // drops half-read fields

// ── The animator ────────────────────────────────────────────────────────

// Tells the animator which pawn a skin was last applied to for this player. It only ever
// animates a pawn it has been told about, so a dino that spawned without the skin applied
// (reapply-on-respawn off, a fresh pawn, admin free-cam) is never touched.
void SkinAnimatorNoteApplied(const std::wstring& steamId64, uintptr_t pawnAddr);

// Whether this player may animate: they bought the unlock, or they are an admin (admins author the
// animations and have no colour limit, so they shouldn't need to buy a preview of their own work).
struct PlayerSkinsState;
bool HasAnimatedSkinsAccess(const std::wstring& steamId64, const PlayerSkinsState& state);

class SkinAnimator {
public:
    void start();
    void stop();
    ~SkinAnimator() { stop(); }
private:
    void threadFunc();
    struct Impl;
    Impl* m_impl = nullptr;
};
extern SkinAnimator g_skinAnimator;

} // namespace ETUM::companion
