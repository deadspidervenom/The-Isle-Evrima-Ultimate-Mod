// ============================================================
// PURPOSE: mod_dino_skins.h implementation. See that file's own header
//          comment for the full design rationale.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <cstdlib> // strtoll — ScanDbTable parsing the price column back out
#include <cstring> // _stricmp — Transfer name normalisation

#include "mod_dino_skins.h"
#include "mod_offset_scanner.h"   // [Admin free-cam crash] OffsetScanner::ClassifyPawn
#include "mod_ini_reader.h"
#include "mod_json_value.h"
#include "mod_memory.h"
#include "mod_config.h"
#include "mod_companion_config.h"
#include "mod_player_store.h"
#include "mod_logger.h"
#include "mod_mysql_wide.h" // anim_* columns on the preset tables
#include "mod_features.h" // FeatureId::MySQLMirroring

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::companion {

SkinPresetRegistry g_skinPresets;
PlayerSkinsCache    g_playerSkins;

// ── Small shared helpers (colors <-> ini / JSON) ─────────────────────────

namespace {

using dino_restore::LinearColorSnap;

struct ColorField {
    const char* jsonKey;   // e.g. "maleDisplayColor" — wire/skins.json field name
    const char* iniPrefix; // e.g. "MaleDisplayColor" — ini key prefix ("<prefix>_R" etc.)
    uintptr_t   custOffset; // off::cust::* struct-relative offset (see mod_dino_restore.h)
    LinearColorSnap SkinColors::* member;
};

namespace off = ETUM::dino_restore::off;

// Single source of truth for "what are the 10 fields and where do they
// live" — every function below (ini read/write, JSON read/write, live
// apply, distance, share codes) iterates this table instead of
// hand-repeating all 10 names several times over.
const ColorField kFields[10] = {
    { "maleDisplayColor", "MaleDisplayColor", off::cust::MaleDisplayColor, &SkinColors::maleDisplayColor },
    { "markingsColor",    "MarkingsColor",    off::cust::MarkingsColor,    &SkinColors::markingsColor },
    { "bodyColor",        "BodyColor",        off::cust::BodyColor,        &SkinColors::bodyColor },
    { "flankColor",       "FlankColor",       off::cust::FlankColor,       &SkinColors::flankColor },
    { "underbellyColor",  "UnderbellyColor",  off::cust::UnderbellyColor,  &SkinColors::underbellyColor },
    { "teethColor",       "TeethColor",       off::cust::TeethColor,       &SkinColors::teethColor },
    { "mouthColor",       "MouthColor",       off::cust::MouthColor,       &SkinColors::mouthColor },
    { "clawsColor",       "ClawsColor",       off::cust::ClawsColor,       &SkinColors::clawsColor },
    { "detail1Color",     "Detail1Color",     off::cust::Detail1Color,     &SkinColors::detail1Color },
    { "eyesColor",        "EyesColor",        off::cust::EyesColor,        &SkinColors::eyesColor },
};

std::string BuildColorJson(const LinearColorSnap& c)
{
    return "{\"r\":" + std::to_string(c.r) + ",\"g\":" + std::to_string(c.g) +
        ",\"b\":" + std::to_string(c.b) + ",\"a\":" + std::to_string(c.a) + "}";
}

LinearColorSnap ReadColorJson(const ETUM::json::JsonValue* v)
{
    LinearColorSnap c;
    if (!v) return c;
    c.r = (float)v->num("r"); c.g = (float)v->num("g");
    c.b = (float)v->num("b"); c.a = (float)v->num("a", 1.0);
    return c;
}

// Traced every
// write path in this file: ApplyColorsToLivePawn does a straight,
// unconditional float-for-float memory write with no black-specific branch
// anywhere (see its own body, below), and handleApplySkin/
// handleAdminGrantCreatorSkin report success unconditionally too — nothing
// IN THIS MOD special-cases black. That the report is scoped to exactly
// Markings/Body/Flank/Underbelly and not the other 6 fields (Male Display,
// Teeth, Mouth, Claws, Detail1, Eyes) is itself the strongest evidence this
// is an ENGINE-side convention, not ours: those 4 are the pattern/mask-
// multiplied regions, and a value of exactly FLinearColor(0,0,0) feeding a
// multiply is a common engine idiom for "unset — fall back to default,"
// not "render literally black." It also matches this codebase's OWN
// independent convention for the same struct: SkinColors default-
// constructs to all-zero, and IsPaletteConfigured (above) already treats
// an all-zero record as "nothing configured," not "configured to black" —
// the engine most plausibly does the same at the point that actually
// consumes these 4 fields. Not fixable on our end since we don't own that
// shader/consuming code, so this ships the project's own proposed
// workaround: a genuinely solid-black request never round-trips as
// literal (0,0,0) on these 4 fields — nudged to (1,1,1)/255, visually
// indistinguishable from black, but no longer equal to whatever sentinel
// the engine is checking for.
//
// Applied here, at the two points EVERY SkinColors value in the mod is
// ever produced from persisted or client-supplied data (an ini read for
// presets/affiliates, or a JSON parse for custom skins/affiliate edits —
// see this file's and mod_companion_affiliates.cpp's own callers) — so
// this heals existing black presets/affiliates/custom skins the next time
// they're loaded, not just newly-saved ones. No separate migration step
// needed, and it also IS the "change the default from 000000 to 010101"
// half of the ask: a freshly-created record that never had these 4 fields
// touched reads back as all-zero from ini/JSON same as always, then gets
// nudged right here.
// Only touch the 4 fields when the record is otherwise
// configured — i.e. skip this entirely for a record where all 10 fields
// are still exactly zero, meaning "never touched," not "colours chosen,
// with these 4 landing on solid black." Without this guard, a completely
// UNCONFIGURED creator (still just an example_id placeholder, or an
// affiliate who never set any Skin_* line at all) got 4 of the 10 fields
// nudged off zero here, which made IsPaletteConfigured (below) wrongly
// report "yes, this creator has a palette" — exactly the ambiguity that
// function exists to avoid, and the opposite of what this fix was
// supposed to do. A record that's genuinely all zero stays all zero;
// only one that has at least one non-zero field ANYWHERE gets the 4
// pattern fields nudged off literal black.
bool AnyFieldConfigured(const SkinColors& colors)
{
    for (const auto& f : kFields) {
        const LinearColorSnap& v = colors.*f.member;
        if (v.r != 0.0f || v.g != 0.0f || v.b != 0.0f) return true;
    }
    return false;
}

void NormalizeBlackSkinColors(SkinColors& colors)
{
    if (!AnyFieldConfigured(colors)) return;   // untouched record — leave it all-zero, see above

    constexpr float kMinChannel = 1.0f / 255.0f;
    LinearColorSnap* const affected[4] = {
        &colors.markingsColor, &colors.bodyColor, &colors.flankColor, &colors.underbellyColor
    };
    for (LinearColorSnap* c : affected) {
        if (c->r == 0.0f && c->g == 0.0f && c->b == 0.0f)
            c->r = c->g = c->b = kMinChannel;
    }
}

} // anonymous namespace

// Exported (declared in mod_dino_skins.h) — see that header's own comment.
std::string BuildSkinColorsJson(const SkinColors& colors)
{
    std::string out = "{";
    for (size_t i = 0; i < 10; ++i) {
        if (i) out += ",";
        out += "\"" + std::string(kFields[i].jsonKey) + "\":" + BuildColorJson(colors.*kFields[i].member);
    }
    out += "}";
    return out;
}

SkinColors ReadSkinColorsJson(const ETUM::json::JsonValue& obj)
{
    SkinColors colors;
    for (const auto& f : kFields)
        colors.*f.member = ReadColorJson(obj.obj(f.jsonKey));
    NormalizeBlackSkinColors(colors);
    return colors;
}

bool ParseSkinColorsJson(const std::string& jsonText, SkinColors& out)
{
    ETUM::json::JsonValue root;
    if (!ETUM::json::Parse(jsonText, root) || !root.isObject()) return false;
    out = ReadSkinColorsJson(root);
    return true;
}

SkinColors ReadSkinColorsFromIni(const ini::IniReader& r, const char* section, const std::string& keyPrefix)
{
    SkinColors colors;
    for (const auto& f : kFields) {
        std::string key = keyPrefix + f.iniPrefix;
        LinearColorSnap c;
        c.r = (float)r.getFloat(section, (key + "_R").c_str(), 0.0);
        c.g = (float)r.getFloat(section, (key + "_G").c_str(), 0.0);
        c.b = (float)r.getFloat(section, (key + "_B").c_str(), 0.0);
        c.a = (float)r.getFloat(section, (key + "_A").c_str(), 1.0);
        colors.*f.member = c;
    }
    NormalizeBlackSkinColors(colors);
    return colors;
}

void WriteSkinColorsToIni(ini::IniReader& w, const char* section, const SkinColors& colors, const std::string& keyPrefix)
{
    for (const auto& f : kFields) {
        const LinearColorSnap& c = colors.*f.member;
        std::string key = keyPrefix + f.iniPrefix;
        w.setString(section, (key + "_R").c_str(), std::to_string(c.r));
        w.setString(section, (key + "_G").c_str(), std::to_string(c.g));
        w.setString(section, (key + "_B").c_str(), std::to_string(c.b));
        w.setString(section, (key + "_A").c_str(), std::to_string(c.a));
    }
}

double ColorPaletteDistance(const SkinColors& a, const SkinColors& b)
{
    double total = 0.0;
    for (const auto& f : kFields) {
        const LinearColorSnap& ca = a.*f.member;
        const LinearColorSnap& cb = b.*f.member;
        double dr = std::abs((double)ca.r - (double)cb.r);
        double dg = std::abs((double)ca.g - (double)cb.g);
        double db = std::abs((double)ca.b - (double)cb.b);
        total += std::max({ dr, dg, db }); // this field's single most-different channel
    }
    return total / 10.0;
}

std::string GenerateShareCode(const SkinColors& colors)
{
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(10 * 6 + 9);
    for (size_t i = 0; i < 10; ++i) {
        const LinearColorSnap& c = colors.*kFields[i].member;
        float channels[3] = { c.r, c.g, c.b };
        for (float v : channels) {
            int byte = (int)std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f);
            out.push_back(kHex[(byte >> 4) & 0xF]);
            out.push_back(kHex[byte & 0xF]);
        }
        if (i != 9) out.push_back('-');
    }
    return out;
}

// The fields a skin is recognised by: body, flank, underbelly, detail.
// Indices into kFields.
//
// IsColorPaletteProtected (the preset/affiliate
// "too similar" refusal that used to live here, along with
// IdentityColorsIdentical/IsUnsetPalette/kIdentityFields/kChannelEpsilon)
// has been removed by request. Custom skins can now freely
// end up identical to a paid preset or an affiliate's skin — see
// mod_companion_config.h's presetProtectionEnabled/affiliateProtectionEnabled
// comment for the admin-facing warning about this. ColorPaletteDistance and
// IsPaletteConfigured below are general-purpose and unrelated to the
// removed guard — both still have other callers, see mod_companion_server.cpp.


//
// SkinColors default-constructs to all zeros, which IS pure black. So a
// preset or affiliate that names a skin but never fills in its colours is
// indistinguishable from one deliberately set to solid black — and because
// protection is an exact match, that unconfigured record then blocks every
// player from saving black. That is precisely what happened: an affiliate
// with a Content_Creator_Skin name and no colour lines behind it made
// TOO_SIMILAR_TO_AFFILIATE_SKIN fire on an untouched editor.
//
// The a.skin.empty() check upstream only catches affiliates with no skin
// NAME. This catches the ones with a name and no palette, which is the case
// that actually bit.
//
// The trade is deliberate: a creator whose skin is genuinely solid black
// loses protection on it. That costs one creator an exclusive colour;
// leaving it costs every player the ability to use black at all, and gives
// them no way to discover why.
bool IsPaletteConfigured(const SkinColors& colors)
{
    for (const auto& f : kFields) {
        const LinearColorSnap& v = colors.*f.member;
        if (v.r != 0.0f || v.g != 0.0f || v.b != 0.0f) return true;
    }
    return false;
}

// ── SkinPresetRegistry ───────────────────────────────────────────────────
// Line-for-line the same shape as mod_companion_affiliates.cpp's
// AffiliateRegistry — see that file for the reasoning behind every choice
// here (sentinel-gated one-shot seeding, full-rescan-not-in-place-edit,
// sanitized file names, "example" status tag, etc.). Only the record
// schema differs.

std::string SkinPresetRegistry::SanitizeFileName(const std::string& raw)
{
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|')
            continue;
        out.push_back(c);
    }
    if (out.empty()) out = "skin_preset";
    return out;
}

std::wstring SkinPresetRegistry::LegacyDir() const
{
    // A SIBLING folder under the shared skins\ parent (data\ reorg,
    // Previously a suffix-named sibling of m_dir directly,
    // `skin_presets_legacy\`, now a real subfolder of skins\ alongside
    // Presets\ and Content_Creators\, structurally separated from the
    // shop-scanned folder the same way it always was, just nested one
    // level differently).
    return m_skinsRootDir + L"\\Legacy";
}

std::wstring SkinPresetRegistry::ContentCreatorDir() const
{
    // Sibling of LegacyDir() — see the class-level "Three folders, one
    // registry" comment in the header for why content-creator skins get
    // their own folder instead of being minted into Legacy\ with a
    // `creator_` prefix (the old, wrong behavior).
    return m_skinsRootDir + L"\\Content_Creators";
}

std::wstring SkinPresetRegistry::LegacyPathFor(const std::string& sanitizedFileName) const
{
    std::wstring name(sanitizedFileName.begin(), sanitizedFileName.end());
    if (name.size() < 4 || name.compare(name.size() - 4, 4, L".ini") != 0)
        name += L".ini";
    return LegacyDir() + L"\\" + name;
}

std::wstring SkinPresetRegistry::ContentCreatorPathFor(const std::string& sanitizedFileName) const
{
    std::wstring name(sanitizedFileName.begin(), sanitizedFileName.end());
    if (name.size() < 4 || name.compare(name.size() - 4, 4, L".ini") != 0)
        name += L".ini";
    return ContentCreatorDir() + L"\\" + name;
}

std::wstring SkinPresetRegistry::PathFor(const std::string& sanitizedFileName) const
{
    std::wstring name(sanitizedFileName.begin(), sanitizedFileName.end());
    if (name.size() < 4 || name.compare(name.size() - 4, 4, L".ini") != 0)
        name += L".ini";
    return m_dir + L"\\" + name;
}

// See the declaration in mod_dino_skins.h. Lives after the file-local helpers it uses (kFields, NormalizeBlackSkinColors).
void ApplyAnimationStillColors(SkinColors& colors, const SkinAnimation& anim)
{
    bool any = false;
    for (const auto& f : kFields) {
        auto it = anim.fields.find(f.jsonKey);
        if (it == anim.fields.end() || !it->second.Active()) continue;
        const AnimColor& first = it->second.colors[0];
        LinearColorSnap& c = colors.*f.member;
        c.r = first.r; c.g = first.g; c.b = first.b;
        any = true;
    }
    if (any) NormalizeBlackSkinColors(colors);
}

bool SkinPresetRegistry::WriteRecordFile(const std::wstring& path, const SkinPresetRecord& recIn) const
{
    SkinPresetRecord rec = recIn;                                   // still colours = first animation colours
    ApplyAnimationStillColors(rec.colors, rec.animation);
    ini::IniReader w;
    w.setString("skin_preset", "Name",   rec.name);
    w.setString("skin_preset", "Price",  std::to_string(rec.price));
    w.setString("skin_preset", "Status", rec.status);
    if (!rec.screenshotUrl.empty()) w.setString("skin_preset", "Screenshot", rec.screenshotUrl);
    WriteSkinColorsToIni(w, "skin_preset", rec.colors);
    WriteSkinAnimationToIni(w, rec.animation);   // [animation] section, only if the preset has one
    return w.saveAs(path);
}

bool SkinPresetRegistry::ParseRecordFile(const std::wstring& path, const std::string& fileNameOnly, SkinPresetRecord& out)
{
    ini::IniReader r;
    if (!r.load(path)) return false;

    out.fileName = fileNameOnly;
    out.name     = r.getString("skin_preset", "Name", "");
    out.price    = r.getInt("skin_preset", "Price", 0);
    out.status   = r.getString("skin_preset", "Status", "");
    {   // re-validated on load so a hand-edited ini can't smuggle an unusable URL to clients
        std::string shot;
        if (NormalizeScreenshotUrl(r.getString("skin_preset", "Screenshot", ""), shot)) out.screenshotUrl = shot;
        else out.screenshotUrl.clear();
    }
    out.colors   = ReadSkinColorsFromIni(r, "skin_preset");
    ReadSkinAnimationFromIni(r, out.animation);
    ApplyAnimationStillColors(out.colors, out.animation);
    return true;
}

void SkinPresetRegistry::WriteTemplateFile() const
{
    // Same "written directly, not through IniReader" reasoning as
    // AffiliateRegistry::WriteTemplateFile — comments explaining each
    // field, which IniReader has no way to preserve on a later save.
    // Status = example tags this row for exclusion from every
    // player-facing list (LIST_SKIN_PRESETS), same convention
    // AffiliateRecord's own seeded template uses.
    static const char kTemplate[] =
        "[skin_preset]\r\n"
        "; -- Reference for every field below -- see mod_dino_skins.h for the full write-up --\r\n"
        "\r\n"
        "Name = Example Preset\r\n"
        "; Display name shown in the Point Shop's Skin Shop page.\r\n"
        "\r\n"
        "Price = 500\r\n"
        "; Points cost to buy this preset. Whole number.\r\n"
        "\r\n"
        "Status = example\r\n"
        "; 'example' hides this row from every player-facing list (LIST_SKIN_PRESETS).\r\n"
        "; Leave this line OUT entirely (or blank) for a real, purchasable preset.\r\n"
        "\r\n"
        "; The 10 color fields below are each split into _R/_G/_B/_A\r\n"
        "; (0.0-1.0 floats, matching the game's own customizer values --\r\n"
        "; the same 'maleDisplayColor':{'r':..,'g':..,'b':..,'a':..} shape\r\n"
        "; the companion app's color picker exports). A is almost always 1.\r\n"
        "\r\n"
        "MaleDisplayColor_R = 0.25\r\n"
        "MaleDisplayColor_G = 0.10\r\n"
        "MaleDisplayColor_B = 0.10\r\n"
        "MaleDisplayColor_A = 1.0\r\n"
        "\r\n"
        "MarkingsColor_R = 0.07\r\n"
        "MarkingsColor_G = 0.09\r\n"
        "MarkingsColor_B = 0.07\r\n"
        "MarkingsColor_A = 1.0\r\n"
        "\r\n"
        "BodyColor_R = 0.44\r\n"
        "BodyColor_G = 0.57\r\n"
        "BodyColor_B = 0.18\r\n"
        "BodyColor_A = 1.0\r\n"
        "\r\n"
        "FlankColor_R = 0.17\r\n"
        "FlankColor_G = 0.20\r\n"
        "FlankColor_B = 0.09\r\n"
        "FlankColor_A = 1.0\r\n"
        "\r\n"
        "UnderbellyColor_R = 0.39\r\n"
        "UnderbellyColor_G = 0.37\r\n"
        "UnderbellyColor_B = 0.25\r\n"
        "UnderbellyColor_A = 1.0\r\n"
        "\r\n"
        "TeethColor_R = 0.35\r\n"
        "TeethColor_G = 0.25\r\n"
        "TeethColor_B = 0.17\r\n"
        "TeethColor_A = 1.0\r\n"
        "\r\n"
        "MouthColor_R = 0.40\r\n"
        "MouthColor_G = 0.22\r\n"
        "MouthColor_B = 0.18\r\n"
        "MouthColor_A = 1.0\r\n"
        "\r\n"
        "ClawsColor_R = 0.35\r\n"
        "ClawsColor_G = 0.25\r\n"
        "ClawsColor_B = 0.17\r\n"
        "ClawsColor_A = 1.0\r\n"
        "\r\n"
        "Detail1Color_R = 0.0\r\n"
        "Detail1Color_G = 0.0\r\n"
        "Detail1Color_B = 0.0\r\n"
        "Detail1Color_A = 1.0\r\n"
        "\r\n"
        "EyesColor_R = 0.0\r\n"
        "EyesColor_G = 0.0\r\n"
        "EyesColor_B = 0.0\r\n"
        "EyesColor_A = 1.0\r\n";

    std::wstring path = m_dir + L"\\example_preset.ini";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        LOG_WARN("[Companion][Skins] Could not write example_preset.ini template (err=%lu)", GetLastError());
        return;
    }
    DWORD written = 0;
    WriteFile(h, kTemplate, (DWORD)(sizeof(kTemplate) - 1), &written, nullptr);
    CloseHandle(h);
}

std::wstring SkinPresetRegistry::SeededMarkerPath() const
{
    return m_dir + L"\\_skin_presets_seeded.marker";
}

// ── MySQL ────────────────────────────

bool SkinPresetRegistry::useMysql() const
{
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) return false;
    return m_mysql.EnsurePing();
}

bool SkinPresetRegistry::DbRecordExistsIn(const char* table, const std::string& fileName) const
{
    ETUM::mysql::ResultSet rs;
    std::string sql = "SELECT 1 FROM " + std::string(table) + " WHERE file_name = '" +
        m_mysql.Escape(fileName) + "' LIMIT 1";
    if (!m_mysql.Query(sql, &rs)) return false;
    return !rs.empty();
}

// The three tables have different column sets (status only exists on
// skin_presets; price doesn't exist on content_creators_skins — see
// schema.sql's own comments on each), so this branches on which table
// rather than using one fixed column list for all three.
// colors_json split into 40 real
// columns (10 colors x r/g/b/a) on all three tables — same reasoning as
// player_dino_snapshot_fields/affiliates. The 40 color columns/binds are
// identical across all three tables (same SkinColors struct); only the
// base column set still differs per table (status only on skin_presets;
// price absent on content_creators_skins), same branching as before.
bool SkinPresetRegistry::DbUpsertInto(const char* table, const std::string& fileName, const SkinPresetRecord& recIn) const
{
    SkinPresetRecord rec = recIn;                                   // still colours = first animation colours
    ApplyAnimationStillColors(rec.colors, rec.animation);
    static const char* kColorCols =
        "maleDisplayColor_r, maleDisplayColor_g, maleDisplayColor_b, maleDisplayColor_a, "
        "markingsColor_r, markingsColor_g, markingsColor_b, markingsColor_a, "
        "bodyColor_r, bodyColor_g, bodyColor_b, bodyColor_a, "
        "flankColor_r, flankColor_g, flankColor_b, flankColor_a, "
        "underbellyColor_r, underbellyColor_g, underbellyColor_b, underbellyColor_a, "
        "teethColor_r, teethColor_g, teethColor_b, teethColor_a, "
        "mouthColor_r, mouthColor_g, mouthColor_b, mouthColor_a, "
        "clawsColor_r, clawsColor_g, clawsColor_b, clawsColor_a, "
        "detail1Color_r, detail1Color_g, detail1Color_b, detail1Color_a, "
        "eyesColor_r, eyesColor_g, eyesColor_b, eyesColor_a";
    static const char* kColorPh =
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?";
    static const char* kColorUpdate =
        "maleDisplayColor_r=VALUES(maleDisplayColor_r), maleDisplayColor_g=VALUES(maleDisplayColor_g), "
        "maleDisplayColor_b=VALUES(maleDisplayColor_b), maleDisplayColor_a=VALUES(maleDisplayColor_a), "
        "markingsColor_r=VALUES(markingsColor_r), markingsColor_g=VALUES(markingsColor_g), "
        "markingsColor_b=VALUES(markingsColor_b), markingsColor_a=VALUES(markingsColor_a), "
        "bodyColor_r=VALUES(bodyColor_r), bodyColor_g=VALUES(bodyColor_g), "
        "bodyColor_b=VALUES(bodyColor_b), bodyColor_a=VALUES(bodyColor_a), "
        "flankColor_r=VALUES(flankColor_r), flankColor_g=VALUES(flankColor_g), "
        "flankColor_b=VALUES(flankColor_b), flankColor_a=VALUES(flankColor_a), "
        "underbellyColor_r=VALUES(underbellyColor_r), underbellyColor_g=VALUES(underbellyColor_g), "
        "underbellyColor_b=VALUES(underbellyColor_b), underbellyColor_a=VALUES(underbellyColor_a), "
        "teethColor_r=VALUES(teethColor_r), teethColor_g=VALUES(teethColor_g), "
        "teethColor_b=VALUES(teethColor_b), teethColor_a=VALUES(teethColor_a), "
        "mouthColor_r=VALUES(mouthColor_r), mouthColor_g=VALUES(mouthColor_g), "
        "mouthColor_b=VALUES(mouthColor_b), mouthColor_a=VALUES(mouthColor_a), "
        "clawsColor_r=VALUES(clawsColor_r), clawsColor_g=VALUES(clawsColor_g), "
        "clawsColor_b=VALUES(clawsColor_b), clawsColor_a=VALUES(clawsColor_a), "
        "detail1Color_r=VALUES(detail1Color_r), detail1Color_g=VALUES(detail1Color_g), "
        "detail1Color_b=VALUES(detail1Color_b), detail1Color_a=VALUES(detail1Color_a), "
        "eyesColor_r=VALUES(eyesColor_r), eyesColor_g=VALUES(eyesColor_g), "
        "eyesColor_b=VALUES(eyesColor_b), eyesColor_a=VALUES(eyesColor_a)";

    ETUM::mysql::PreparedStatement st(m_mysql);
    std::string t(table);
    std::string sql;
    if (t == "skin_presets") {
        sql = "INSERT INTO skin_presets (file_name, name, price, status, " + std::string(kColorCols) +
              ") VALUES (?, ?, ?, ?, " + std::string(kColorPh) +
              ") ON DUPLICATE KEY UPDATE name=VALUES(name), price=VALUES(price), status=VALUES(status), " +
              std::string(kColorUpdate);
    } else if (t == "skin_presets_legacy") {
        sql = "INSERT INTO skin_presets_legacy (file_name, name, price, " + std::string(kColorCols) +
              ") VALUES (?, ?, ?, " + std::string(kColorPh) +
              ") ON DUPLICATE KEY UPDATE name=VALUES(name), price=VALUES(price), " + std::string(kColorUpdate);
    } else if (t == "content_creators_skins") {
        sql = "INSERT INTO content_creators_skins (file_name, name, " + std::string(kColorCols) +
              ") VALUES (?, ?, " + std::string(kColorPh) +
              ") ON DUPLICATE KEY UPDATE name=VALUES(name), " + std::string(kColorUpdate);
    } else {
        LOG_WARN("[Companion][Skins] DbUpsertInto: unknown table %hs", table);
        return false;
    }
    if (!st.Prepare(sql)) {
        LOG_WARN("[Companion][Skins] DbUpsertInto(%hs) prepare failed: %hs", table, st.LastError().c_str());
        return false;
    }
    st.BindString(fileName);
    st.BindString(rec.name);
    if (t != "content_creators_skins") st.BindInt64(rec.price);
    if (t == "skin_presets") st.BindString(rec.status);
    st.BindDouble(rec.colors.maleDisplayColor.r);
    st.BindDouble(rec.colors.maleDisplayColor.g);
    st.BindDouble(rec.colors.maleDisplayColor.b);
    st.BindDouble(rec.colors.maleDisplayColor.a);
    st.BindDouble(rec.colors.markingsColor.r);
    st.BindDouble(rec.colors.markingsColor.g);
    st.BindDouble(rec.colors.markingsColor.b);
    st.BindDouble(rec.colors.markingsColor.a);
    st.BindDouble(rec.colors.bodyColor.r);
    st.BindDouble(rec.colors.bodyColor.g);
    st.BindDouble(rec.colors.bodyColor.b);
    st.BindDouble(rec.colors.bodyColor.a);
    st.BindDouble(rec.colors.flankColor.r);
    st.BindDouble(rec.colors.flankColor.g);
    st.BindDouble(rec.colors.flankColor.b);
    st.BindDouble(rec.colors.flankColor.a);
    st.BindDouble(rec.colors.underbellyColor.r);
    st.BindDouble(rec.colors.underbellyColor.g);
    st.BindDouble(rec.colors.underbellyColor.b);
    st.BindDouble(rec.colors.underbellyColor.a);
    st.BindDouble(rec.colors.teethColor.r);
    st.BindDouble(rec.colors.teethColor.g);
    st.BindDouble(rec.colors.teethColor.b);
    st.BindDouble(rec.colors.teethColor.a);
    st.BindDouble(rec.colors.mouthColor.r);
    st.BindDouble(rec.colors.mouthColor.g);
    st.BindDouble(rec.colors.mouthColor.b);
    st.BindDouble(rec.colors.mouthColor.a);
    st.BindDouble(rec.colors.clawsColor.r);
    st.BindDouble(rec.colors.clawsColor.g);
    st.BindDouble(rec.colors.clawsColor.b);
    st.BindDouble(rec.colors.clawsColor.a);
    st.BindDouble(rec.colors.detail1Color.r);
    st.BindDouble(rec.colors.detail1Color.g);
    st.BindDouble(rec.colors.detail1Color.b);
    st.BindDouble(rec.colors.detail1Color.a);
    st.BindDouble(rec.colors.eyesColor.r);
    st.BindDouble(rec.colors.eyesColor.g);
    st.BindDouble(rec.colors.eyesColor.b);
    st.BindDouble(rec.colors.eyesColor.a);
    if (!st.Execute()) {
        LOG_WARN("[Companion][Skins] DbUpsertInto(%hs) execute failed: %hs", table, st.LastError().c_str());
        return false;
    }
    // The animation lives in anim_* columns of the SAME row (one row per preset, columns
    // added on first use - see mod_mysql_wide.h). Written after the row exists; also nulls any anim_*
    // column the preset no longer uses, so removing an animation really removes it.
    {
        std::vector<ETUM::mysql::wide::Cell> cells;
        for (const auto& cell : BuildSkinAnimationColumns(rec.animation)) cells.push_back({ cell.name, cell.type, cell.sql });
        ETUM::mysql::wide::UpdateManagedColumns(m_mysql, table, "file_name", "'" + m_mysql.Escape(fileName) + "'", std::move(cells), "anim_");
    }
    {   // one managed column, added on first use like anim_*; NULL when the preset has none
        std::vector<ETUM::mysql::wide::Cell> shot;
        shot.push_back({ "shot_url", "VARCHAR(512)", rec.screenshotUrl.empty() ? std::string("NULL") : "'" + m_mysql.Escape(rec.screenshotUrl) + "'" });
        ETUM::mysql::wide::UpdateManagedColumns(m_mysql, table, "file_name", "'" + m_mysql.Escape(fileName) + "'", std::move(shot), "shot_");
    }
    return true;
}

bool SkinPresetRegistry::DbDeleteFrom(const char* table, const std::string& fileName) const
{
    ETUM::mysql::PreparedStatement st(m_mysql);
    std::string sql = "DELETE FROM " + std::string(table) + " WHERE file_name = ?";
    if (!st.Prepare(sql)) {
        LOG_WARN("[Companion][Skins] DbDeleteFrom(%hs) prepare failed: %hs", table, st.LastError().c_str());
        return false;
    }
    st.BindString(fileName);
    if (!st.Execute()) {
        LOG_WARN("[Companion][Skins] DbDeleteFrom(%hs) execute failed: %hs", table, st.LastError().c_str());
        return false;
    }
    return st.AffectedRows() > 0;
}

bool SkinPresetRegistry::DbSeededMarkerExists() const
{
    ETUM::mysql::ResultSet rs;
    if (!m_mysql.Query("SELECT 1 FROM seed_markers WHERE marker_name = 'skin_presets' LIMIT 1", &rs)) return false;
    return !rs.empty();
}

void SkinPresetRegistry::DbWriteSeededMarker() const
{
    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("INSERT INTO seed_markers (marker_name, seeded_at) VALUES ('skin_presets', NOW(3)) "
                     "ON DUPLICATE KEY UPDATE marker_name = marker_name"))
    {
        LOG_WARN("[Companion][Skins] DbWriteSeededMarker prepare failed: %hs", st.LastError().c_str());
        return;
    }
    if (!st.Execute())
        LOG_WARN("[Companion][Skins] DbWriteSeededMarker execute failed: %hs", st.LastError().c_str());
}

// Shared by ScanDir's three file-mode callers' DB equivalent — one table
// read per call, same "three separate scans into three separate lists"
// shape Reload() already has below, just a SELECT instead of a
// FindFirstFileW loop.
// colors_json read side — see
// DbUpsertInto's own comment above. SELECT * rather than a named column
// list for the same "40 columns would make the list unwieldy for no
// benefit" reason as AffiliateRegistry::DbLoadAll.
static bool ScanDbTable(ETUM::mysql::Connection& conn, const char* table, bool hasPrice, bool hasStatus,
    std::vector<SkinPresetRecord>& out)
{
    std::string sql = "SELECT * FROM " + std::string(table);

    ETUM::mysql::ResultSet rs;
    if (!conn.Query(sql, &rs)) {
        LOG_WARN("[Companion][Skins] ScanDbTable(%hs) query failed", table);
        return false;
    }
    const auto& colNames = rs.columnNames();
    auto idx = [&colNames](const char* name) -> size_t {
        for (size_t i = 0; i < colNames.size(); ++i) if (colNames[i] == name) return i;
        return SIZE_MAX;
    };
    size_t cFile = idx("file_name"), cName = idx("name"), cPrice = idx("price"), cStatus = idx("status");

    struct ColorCols { size_t r, g, b, a; };
    auto colorIdx = [&idx](const char* prefix) -> ColorCols {
        return { idx((std::string(prefix) + "_r").c_str()), idx((std::string(prefix) + "_g").c_str()),
                 idx((std::string(prefix) + "_b").c_str()), idx((std::string(prefix) + "_a").c_str()) };
    };
    ColorCols cMale = colorIdx("maleDisplayColor"), cMark = colorIdx("markingsColor"), cBody = colorIdx("bodyColor"),
              cFlank = colorIdx("flankColor"), cUnder = colorIdx("underbellyColor"), cTeeth = colorIdx("teethColor"),
              cMouth = colorIdx("mouthColor"), cClaws = colorIdx("clawsColor"), cDetail1 = colorIdx("detail1Color"),
              cEyes = colorIdx("eyesColor");

    for (const auto& row : rs.rows()) {
        SkinPresetRecord rec;
        auto getS = [&row](size_t c) { return (c != SIZE_MAX && c < row.size() && row[c].has_value()) ? *row[c] : std::string(); };
        auto getD = [&getS](size_t c, double def) { std::string s = getS(c); return s.empty() ? def : std::strtod(s.c_str(), nullptr); };
        auto getColor = [&getD](const ColorCols& c) {
            dino_restore::LinearColorSnap v;
            v.r = (float)getD(c.r, 0.0); v.g = (float)getD(c.g, 0.0); v.b = (float)getD(c.b, 0.0); v.a = (float)getD(c.a, 0.0);
            return v;
        };
        rec.fileName = getS(cFile);
        rec.name     = getS(cName);
        for (size_t ci = 0; ci < colNames.size(); ++ci)           // anim_* columns, if any exist yet
            if (colNames[ci].compare(0, 5, "anim_") == 0) ApplySkinAnimationColumn(rec.animation, colNames[ci], getS(ci));
        FinishSkinAnimationColumns(rec.animation);
        {
            std::string shot;
            if (NormalizeScreenshotUrl(getS(idx("shot_url")), shot)) rec.screenshotUrl = shot;
        }
        rec.colors.maleDisplayColor = getColor(cMale);
        rec.colors.markingsColor    = getColor(cMark);
        rec.colors.bodyColor        = getColor(cBody);
        rec.colors.flankColor       = getColor(cFlank);
        rec.colors.underbellyColor  = getColor(cUnder);
        rec.colors.teethColor       = getColor(cTeeth);
        rec.colors.mouthColor       = getColor(cMouth);
        rec.colors.clawsColor       = getColor(cClaws);
        rec.colors.detail1Color     = getColor(cDetail1);
        rec.colors.eyesColor        = getColor(cEyes);
        if (hasPrice) rec.price = (int64_t)getD(cPrice, 0.0);
        if (hasStatus) rec.status = getS(cStatus);
        ApplyAnimationStillColors(rec.colors, rec.animation);
        out.push_back(std::move(rec));
    }
    return true;
}

void SkinPresetRegistry::ReloadFromDb()
{
    std::vector<SkinPresetRecord> loaded, legacy, cc;
    ScanDbTable(m_mysql, "skin_presets", true, true, loaded);
    ScanDbTable(m_mysql, "skin_presets_legacy", true, false, legacy);
    ScanDbTable(m_mysql, "content_creators_skins", false, false, cc);

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    m_records = std::move(loaded);
    m_legacyRecords = std::move(legacy);
    m_ccRecords = std::move(cc);
}

// ── MySQL Transfer ────────────────────────────

namespace {

enum class SkinTier { Presets, Legacy, CreatorGranted };

char SkinTierChar(SkinTier t) { return t == SkinTier::Presets ? 'P' : (t == SkinTier::Legacy ? 'L' : 'C'); }
const char* SkinTierTable(SkinTier t)
{
    return t == SkinTier::Presets ? "skin_presets" : (t == SkinTier::Legacy ? "skin_presets_legacy" : "content_creators_skins");
}
const char* SkinTierLabel(SkinTier t)
{
    return t == SkinTier::Presets ? "shop presets" : (t == SkinTier::Legacy ? "legacy" : "content-creator");
}

std::string NormalizeSkinName(const std::string& raw)
{
    std::string n;
    for (char c : raw) {
        if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') continue;
        n.push_back(c);
    }
    if (n.empty()) n = "skin_preset";
    if (n.size() < 4 || _stricmp(n.c_str() + n.size() - 4, ".ini") != 0) n += ".ini";
    return n;
}

// Tier-aware equality: price isn't stored for content-creator skins and status only exists on shop
// presets (schema.sql), so those fields only count where the tier actually has them.
bool SameSkin(SkinTier t, const SkinPresetRecord& a, const SkinPresetRecord& b)
{
    if (a.name != b.name) return false;
    if (t != SkinTier::CreatorGranted && a.price != b.price) return false;
    if (t == SkinTier::Presets && a.status != b.status) return false;
    if (BuildSkinAnimationJson(a.animation) != BuildSkinAnimationJson(b.animation)) return false;
    return BuildSkinColorsJson(a.colors) == BuildSkinColorsJson(b.colors);
}

struct TierEntry { SkinTier tier; SkinPresetRecord rec; };
using TierMap = std::unordered_map<std::string, TierEntry>; // normalised name -> entry

// Adds one tier's records to the map. A name seen twice across tiers on the SAME side is a
// pre-existing inconsistency; the first one wins and the rest are reported as skipped.
void AddTier(TierMap& m, SkinTier t, const std::vector<SkinPresetRecord>& recs, ETUM::transfer::Outcome& o, const char* side)
{
    for (const auto& r : recs) {
        std::string n = NormalizeSkinName(r.fileName);
        if (m.count(n)) { o.Skip(std::string("skin '") + n + "' is listed in more than one tier on the " + side + " side — left alone"); continue; }
        m[n] = TierEntry{ t, r };
    }
}

} // anonymous namespace

void SkinPresetRegistry::TransferCount(ETUM::transfer::Counts& out) const
{
    if (!m_skinsRootDir.empty()) {
        std::vector<SkinPresetRecord> a, b, c;
        ScanDir(m_dir, false, a);
        ScanDir(LegacyDir(), true, b);
        ScanDir(ContentCreatorDir(), false, c);
        out.file = (int64_t)(a.size() + b.size() + c.size());
    }
    if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring) && m_mysql.EnsurePing()) {
        std::vector<SkinPresetRecord> a, b, c;
        if (ScanDbTable(m_mysql, "skin_presets", true, true, a) &&
            ScanDbTable(m_mysql, "skin_presets_legacy", true, false, b) &&
            ScanDbTable(m_mysql, "content_creators_skins", false, false, c))
            out.mysql = (int64_t)(a.size() + b.size() + c.size());
    }
}

void SkinPresetRegistry::Transfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& o)
{
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) {
        o.Fatal("MySQL mirroring is off — turn it on in feature_toggle.ini first.");
        return;
    }
    if (!m_mysql.EnsurePing()) { o.Fatal("Could not reach the MySQL server."); return; }
    if (m_skinsRootDir.empty()) { o.Fatal("The skins folder path isn't initialised yet."); return; }

    std::vector<SkinPresetRecord> fP, fL, fC, dP, dL, dC;
    ScanDir(m_dir, false, fP);
    ScanDir(LegacyDir(), true, fL);
    ScanDir(ContentCreatorDir(), false, fC);
    // A failed read must be fatal, NOT treated as "empty": the upserts below would overwrite rows we failed to see.
    if (!ScanDbTable(m_mysql, "skin_presets", true, true, dP) ||
        !ScanDbTable(m_mysql, "skin_presets_legacy", true, false, dL) ||
        !ScanDbTable(m_mysql, "content_creators_skins", false, false, dC))
    {
        o.Fatal("Could not read the skin catalog tables.");
        return;
    }

    TierMap fileMap, dbMap;
    AddTier(fileMap, SkinTier::Presets, fP, o, "file");
    AddTier(fileMap, SkinTier::Legacy, fL, o, "file");
    AddTier(fileMap, SkinTier::CreatorGranted, fC, o, "file");
    AddTier(dbMap, SkinTier::Presets, dP, o, "MySQL");
    AddTier(dbMap, SkinTier::Legacy, dL, o, "MySQL");
    AddTier(dbMap, SkinTier::CreatorGranted, dC, o, "MySQL");

    const bool toDb = (dir == ETUM::transfer::Direction::FileToMysql);
    const TierMap& src = toDb ? fileMap : dbMap;
    const TierMap& dst = toDb ? dbMap : fileMap;
    const char* dstName = toDb ? "MySQL" : "the files";

    if (!toDb) {
        CreateDirectoryW(m_skinsRootDir.c_str(), nullptr);
        CreateDirectoryW(m_dir.c_str(), nullptr);
        CreateDirectoryW(LegacyDir().c_str(), nullptr);
        CreateDirectoryW(ContentCreatorDir().c_str(), nullptr);
    }

    for (const auto& [name, e] : src) {
        const std::string key = std::string(1, SkinTierChar(e.tier)) + "|" + name;
        auto it = dst.find(name);
        if (it != dst.end()) {
            if (it->second.tier != e.tier)
                o.Skip("skin '" + name + "' is " + SkinTierLabel(e.tier) + " here but " + SkinTierLabel(it->second.tier) +
                       " in " + dstName + " — left alone");
            else if (SameSkin(e.tier, e.rec, it->second.rec)) o.Identical(key);
            else o.Skip("skin '" + name + "' (" + SkinTierLabel(e.tier) + ") exists in both with different contents — " +
                        dstName + " copy kept");
            continue;
        }
        bool ok;
        if (toDb) ok = DbUpsertInto(SkinTierTable(e.tier), name, e.rec);
        else {
            const std::wstring path = e.tier == SkinTier::Presets ? PathFor(name)
                : (e.tier == SkinTier::Legacy ? LegacyPathFor(name) : ContentCreatorPathFor(name));
            ok = WriteRecordFile(path, e.rec);
        }
        if (ok) o.Moved(key);
        else o.Fail("skin '" + name + "' (" + SkinTierLabel(e.tier) + "): the " + (toDb ? "database" : "file") + " write failed");
    }

    // Seed-marker handling — same reasoning as AffiliateRegistry::Transfer: without the destination's
    // sentinel the next start would re-seed the example preset beside the transferred one.
    if (!o.transferredKeys.empty()) {
        if (toDb) { if (!DbSeededMarkerExists()) DbWriteSeededMarker(); }
        else if (GetFileAttributesW(SeededMarkerPath().c_str()) == INVALID_FILE_ATTRIBUTES) {
            HANDLE h = CreateFileW(SeededMarkerPath().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
    }
    if (toDb) ReloadFromDb(); // DB is the live source in this mode
}

size_t SkinPresetRegistry::TransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys)
{
    size_t removed = 0;
    for (const auto& k : keys) {
        if (k.size() < 3 || k[1] != '|') continue;
        const char tierCh = k[0];
        const std::string name = k.substr(2);
        const SkinTier tier = tierCh == 'P' ? SkinTier::Presets : (tierCh == 'L' ? SkinTier::Legacy : SkinTier::CreatorGranted);
        if (dir == ETUM::transfer::Direction::FileToMysql) {
            const std::wstring path = tier == SkinTier::Presets ? PathFor(name)
                : (tier == SkinTier::Legacy ? LegacyPathFor(name) : ContentCreatorPathFor(name));
            if (DeleteFileW(path.c_str())) ++removed;
        } else {
            // Rows may be stored with or without ".ini" (see AffiliateRegistry's note) — try both.
            const std::string bare = name.size() > 4 ? name.substr(0, name.size() - 4) : name;
            bool any = DbDeleteFrom(SkinTierTable(tier), name);
            any = DbDeleteFrom(SkinTierTable(tier), bare) || any;
            if (any) ++removed;
        }
    }
    if (dir == ETUM::transfer::Direction::MysqlToFile) ReloadFromDb();
    return removed;
}

void SkinPresetRegistry::LoadOrSeed(const std::wstring& skinsDir)
{
    m_skinsRootDir = skinsDir;
    m_dir = m_skinsRootDir + L"\\Presets";

    if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) {
        ETUM::mysql::MySqlConfig cfg;
        cfg.host = ETUM::g_cfg.mysqlHost; cfg.port = ETUM::g_cfg.mysqlPort; cfg.user = ETUM::g_cfg.mysqlUser;
        cfg.password = ETUM::g_cfg.mysqlPassword; cfg.database = ETUM::g_cfg.mysqlDatabase;
        if (!m_mysql.Connect(cfg)) {
            LOG_WARN("[Companion][Skins] mysql_mirroring is on but the initial MySQL connect failed — "
                "will keep retrying on each call until it comes up (replace-not-mirror — no file "
                "fallback while it's down, same as every other registry).");
        }
    }

    if (useMysql()) {
        ReloadFromDb();
        if (!DbSeededMarkerExists()) {
            LOG_DIAG("[Companion][Skins] First-ever run for this MySQL skin_presets table — seeding example_preset template row");
            SkinPresetRecord tmpl;
            tmpl.name = "Example Preset";
            tmpl.price = 500;
            tmpl.status = "example";
            DbUpsertInto("skin_presets", "example_preset", tmpl);
            DbWriteSeededMarker();
            ReloadFromDb();
        }
        size_t count;
        { std::shared_lock<std::shared_mutex> rl(m_mtx); count = m_records.size(); }
        LOG_BASIC("[Companion][Skins] Loaded %zu skin preset(s) from MySQL", count);
        return;
    }

    CreateDirectoryW(m_skinsRootDir.c_str(), nullptr);
    CreateDirectoryW(m_dir.c_str(), nullptr);
    // Legacy\ and Content_Creators\ are created lazily by AdminRetire/
    // AdminCreateLegacy/AdminCreateContentCreator (idempotent
    // CreateDirectoryW there, same as before) — no need to pre-create
    // empty folders nothing has written to yet.

    Reload();

    DWORD markerAttrs = GetFileAttributesW(SeededMarkerPath().c_str());
    bool alreadySeeded = (markerAttrs != INVALID_FILE_ATTRIBUTES);

    if (!alreadySeeded) {
        LOG_DIAG("[Companion][Skins] First-ever run for this skins\\Presets\\ folder — seeding example_preset.ini template");
        WriteTemplateFile();
        Reload();

        HANDLE h = CreateFileW(SeededMarkerPath().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            const char note[] = "This file marks that example_preset.ini has already been seeded once "
                "for this skins\\Presets folder. Delete example_preset.ini freely -- it will NOT be "
                "recreated. Deleting THIS file would cause it to reseed on next start.";
            DWORD written = 0;
            WriteFile(h, note, (DWORD)(sizeof(note) - 1), &written, nullptr);
            CloseHandle(h);
        } else {
            LOG_WARN("[Companion][Skins] Could not write seed marker (err=%lu) — "
                "template may be reseeded on next restart if deleted", GetLastError());
        }
    }

    size_t count;
    { std::shared_lock<std::shared_mutex> rl(m_mtx); count = m_records.size(); }
    LOG_BASIC("[Companion][Skins] Loaded %zu skin preset(s) from %ls", count, m_dir.c_str());
}

void SkinPresetRegistry::ScanDir(const std::wstring& dir, bool legacy,
                                 std::vector<SkinPresetRecord>& out)
{
    std::wstring pattern = dir + L"\\*.ini";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;   // absent folder is not an error

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring wName = fd.cFileName;
        std::string  narrowName(wName.begin(), wName.end());

        SkinPresetRecord rec;
        if (ParseRecordFile(dir + L"\\" + wName, narrowName, rec))
            out.push_back(std::move(rec));
        else
            LOG_WARN("[Companion][Skins] Failed to parse %ls%hs — skipping",
                wName.c_str(), legacy ? " (legacy)" : "");
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void SkinPresetRegistry::Reload()
{
    // Every Admin* write below calls
    // this unconditionally after writing — branching here (not just in
    // LoadOrSeed) is what makes all of them correct in MySQL mode without
    // each needing its own dispatch, same reasoning as AffiliateRegistry.
    if (useMysql()) { ReloadFromDb(); return; }

    // Three folders scanned into three lists. The shop reads only the
    // first; anything resolving an OWNED preset reads all three. Keeping
    // them separate in memory rather than tagging one list means a caller
    // cannot forget to filter — the wrong list simply is not reachable
    // from ListAll().
    std::vector<SkinPresetRecord> loaded, legacy, cc;
    ScanDir(m_dir, false, loaded);
    ScanDir(LegacyDir(), true, legacy);
    ScanDir(ContentCreatorDir(), false, cc);

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    m_records = std::move(loaded);
    m_legacyRecords = std::move(legacy);
    m_ccRecords = std::move(cc);
}

std::vector<SkinPresetRecord> SkinPresetRegistry::ListAll() const
{
    std::shared_lock<std::shared_mutex> rl(m_mtx);
    return m_records;
}

std::vector<SkinPresetRecord> SkinPresetRegistry::ListAllIncludingLegacy() const
{
    std::shared_lock<std::shared_mutex> rl(m_mtx);
    std::vector<SkinPresetRecord> all = m_records;
    all.insert(all.end(), m_legacyRecords.begin(), m_legacyRecords.end());
    all.insert(all.end(), m_ccRecords.begin(), m_ccRecords.end());
    return all;
}

bool SkinPresetRegistry::IsLegacy(const std::string& fileName) const
{
    std::shared_lock<std::shared_mutex> rl(m_mtx);
    for (const auto& r : m_legacyRecords)
        if (r.fileName == fileName) return true;
    return false;
}

bool SkinPresetRegistry::IsContentCreator(const std::string& fileName) const
{
    std::shared_lock<std::shared_mutex> rl(m_mtx);
    for (const auto& r : m_ccRecords)
        if (r.fileName == fileName) return true;
    return false;
}

std::optional<SkinPresetRecord> SkinPresetRegistry::FindByFileName(const std::string& fileName) const
{
    std::shared_lock<std::shared_mutex> rl(m_mtx);
    for (const auto& r : m_records)
        if (r.fileName == fileName) return r;
    // Legacy and content-creator too: an owned preset must resolve
    // whether or not it is still for sale, regardless of which folder
    // it lives in.
    for (const auto& r : m_legacyRecords)
        if (r.fileName == fileName) return r;
    for (const auto& r : m_ccRecords)
        if (r.fileName == fileName) return r;
    return std::nullopt;
}

bool SkinPresetRegistry::AdminCreate(const std::string& fileNameIn, const SkinPresetRecord& rec)
{
    std::string fileName = SanitizeFileName(fileNameIn);

    if (useMysql()) {
        if (DbRecordExistsIn("skin_presets", fileName)) {
            LOG_WARN("[Companion][Skins] AdminCreate: %hs already exists — use AdminUpdate instead", fileName.c_str());
            return false;
        }
        if (!DbUpsertInto("skin_presets", fileName, rec)) return false;
        Reload();
        return true;
    }

    std::wstring path = PathFor(fileName);

    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        LOG_WARN("[Companion][Skins] AdminCreate: %ls already exists — use AdminUpdate instead", path.c_str());
        return false;
    }

    if (!WriteRecordFile(path, rec)) return false;
    Reload();
    return true;
}

bool SkinPresetRegistry::AdminUpdate(const std::string& fileNameIn, const SkinPresetRecord& rec)
{
    std::string fileName = SanitizeFileName(fileNameIn);

    if (useMysql()) {
        if (!DbUpsertInto("skin_presets", fileName, rec)) return false;
        Reload();
        return true;
    }

    if (!WriteRecordFile(PathFor(fileName), rec)) return false;
    Reload();
    return true;
}

bool SkinPresetRegistry::AdminRetire(const std::string& fileNameIn)
{
    const std::string fileName = SanitizeFileName(fileNameIn);

    if (useMysql()) {
        // "Move" = read the current row (via FindByFileName — m_records
        // is already correct, kept fresh by Reload()), write it into the
        // legacy table, then remove it from the presets table. Order
        // matters: insert-then-delete means a failure partway through
        // leaves the preset reachable in ONE of the two tables rather
        // than vanishing from both.
        auto existing = FindByFileName(fileName);
        if (!existing.has_value()) {
            LOG_WARN("[Companion][Skins] AdminRetire: no preset %hs to retire", fileName.c_str());
            return false;
        }
        if (!DbUpsertInto("skin_presets_legacy", fileName, *existing)) return false;
        DbDeleteFrom("skin_presets", fileName);
        LOG_BASIC("[Companion][Skins] Retired preset '%hs' to the legacy table — gone from the shop, "
            "still resolvable for players who own it.", fileName.c_str());
        Reload();
        return true;
    }

    // CreateDirectoryW on an existing folder fails with
    // ERROR_ALREADY_EXISTS, which is the normal case after the first
    // retire — not something to report.
    CreateDirectoryW(LegacyDir().c_str(), nullptr);

    const std::wstring from = PathFor(fileName);
    const std::wstring to   = LegacyPathFor(fileName);

    // MOVEFILE_REPLACE_EXISTING: retiring a preset whose name was reused
    // and retired before should succeed rather than fail on the leftover.
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        LOG_WARN("[Companion][Skins] AdminRetire: MoveFileExW %ls -> %ls failed (err=%lu)",
            from.c_str(), to.c_str(), GetLastError());
        return false;
    }

    LOG_BASIC("[Companion][Skins] Retired preset '%hs' to Legacy\\ — gone from the shop, still "
        "resolvable for players who own it.", fileName.c_str());
    Reload();
    return true;
}

bool SkinPresetRegistry::AdminCreateLegacy(const std::string& fileNameIn, const SkinPresetRecord& rec)
{
    const std::string fileName = SanitizeFileName(fileNameIn);

    if (useMysql()) {
        if (!DbUpsertInto("skin_presets_legacy", fileName, rec)) {
            LOG_WARN("[Companion][Skins] AdminCreateLegacy: failed to write %hs", fileName.c_str());
            return false;
        }
        LOG_BASIC("[Companion][Skins] Preserved palette as legacy preset '%hs'.", fileName.c_str());
        Reload();
        return true;
    }

    CreateDirectoryW(LegacyDir().c_str(), nullptr);

    if (!WriteRecordFile(LegacyPathFor(fileName), rec)) {
        LOG_WARN("[Companion][Skins] AdminCreateLegacy: failed to write %ls",
            LegacyPathFor(fileName).c_str());
        return false;
    }

    LOG_BASIC("[Companion][Skins] Preserved palette as legacy preset '%hs'.", fileName.c_str());
    Reload();
    return true;
}

bool SkinPresetRegistry::AdminCreateContentCreator(const std::string& fileNameIn, const SkinPresetRecord& rec)
{
    const std::string fileName = SanitizeFileName(fileNameIn);

    if (useMysql()) {
        if (!DbUpsertInto("content_creators_skins", fileName, rec)) {
            LOG_WARN("[Companion][Skins] AdminCreateContentCreator: failed to write %hs", fileName.c_str());
            return false;
        }
        LOG_BASIC("[Companion][Skins] Minted content-creator preset '%hs'.", fileName.c_str());
        Reload();
        return true;
    }

    CreateDirectoryW(ContentCreatorDir().c_str(), nullptr);

    if (!WriteRecordFile(ContentCreatorPathFor(fileName), rec)) {
        LOG_WARN("[Companion][Skins] AdminCreateContentCreator: failed to write %ls",
            ContentCreatorPathFor(fileName).c_str());
        return false;
    }

    LOG_BASIC("[Companion][Skins] Minted content-creator preset '%hs'.", fileName.c_str());
    Reload();
    return true;
}

bool SkinPresetRegistry::AdminRestore(const std::string& fileNameIn)
{
    const std::string fileName = SanitizeFileName(fileNameIn);

    if (useMysql()) {
        auto existing = FindByFileName(fileName);
        if (!existing.has_value()) {
            LOG_WARN("[Companion][Skins] AdminRestore: no legacy preset %hs to restore", fileName.c_str());
            return false;
        }
        if (!DbUpsertInto("skin_presets", fileName, *existing)) return false;
        DbDeleteFrom("skin_presets_legacy", fileName);
        LOG_BASIC("[Companion][Skins] Restored preset '%hs' from legacy to the shop.", fileName.c_str());
        Reload();
        return true;
    }

    const std::wstring from = LegacyPathFor(fileName);
    const std::wstring to   = PathFor(fileName);

    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        LOG_WARN("[Companion][Skins] AdminRestore: MoveFileExW %ls -> %ls failed (err=%lu)",
            from.c_str(), to.c_str(), GetLastError());
        return false;
    }

    LOG_BASIC("[Companion][Skins] Restored preset '%hs' from legacy to the shop.", fileName.c_str());
    Reload();
    return true;
}

bool SkinPresetRegistry::AdminDelete(const std::string& fileNameIn)
{
    std::string fileName = SanitizeFileName(fileNameIn);

    if (useMysql()) {
        // Any of the three tables — a retired or content-creator preset
        // can still be deleted for real, same precedence order the file
        // path below uses.
        bool deleted = DbDeleteFrom("skin_presets", fileName) ||
                       DbDeleteFrom("skin_presets_legacy", fileName) ||
                       DbDeleteFrom("content_creators_skins", fileName);
        if (!deleted) {
            LOG_WARN("[Companion][Skins] AdminDelete: no row for %hs in any of the three tables", fileName.c_str());
            return false;
        }
        LOG_WARN("[Companion][Skins] PERMANENTLY deleted preset '%hs'. Any player who owned it has "
            "lost it — ownership is recorded by file name and there is nothing left to resolve.",
            fileName.c_str());
        Reload();
        return true;
    }

    // Any of the three folders — a retired or content-creator preset can
    // still be deleted for real.
    std::wstring path = PathFor(fileName);
    if (!DeleteFileW(path.c_str())) {
        std::wstring legacyPath = LegacyPathFor(fileName);
        if (!DeleteFileW(legacyPath.c_str())) {
            std::wstring ccPath = ContentCreatorPathFor(fileName);
            if (!DeleteFileW(ccPath.c_str())) {
                LOG_WARN("[Companion][Skins] AdminDelete: DeleteFileW failed for %ls, %ls, and %ls (err=%lu)",
                    path.c_str(), legacyPath.c_str(), ccPath.c_str(), GetLastError());
                return false;
            }
        }
    }

    LOG_WARN("[Companion][Skins] PERMANENTLY deleted preset '%hs'. Any player who owned it has "
        "lost it — ownership is recorded by file name and there is nothing left to resolve.",
        fileName.c_str());
    Reload();
    return true;
}

// ── PlayerSkinsCache ─────────────────────────────────────────────────────

void PlayerSkinsCache::ResizeSlots(PlayerSkinsState& state) const
{
    if (!state.customSkinsUnlocked) {
        state.customSlots.clear(); // not unlocked -> no slots, period
        return;
    }

    const auto& cfg = g_companionCfg;
    uint32_t total = cfg.customSkinSlotCount + (uint32_t)std::max(0, state.purchasedExtraSlots);
    total = std::min(total, cfg.customSkinMaxSlots);

    if (state.customSlots.size() != total)
        state.customSlots.resize(total); // grows with unsaved (default) slots, or shrinks dropping any higher-index saved slots if companion.ini's counts went down since this player unlocked
}

PlayerSkinsState PlayerSkinsCache::GetOrLoad(const std::wstring& steamId64)
{
    {
        std::shared_lock<std::shared_mutex> rl(m_mtx);
        auto it = m_cache.find(steamId64);
        if (it != m_cache.end()) return it->second;
    }

    PlayerSkinsState state; // defaults: no presets owned, not unlocked, no custom slots, no reapply prefs, no active skin
    std::string json = ETUM::g_playerStore.PeekSkinsJson(steamId64);
    if (!json.empty()) {
        ETUM::json::JsonValue root;
        if (ETUM::json::Parse(json, root) && root.isObject()) {
            if (const auto* owned = root.arr("ownedPresets")) {
                for (const auto& e : owned->arrVal) state.ownedPresetFileNames.push_back(e.asString());
            }
            state.customSkinsUnlocked = root.bl("customSkinsUnlocked", false);
            state.purchasedExtraSlots = (int32_t)root.num("purchasedExtraSlots", 0);
            state.reapplyOnLogin      = root.bl("reapplyOnLogin", false);
            state.reapplyOnRespawn    = root.bl("reapplyOnRespawn", false);
            state.animatedSkinsUnlocked = root.bl("animatedSkinsUnlocked", false);
            state.animationEnabled      = root.bl("animationEnabled", true);

            if (const auto* active = root.obj("activeSkin")) {
                state.activeSkin.hasActive = true;
                state.activeSkin.type      = active->str("type", "");
                state.activeSkin.presetId  = active->str("presetId", "");
                state.activeSkin.slotIndex = (int32_t)active->num("slotIndex", -1);
            }

            if (const auto* slots = root.arr("customSlots")) {
                for (const auto& e : slots->arrVal) {
                    CustomSkinSlot slot;
                    slot.saved = e.bl("saved", false);
                    if (slot.saved) {
                        if (const auto* colorsObj = e.obj("colors")) slot.colors = ReadSkinColorsJson(*colorsObj);
                        slot.shareCode = e.str("shareCode", "");
                        // validated when it was saved; loaded against the safety bound so lowering
                        // animated_skin_max_colors later doesn't discard animations players already made
                        if (const auto* animObj = e.obj("animation")) {
                            std::string animErr;
                            if (!ParseSkinAnimationNode(*animObj, kAdminMaxColors, slot.animation, animErr))
                                slot.animation = SkinAnimation{};
                        }
                        ApplyAnimationStillColors(slot.colors, slot.animation);   // still colours = first animation colours
                    }
                    state.customSlots.push_back(std::move(slot));
                }
            }
        } else {
            LOG_WARN("[Companion][Skins] skins.json for %ls failed to parse — treating as empty", steamId64.c_str());
        }
    }

    ResizeSlots(state);

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    m_cache[steamId64] = state;
    return state;
}

void PlayerSkinsCache::Persist(const std::wstring& steamId64, const PlayerSkinsState& state)
{
    std::string payload = "{\"ownedPresets\":[";
    for (size_t i = 0; i < state.ownedPresetFileNames.size(); ++i) {
        if (i) payload += ",";
        payload += "\"" + state.ownedPresetFileNames[i] + "\""; // file names are sanitized on write, safe as bare JSON strings
    }
    payload += "],\"customSkinsUnlocked\":" + std::string(state.customSkinsUnlocked ? "true" : "false");
    payload += ",\"purchasedExtraSlots\":" + std::to_string(state.purchasedExtraSlots);
    payload += ",\"reapplyOnLogin\":" + std::string(state.reapplyOnLogin ? "true" : "false");
    payload += ",\"reapplyOnRespawn\":" + std::string(state.reapplyOnRespawn ? "true" : "false");
    payload += ",\"animatedSkinsUnlocked\":" + std::string(state.animatedSkinsUnlocked ? "true" : "false");
    payload += ",\"animationEnabled\":" + std::string(state.animationEnabled ? "true" : "false");

    if (state.activeSkin.hasActive) {
        payload += ",\"activeSkin\":{\"type\":\"" + state.activeSkin.type + "\"";
        if (state.activeSkin.type == "preset")
            payload += ",\"presetId\":\"" + state.activeSkin.presetId + "\""; // preset file names are sanitized, safe as bare JSON strings
        else
            payload += ",\"slotIndex\":" + std::to_string(state.activeSkin.slotIndex);
        payload += "}";
    }

    payload += ",\"customSlots\":[";
    for (size_t i = 0; i < state.customSlots.size(); ++i) {
        if (i) payload += ",";
        const auto& slot = state.customSlots[i];
        payload += "{\"saved\":" + std::string(slot.saved ? "true" : "false");
        if (slot.saved) {
            payload += ",\"colors\":" + BuildSkinColorsJson(slot.colors);
            payload += ",\"shareCode\":\"" + slot.shareCode + "\""; // hex + dashes only, never needs escaping
            if (!slot.animation.Empty()) payload += ",\"animation\":" + BuildSkinAnimationJson(slot.animation);
        }
        payload += "}";
    }
    payload += "]}";

    ETUM::g_playerStore.onSkinsStateChange(steamId64, payload);
}

void PlayerSkinsCache::AddOwnedPreset(const std::wstring& steamId64, const std::string& fileName)
{
    PlayerSkinsState state = GetOrLoad(steamId64);

    // Used to push unconditionally — granting a preset
    // to someone who already owned it (bought it themselves, or granted
    // before) added a SECOND copy of the same fileName to
    // ownedPresetFileNames. Nothing downstream noticed at grant time
    // (every "do they own this" check is existence-based, not a count),
    // but RemoveOwnedPreset below only erases the FIRST match it finds —
    // a duplicate left one copy behind, so a single revoke looked like it
    // silently failed and had to be run twice to actually take the preset
    // away. Surfaced by mass-grant specifically: granting to a whole group
    // where even one member already owned it was enough to corrupt their
    // record, and a group is far likelier to include someone who already
    // has it than a one-off single-target grant is.
    if (std::find(state.ownedPresetFileNames.begin(), state.ownedPresetFileNames.end(), fileName)
        == state.ownedPresetFileNames.end())
    {
        state.ownedPresetFileNames.push_back(fileName);
    }

    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = state;
    }
    Persist(steamId64, state);
}

void PlayerSkinsCache::UnlockCustomSkins(const std::wstring& steamId64)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    state.customSkinsUnlocked = true;
    ResizeSlots(state); // grants companion.ini's customSkinSlotCount slots

    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = state;
    }
    Persist(steamId64, state);
}

void PlayerSkinsCache::UnlockAnimatedSkins(const std::wstring& steamId64)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    state.animatedSkinsUnlocked = true;
    state.animationEnabled = true;   // a fresh unlock starts switched on
    { std::unique_lock<std::shared_mutex> wl(m_mtx); m_cache[steamId64] = state; }
    Persist(steamId64, state);
}

void PlayerSkinsCache::LockAnimatedSkins(const std::wstring& steamId64)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    state.animatedSkinsUnlocked = false;
    { std::unique_lock<std::shared_mutex> wl(m_mtx); m_cache[steamId64] = state; }
    Persist(steamId64, state);
}

void PlayerSkinsCache::SetAnimationEnabled(const std::wstring& steamId64, bool enabled)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    state.animationEnabled = enabled;
    { std::unique_lock<std::shared_mutex> wl(m_mtx); m_cache[steamId64] = state; }
    Persist(steamId64, state);
}

bool PlayerSkinsCache::RemoveOwnedPreset(const std::wstring& steamId64, const std::string& fileName)
{
    PlayerSkinsState state = GetOrLoad(steamId64);

    // erase-remove (strips EVERY match), not
    // find+erase-one. AddOwnedPreset above no longer creates duplicates
    // going forward, but this is the self-healing half of the fix — any
    // player who already picked up a duplicate before that fix landed
    // gets fully cleaned up by a single revoke here, rather than still
    // needing a second click to remove what should never have been two
    // entries in the first place.
    auto newEnd = std::remove(state.ownedPresetFileNames.begin(), state.ownedPresetFileNames.end(), fileName);
    if (newEnd == state.ownedPresetFileNames.end()) return false; // no match at all — nothing to revoke
    state.ownedPresetFileNames.erase(newEnd, state.ownedPresetFileNames.end());

    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = state;
    }
    Persist(steamId64, state);
    return true;
}

void PlayerSkinsCache::LockCustomSkins(const std::wstring& steamId64)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    state.customSkinsUnlocked = false;

    // Deliberately NOT clearing customSlots. The player's saved palettes
    // stay on disk: revoking access and destroying somebody's work are
    // different actions, and only one of them was asked for. Re-granting
    // the unlock brings their skins back exactly as they were.
    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = state;
    }
    Persist(steamId64, state);
}

bool PlayerSkinsCache::RemoveExtraSlot(const std::wstring& steamId64)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    if (state.purchasedExtraSlots <= 0) return false;

    state.purchasedExtraSlots -= 1;
    ResizeSlots(state);

    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = state;
    }
    Persist(steamId64, state);
    return true;
}

void PlayerSkinsCache::BuyExtraSlot(const std::wstring& steamId64)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    state.purchasedExtraSlots += 1;
    ResizeSlots(state);

    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = state;
    }
    Persist(steamId64, state);
}

void PlayerSkinsCache::SaveCustomSlot(const std::wstring& steamId64, int32_t slotIndex,
    const SkinColors& colors, const std::string& shareCode, const SkinAnimation* animation)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    if (slotIndex < 0 || (size_t)slotIndex >= state.customSlots.size()) {
        LOG_WARN("[Companion][Skins] SaveCustomSlot: slotIndex %d out of range (have %zu) for %ls — ignored",
            slotIndex, state.customSlots.size(), steamId64.c_str());
        return; // caller (handleSaveCustomSkin) is expected to have already bounds-checked; this is a last-resort guard, not the primary check
    }

    state.customSlots[slotIndex].saved = true;
    state.customSlots[slotIndex].colors = colors;
    state.customSlots[slotIndex].shareCode = shareCode;
    if (animation) state.customSlots[slotIndex].animation = *animation;   // nullptr = keep what the slot has
    ApplyAnimationStillColors(state.customSlots[slotIndex].colors, state.customSlots[slotIndex].animation);

    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = state;
    }
    Persist(steamId64, state);
}

void PlayerSkinsCache::ClearCustomSlot(const std::wstring& steamId64, int32_t slotIndex)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    if (slotIndex < 0 || (size_t)slotIndex >= state.customSlots.size()) {
        LOG_WARN("[Companion][Skins] ClearCustomSlot: slotIndex %d out of range (have %zu) for %ls — ignored",
            slotIndex, state.customSlots.size(), steamId64.c_str());
        return;
    }

    state.customSlots[slotIndex] = CustomSkinSlot{}; // back to saved=false, default colors, empty shareCode

    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = state;
    }
    Persist(steamId64, state);
}

void PlayerSkinsCache::SetReapplyPrefs(const std::wstring& steamId64, bool onLogin, bool onRespawn)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    state.reapplyOnLogin = onLogin;
    state.reapplyOnRespawn = onRespawn;

    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = state;
    }
    Persist(steamId64, state);
}

void PlayerSkinsCache::SetActiveSkin(const std::wstring& steamId64, const ActiveSkinRef& ref)
{
    PlayerSkinsState state = GetOrLoad(steamId64);
    state.activeSkin = ref;

    {
        std::unique_lock<std::shared_mutex> wl(m_mtx);
        m_cache[steamId64] = state;
    }
    Persist(steamId64, state);
}

// ── Live, in-place apply ─────────────────────────────────────────────────

bool ApplyColorsToLivePawn(uintptr_t pawnAddr, const SkinColors& colors, std::string& outError)
{
    uint32_t custOff = ETUM::g_cfg.offsets.char_CustomizerData;
    if (custOff == 0) {
        outError = "NOT_CONFIGURED";
        LOG_WARN("[Companion][Skins] ApplyColorsToLivePawn: char_CustomizerData is unconfigured (0) — "
            "see mod_config.h's own comment on this offset. Refusing rather than writing through 0x0.");
        return false;
    }
    if (!pawnAddr) {
        outError = "WRITE_FAILED";
        return false;
    }

    // [Admin free-cam crash] The single most dangerous write in the mod,
    // and until now completely unguarded on pawn type.
    //
    // Below this point we perform 40 float writes spanning
    // pawnAddr+0x1470 to roughly pawnAddr+0x1538. On a dinosaur that is
    // FCustomizerDataBase's colour block. On an admin free-cam pawn
    // (BP_AdminPawn_C -> TIAdminPawn -> SpectatorPawn), whose last
    // property Camera ends the allocation at about 0x3C8, it is ~4.4KB
    // PAST THE END of the object — 160 bytes written into whatever heap
    // allocation happens to follow.
    //
    // mem::safeWrite does not save us here: the page is mapped, so every
    // write succeeds and returns true. Nothing fails, nothing logs, and
    // the corruption surfaces later somewhere unrelated. That matches the
    // observed crash exactly — a fault deep in the game's own float code
    // with no mod frames on any thread's stack, minutes after a free-cam
    // transition.
    //
    // Guarded at this choke point rather than only at the callers because
    // this has several (auto-reapply on pawn change, and the admin/player
    // skin-apply handlers in mod_companion_server.cpp), and guarding them
    // individually is how the capture path stayed broken for so long.
    {
        const auto kind = OffsetScanner::ClassifyPawn(pawnAddr);
        if (kind != OffsetScanner::PawnKind::Dinosaur) {
            outError = "NOT_A_DINOSAUR";
            LOG_WARN("[Companion][Skins] Refusing to write customizer colours to pawn 0x%llX — "
                "it is %s, not a TIDinosaurBase. These writes land ~4KB past the end of a "
                "non-dinosaur pawn and corrupt adjacent heap.",
                (unsigned long long)pawnAddr,
                kind == OffsetScanner::PawnKind::NotDinosaur ? "a non-dinosaur pawn (admin free-cam or similar)"
                                                             : "unclassifiable");
            return false;
        }
    }

    uintptr_t custBase = pawnAddr + custOff;

    // Patch ONLY the 10 color blocks — see this file's own header comment
    // for why nothing else in the struct is touched here.
    for (const auto& f : kFields) {
        const LinearColorSnap& c = colors.*f.member;
        if (!mem::safeWrite(custBase + f.custOffset,                  c.r)) { outError = "WRITE_FAILED"; return false; }
        if (!mem::safeWrite(custBase + f.custOffset + sizeof(float),   c.g)) { outError = "WRITE_FAILED"; return false; }
        if (!mem::safeWrite(custBase + f.custOffset + sizeof(float)*2, c.b)) { outError = "WRITE_FAILED"; return false; }
        if (!mem::safeWrite(custBase + f.custOffset + sizeof(float)*3, c.a)) { outError = "WRITE_FAILED"; return false; }
    }

    return true;
}

// One field of the colour block. Same guards as ApplyColorsToLivePawn - and the
// ClassifyPawn check matters MORE here than there, because this runs on a timer for as long as an
// animated skin is active, not once per button press.
bool ApplyFieldToLivePawn(uintptr_t pawnAddr, const std::string& fieldKey,
                          float r, float g, float b, float a, std::string& outError)
{
    const uint32_t custOff = ETUM::g_cfg.offsets.char_CustomizerData;
    if (custOff == 0) { outError = "NOT_CONFIGURED"; return false; }
    if (!pawnAddr)    { outError = "WRITE_FAILED";   return false; }
    if (OffsetScanner::ClassifyPawn(pawnAddr) != OffsetScanner::PawnKind::Dinosaur) { outError = "NOT_A_DINOSAUR"; return false; }

    // The engine treats EXACTLY (0,0,0) on markings/body/flank/underbelly as "unset" and skips the colour
    // - the old "black won't apply" bug, worked around for static skins by NormalizeBlackSkinColors (see
    // its long comment above). That runs when a SkinColors is READ; this path writes straight to the pawn
    // and so has to apply the same nudge itself. Without it an animation passing through black on one
    // of those four fields simply stops applying for that frame.
    if ((fieldKey == "markingsColor" || fieldKey == "bodyColor" || fieldKey == "flankColor" || fieldKey == "underbellyColor") &&
        r == 0.0f && g == 0.0f && b == 0.0f)
        r = g = b = 1.0f / 255.0f;

    for (const auto& f : kFields) {
        if (fieldKey != f.jsonKey) continue;
        const uintptr_t base = pawnAddr + custOff + f.custOffset;
        if (!mem::safeWrite(base,                     r) || !mem::safeWrite(base + sizeof(float),     g) ||
            !mem::safeWrite(base + sizeof(float) * 2, b) || !mem::safeWrite(base + sizeof(float) * 3, a)) {
            outError = "WRITE_FAILED";
            return false;
        }
        return true;
    }
    outError = "BAD_FIELD";
    return false;
}

// ── Auto-reapply on login/respawn ────────────────────────────────────────
// See this function's own declaration comment
// for the full design rationale. File-local last-seen-pawn tracking — a
// small, dedicated mutex rather than reusing PlayerSkinsCache's own
// m_mtx, since this has nothing to do with persisted skin state, just an
// in-memory "have I seen this pawn before" fact that resets on process
// restart same as everything else in this project's in-memory caches.
namespace {
    std::mutex g_lastPawnMutex;
    std::unordered_map<std::wstring, uintptr_t> g_lastPawnBySteamId;
}

void CheckAutoReapplyForPlayer(const std::wstring& steamId64, uintptr_t controllerAddr)
{
    if (!controllerAddr) return;

    uintptr_t pawnAddr = 0;
    mem::safeRead(controllerAddr + ETUM::g_cfg.offsets.ctrl_Pawn, pawnAddr);

    // [Admin free-cam crash] Entering or leaving admin free-cam IS a pawn
    // change, so without this the transition looked exactly like a
    // respawn and drove a full colour re-apply straight into the admin
    // pawn. Returning WITHOUT recording the admin pawn as "last seen" is
    // deliberate and is the other half of the fix: the tracked address
    // stays on the real dinosaur, so coming back out of free-cam to the
    // same dinosaur is correctly seen as no change at all rather than as
    // a respawn needing a re-apply.
    if (pawnAddr && OffsetScanner::ClassifyPawn(pawnAddr) != OffsetScanner::PawnKind::Dinosaur)
        return;

    bool isLogin = false;
    bool pawnChanged = false;
    {
        std::lock_guard<std::mutex> lock(g_lastPawnMutex);
        auto it = g_lastPawnBySteamId.find(steamId64);

        if (!pawnAddr) {
            // No live pawn right now (menu, dead, loading screen, etc.) —
            // forget any tracked address so their NEXT live pawn is
            // correctly detected as fresh, whichever of login/respawn it
            // turns out to be. Nothing to react to this tick.
            if (it != g_lastPawnBySteamId.end()) g_lastPawnBySteamId.erase(it);
            return;
        }

        isLogin = (it == g_lastPawnBySteamId.end());
        pawnChanged = isLogin || (it->second != pawnAddr);
        g_lastPawnBySteamId[steamId64] = pawnAddr; // update regardless of what happens below
    }

    if (!pawnChanged) return; // same pawn as last tick — nothing to do
    bool isRespawn = !isLogin;

    auto state = g_playerSkins.GetOrLoad(steamId64);
    if (!state.activeSkin.hasActive) return;
    if (isLogin && !state.reapplyOnLogin) return;
    if (isRespawn && !state.reapplyOnRespawn) return;

    const auto& cfg = g_companionCfg;
    SkinColors colors;
    bool found = false;

    if (state.activeSkin.type == "preset") {
        auto preset = g_skinPresets.FindByFileName(state.activeSkin.presetId);
        bool stillOwned = std::find(state.ownedPresetFileNames.begin(), state.ownedPresetFileNames.end(),
            state.activeSkin.presetId) != state.ownedPresetFileNames.end();
        if (preset.has_value() && stillOwned) {
            colors = preset->colors;
            found = true;
        }
    } else if (state.activeSkin.type == "custom") {
        if (cfg.customSkinsEnabled && state.customSkinsUnlocked &&
            state.activeSkin.slotIndex >= 0 && (size_t)state.activeSkin.slotIndex < state.customSlots.size() &&
            state.customSlots[state.activeSkin.slotIndex].saved) {
            colors = state.customSlots[state.activeSkin.slotIndex].colors;
            found = true;
        }
    }
    if (!found) return; // active skin reference points at something no longer valid (deleted preset, cleared slot, admin-disabled) — silently do nothing rather than error at a player with no UI open to see it

    std::string applyError; // best-effort — see this function's own header comment on why failures aren't logged loudly
    if (ApplyColorsToLivePawn(pawnAddr, colors, applyError))
        SkinAnimatorNoteApplied(steamId64, pawnAddr);   // this pawn now carries the skin
}

} // namespace ETUM::companion
