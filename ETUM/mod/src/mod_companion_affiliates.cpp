// ============================================================
// PURPOSE: AffiliateRegistry implementation. See mod_companion_affiliates.h.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include "mod_companion_affiliates.h"
#include "mod_ini_reader.h"
#include "mod_logger.h"
#include "mod_mysql_wide.h" // anim_* columns on the affiliates row
#include "mod_features.h"  // FeatureId::MySQLMirroring
#include "mod_config.h"    // InjConfig g_cfg — mysqlHost/Port/User/Password/Database
#include <unordered_map>
#include <cstdlib>         // strtod — ReloadFromDb parsing numeric columns back out
#include <cstring>         // _stricmp — Transfer name normalisation

namespace ETUM { extern InjConfig g_cfg; } // [standing convention] no header-level extern, see mod_dino_folders.cpp's own copy of this line

namespace ETUM::companion {

// skin_colors_json
// round-trip now goes through mod_dino_skins.h's own BuildSkinColorsJson/
// ParseSkinColorsJson rather than a second, hand-rolled implementation —
// those already exist, are already used for skins.json's own on-disk
// format, and use the established "maleDisplayColor" etc. full-name keys.
// (An earlier version of this file had its own short-keyed
// SkinColorsToJson/SkinColorsFromJson — replaced before it shipped
// anywhere outside this table, to avoid two different JSON shapes for the
// same 10-field struct existing in the codebase.)

AffiliateRegistry g_companionAffiliates;

// ── Helpers ──────────────────────────────────────────────────────────────

std::string AffiliateRegistry::SanitizeFileName(const std::string& raw)
{
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|')
            continue; // strip Windows-reserved path characters outright
        out.push_back(c);
    }
    if (out.empty()) out = "affiliate";
    return out;
}

std::wstring AffiliateRegistry::PathFor(const std::string& sanitizedFileName) const
{
    std::wstring name(sanitizedFileName.begin(), sanitizedFileName.end());
    if (name.size() < 4 || name.compare(name.size() - 4, 4, L".ini") != 0)
        name += L".ini";
    return m_dir + L"\\" + name;
}

bool AffiliateRegistry::WriteRecordFile(const std::wstring& path, const AffiliateRecord& recIn) const
{
    AffiliateRecord rec = recIn;                                          // still colours = first animation colours
    ETUM::companion::ApplyAnimationStillColors(rec.skinColors, rec.skinAnimation);
    ini::IniReader w; // in-memory only until saveAs() below — see IniReader's own header
    w.setString("affiliate", "Content_Creator_Name",     rec.name);
    w.setString("affiliate", "Content_Creator_Link",     rec.link);
    w.setString("affiliate", "Platform",                 rec.platform);
    w.setString("affiliate", "Content_Type",             rec.contentType);
    w.setString("affiliate", "Content_Creator_Skin",     rec.skin);
    w.setString("affiliate", "Content_Creator_SteamId",  rec.steamId64);
    w.setString("affiliate", "Affiliate_Status",         rec.status);
    w.setString("affiliate", "Points_Per_Hour",          std::to_string(rec.pointsPerHour));
    w.setString("affiliate", "Points_Multiplier",        std::to_string(rec.pointsMultiplier));
    w.setString("affiliate", "Skin_Unlock_Watch_Hours",  std::to_string(rec.skinUnlockWatchHours));
    // the actual colors behind Content_Creator_Skin, see
    // AffiliateRecord::skinColors' own comment (mod_companion_affiliates.h).
    // keyPrefix="Skin_" so these 40 fields (10 colors x 4 channels) live
    // alongside everything else in "[affiliate]" without any name clash —
    // "Skin_MaleDisplayColor_R" etc.
    if (!rec.skinScreenshot.empty()) w.setString("affiliate", "Skin_Screenshot", rec.skinScreenshot);
    WriteSkinColorsToIni(w, "affiliate", rec.skinColors, "Skin_");
    WriteSkinAnimationToIni(w, rec.skinAnimation);   // separate [animation] section, only when there is one
    return w.saveAs(path);
}

bool AffiliateRegistry::ParseRecordFile(const std::wstring& path, const std::string& fileNameOnly, AffiliateRecord& out)
{
    ini::IniReader r;
    if (!r.load(path)) return false;

    out.fileName      = fileNameOnly;
    out.name          = r.getString("affiliate", "Content_Creator_Name", "");
    out.link          = r.getString("affiliate", "Content_Creator_Link", "");
    out.platform      = r.getString("affiliate", "Platform", "");
    out.contentType   = r.getString("affiliate", "Content_Type", "");
    out.skin          = r.getString("affiliate", "Content_Creator_Skin", "");
    out.steamId64     = r.getString("affiliate", "Content_Creator_SteamId", "");
    out.status        = r.getString("affiliate", "Affiliate_Status", "affiliate");
    out.pointsPerHour       = r.getFloat("affiliate", "Points_Per_Hour", 0.0);
    out.pointsMultiplier    = r.getFloat("affiliate", "Points_Multiplier", 1.0);
    out.skinUnlockWatchHours = r.getFloat("affiliate", "Skin_Unlock_Watch_Hours", 0.0);
    out.skinColors = ReadSkinColorsFromIni(r, "affiliate", "Skin_");
    {   // re-validated on load, same as presets
        std::string shot;
        out.skinScreenshot = ETUM::companion::NormalizeScreenshotUrl(r.getString("affiliate", "Skin_Screenshot", ""), shot) ? shot : std::string();
    }
    ReadSkinAnimationFromIni(r, out.skinAnimation);
    ETUM::companion::ApplyAnimationStillColors(out.skinColors, out.skinAnimation);
    return true;
}

void AffiliateRegistry::WriteTemplateFile() const
{
    // Written directly rather than through WriteRecordFile/IniReader —
    // IniReader has no comment support at all (see mod_ini_reader.h: plain
    // key/value entries only), and the whole point of this file is to tell
    // an admin what each field's valid values actually ARE, not just show
    // one example combination. AdminUpdate() on this same file later (if
    // an admin edits it via the app) DOES go back through IniReader and
    // will strip these comments on save — that's an accepted tradeoff:
    // comments help at the "here's a reference to copy from" stage, and
    // once a record is actively managed through the app there's no longer
    // a comment to strip that mattered.
    static const char kTemplate[] =
        "[affiliate]\r\n"
        "; -- Reference for every field below -- see README section 13.2 for the full write-up --\r\n"
        "\r\n"
        "Content_Creator_Name = Example Creator\r\n"
        "; Free text -- whatever you want shown as this creator's display name.\r\n"
        "\r\n"
        "Content_Creator_Link = https://twitch.tv/exampleuser\r\n"
        "; The page players open when they click this creator (section 13.5). MUST be a\r\n"
        "; YouTube PLAYLIST link specifically if Content_Type below is Videos (a\r\n"
        "; single video URL will NOT work for that mode) -- any normal watch page\r\n"
        "; link is fine if Content_Type is Livestreams.\r\n"
        "\r\n"
        "Platform = Twitch\r\n"
        "; One of: Youtube | Twitch | Kick\r\n"
		"; Kick is currently a planned support but it lacks API for playback tracking\r\n"
        "\r\n"
        "Content_Type = Livestreams\r\n"
        "; One of: Videos | Livestreams\r\n"
        ";   Videos      -> Content_Creator_Link must be a YouTube playlist; the\r\n"
        ";                  app tracks real playback position/state to know when\r\n"
        ";                  the player is actually playing.\r\n"
        ";   Livestreams -> Content_Creator_Link opens directly; watch-time just\r\n"
        ";                  requires the viewer to be open and the app focused,\r\n"
        ";                  no playback-position tracking (works for any Platform).\r\n"
        "\r\n"
        "Content_Creator_Skin = ExampleSkinName\r\n"
        "; Point Shop item name for quick-access to this creator's associated\r\n"
        "; skin. Leave blank if this creator has no associated quick-access skin.\r\n"
        "; The Skin_* color fields further down are the ACTUAL colors behind\r\n"
        "; this name -- shown as a preview on the Content Creator Skins page\r\n"
        "; and (if affiliate protection is on) checked against player-made\r\n"
        "; custom skins so this palette can't just be recreated for free.\r\n"
        "\r\n"
        "Content_Creator_SteamId = 76561198000000000\r\n"
        "; This creator's own SteamID64. Confirms they're logged in to the\r\n"
        "; server for any \"active affiliate only\" gating, AND is the ownership\r\n"
        "; key for section 13.7 self-service editing -- whichever companion session's\r\n"
        "; own SteamID matches THIS value is the only one allowed to self-edit\r\n"
        "; this specific record. Leave blank until the creator is confirmed.\r\n"
        "\r\n"
        "Affiliate_Status = example\r\n"
        "; One of: dev | affiliate | ex_affiliate | featured_streamer | example\r\n"
        ";   dev               -> internal/staff\r\n"
        ";   affiliate         -> normal active affiliate\r\n"
        ";   ex_affiliate      -> parted on good terms, kept listed, usually\r\n"
        ";                        reduced/no ongoing point accrual\r\n"
        ";   featured_streamer -> a content creator you like or want to advertise and is unrelated to the server.\r\n"
        ";   example           -> RESERVED for this seeded template only. Never\r\n"
        ";                        assign this to a real creator -- it's specifically\r\n"
        ";                        what LIST_AFFILIATES filters out of the\r\n"
        ";                        player-facing directory. Change this to one of\r\n"
        ";                        the four real values above to actually use this\r\n"
        ";                        entry, or just delete this file and make a new\r\n"
        ";                        one -- either way works.\r\n"
        "\r\n"
        "Points_Per_Hour = 10\r\n"
        "; Points earned per watch-time milestone hour for this creator's\r\n"
        "; Affiliate_Status tier. Whole number or decimal, e.g. 10 or 7.5.\r\n"
        "\r\n"
        "Points_Multiplier = 1.0\r\n"
        "; Multiplier applied on top of Points_Per_Hour for this specific\r\n"
        "; creator (on top of whatever their status tier already grants).\r\n"
        "; 1.0 = no change, 2.0 = double, 0.5 = half, etc.\r\n"
        "\r\n"
        "Skin_Unlock_Watch_Hours = 0\r\n"
        "; Hours of THIS creator's watch time a player needs before\r\n"
        "; Content_Creator_Skin above unlocks for them (once that unlock\r\n"
        "; check is built -- section 16.2 item 3, this field just stores\r\n"
        "; the threshold for now). 0 = disabled, no watch-time unlock for\r\n"
        "; this creator's skin. Per-creator on purpose, not a global\r\n"
        "; setting -- different creators/tiers can reasonably want\r\n"
        "; different bars.\r\n"
        "\r\n"
        "; The 10 color fields below (each split into _R/_G/_B/_A, 0.0-1.0\r\n"
        "; floats) are the actual colors behind Content_Creator_Skin above --\r\n"
        "; same shape/meaning as a skin_presets\\*.ini file's own color\r\n"
        "; fields, just prefixed Skin_ here since they share this section\r\n"
        "; with everything else above. Leave at 0/0/0 (or just delete these\r\n"
        "; lines) if Content_Creator_Skin is blank -- nothing reads them\r\n"
        "; when there's no skin name to attach them to.\r\n"
        "\r\n"
        "Skin_MaleDisplayColor_R = 0.25\r\n"
        "Skin_MaleDisplayColor_G = 0.10\r\n"
        "Skin_MaleDisplayColor_B = 0.10\r\n"
        "Skin_MaleDisplayColor_A = 1.0\r\n"
        "\r\n"
        "Skin_MarkingsColor_R = 0.07\r\n"
        "Skin_MarkingsColor_G = 0.09\r\n"
        "Skin_MarkingsColor_B = 0.07\r\n"
        "Skin_MarkingsColor_A = 1.0\r\n"
        "\r\n"
        "Skin_BodyColor_R = 0.44\r\n"
        "Skin_BodyColor_G = 0.57\r\n"
        "Skin_BodyColor_B = 0.18\r\n"
        "Skin_BodyColor_A = 1.0\r\n"
        "\r\n"
        "Skin_FlankColor_R = 0.17\r\n"
        "Skin_FlankColor_G = 0.20\r\n"
        "Skin_FlankColor_B = 0.09\r\n"
        "Skin_FlankColor_A = 1.0\r\n"
        "\r\n"
        "Skin_UnderbellyColor_R = 0.39\r\n"
        "Skin_UnderbellyColor_G = 0.37\r\n"
        "Skin_UnderbellyColor_B = 0.25\r\n"
        "Skin_UnderbellyColor_A = 1.0\r\n"
        "\r\n"
        "Skin_TeethColor_R = 0.35\r\n"
        "Skin_TeethColor_G = 0.25\r\n"
        "Skin_TeethColor_B = 0.17\r\n"
        "Skin_TeethColor_A = 1.0\r\n"
        "\r\n"
        "Skin_MouthColor_R = 0.40\r\n"
        "Skin_MouthColor_G = 0.22\r\n"
        "Skin_MouthColor_B = 0.18\r\n"
        "Skin_MouthColor_A = 1.0\r\n"
        "\r\n"
        "Skin_ClawsColor_R = 0.35\r\n"
        "Skin_ClawsColor_G = 0.25\r\n"
        "Skin_ClawsColor_B = 0.17\r\n"
        "Skin_ClawsColor_A = 1.0\r\n"
        "\r\n"
        "Skin_Detail1Color_R = 0.0\r\n"
        "Skin_Detail1Color_G = 0.0\r\n"
        "Skin_Detail1Color_B = 0.0\r\n"
        "Skin_Detail1Color_A = 1.0\r\n"
        "\r\n"
        "Skin_EyesColor_R = 0.0\r\n"
        "Skin_EyesColor_G = 0.0\r\n"
        "Skin_EyesColor_B = 0.0\r\n"
        "Skin_EyesColor_A = 1.0\r\n";

    std::wstring path = m_dir + L"\\example_creator.ini";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        LOG_WARN("[Companion][Affiliates] Could not write example_creator.ini template (err=%lu)", GetLastError());
        return;
    }
    DWORD written = 0;
    WriteFile(h, kTemplate, (DWORD)(sizeof(kTemplate) - 1), &written, nullptr);
    CloseHandle(h);
}

std::wstring AffiliateRegistry::SeededMarkerPath() const
{
    return m_dir + L"\\_affiliates_seeded.marker";
}

// ── MySQL ────────────────────────────

bool AffiliateRegistry::useMysql() const
{
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) return false;
    return m_mysql.EnsurePing();
}

bool AffiliateRegistry::DbRecordExists(const std::string& fileName) const
{
    ETUM::mysql::ResultSet rs;
    std::string sql = "SELECT 1 FROM affiliates WHERE file_name = '" + m_mysql.Escape(fileName) + "' LIMIT 1";
    if (!m_mysql.Query(sql, &rs)) return false;
    return !rs.empty();
}

// skin_colors_json split into 40 real
// columns (10 colors x r/g/b/a) — same "every JSON field is its own
// column" change as the dino snapshot tables, applied here since this
// was one of the JSON blobs flagged as missed the first time around.
// BuildSkinColorsJson/ParseSkinColorsJson (mod_dino_skins.h) are no
// longer used for the DB round-trip at all — binds go straight from the
// SkinColors struct's own fields now, no JSON step in between.
bool AffiliateRegistry::DbUpsertRecord(const std::string& fileName, const AffiliateRecord& recIn) const
{
    AffiliateRecord rec = recIn;                                          // still colours = first animation colours
    ETUM::companion::ApplyAnimationStillColors(rec.skinColors, rec.skinAnimation);
    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare(
        "INSERT INTO affiliates (file_name, name, link, platform, content_type, skin_name, "
        "maleDisplayColor_r, maleDisplayColor_g, maleDisplayColor_b, maleDisplayColor_a, "
        "markingsColor_r, markingsColor_g, markingsColor_b, markingsColor_a, "
        "bodyColor_r, bodyColor_g, bodyColor_b, bodyColor_a, "
        "flankColor_r, flankColor_g, flankColor_b, flankColor_a, "
        "underbellyColor_r, underbellyColor_g, underbellyColor_b, underbellyColor_a, "
        "teethColor_r, teethColor_g, teethColor_b, teethColor_a, "
        "mouthColor_r, mouthColor_g, mouthColor_b, mouthColor_a, "
        "clawsColor_r, clawsColor_g, clawsColor_b, clawsColor_a, "
        "detail1Color_r, detail1Color_g, detail1Color_b, detail1Color_a, "
        "eyesColor_r, eyesColor_g, eyesColor_b, eyesColor_a, "
        "steam_id64, status, points_per_hour, points_multiplier, skin_unlock_watch_hours) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON DUPLICATE KEY UPDATE name=VALUES(name), link=VALUES(link), platform=VALUES(platform), "
        "content_type=VALUES(content_type), skin_name=VALUES(skin_name), "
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
        "eyesColor_b=VALUES(eyesColor_b), eyesColor_a=VALUES(eyesColor_a), "
        "steam_id64=VALUES(steam_id64), status=VALUES(status), points_per_hour=VALUES(points_per_hour), "
        "points_multiplier=VALUES(points_multiplier), skin_unlock_watch_hours=VALUES(skin_unlock_watch_hours)"))
    {
        LOG_WARN("[Companion][Affiliates] DbUpsertRecord prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(fileName);
    st.BindString(rec.name);
    st.BindString(rec.link);
    st.BindString(rec.platform);
    st.BindString(rec.contentType);
    st.BindString(rec.skin);
    st.BindDouble(rec.skinColors.maleDisplayColor.r);
    st.BindDouble(rec.skinColors.maleDisplayColor.g);
    st.BindDouble(rec.skinColors.maleDisplayColor.b);
    st.BindDouble(rec.skinColors.maleDisplayColor.a);
    st.BindDouble(rec.skinColors.markingsColor.r);
    st.BindDouble(rec.skinColors.markingsColor.g);
    st.BindDouble(rec.skinColors.markingsColor.b);
    st.BindDouble(rec.skinColors.markingsColor.a);
    st.BindDouble(rec.skinColors.bodyColor.r);
    st.BindDouble(rec.skinColors.bodyColor.g);
    st.BindDouble(rec.skinColors.bodyColor.b);
    st.BindDouble(rec.skinColors.bodyColor.a);
    st.BindDouble(rec.skinColors.flankColor.r);
    st.BindDouble(rec.skinColors.flankColor.g);
    st.BindDouble(rec.skinColors.flankColor.b);
    st.BindDouble(rec.skinColors.flankColor.a);
    st.BindDouble(rec.skinColors.underbellyColor.r);
    st.BindDouble(rec.skinColors.underbellyColor.g);
    st.BindDouble(rec.skinColors.underbellyColor.b);
    st.BindDouble(rec.skinColors.underbellyColor.a);
    st.BindDouble(rec.skinColors.teethColor.r);
    st.BindDouble(rec.skinColors.teethColor.g);
    st.BindDouble(rec.skinColors.teethColor.b);
    st.BindDouble(rec.skinColors.teethColor.a);
    st.BindDouble(rec.skinColors.mouthColor.r);
    st.BindDouble(rec.skinColors.mouthColor.g);
    st.BindDouble(rec.skinColors.mouthColor.b);
    st.BindDouble(rec.skinColors.mouthColor.a);
    st.BindDouble(rec.skinColors.clawsColor.r);
    st.BindDouble(rec.skinColors.clawsColor.g);
    st.BindDouble(rec.skinColors.clawsColor.b);
    st.BindDouble(rec.skinColors.clawsColor.a);
    st.BindDouble(rec.skinColors.detail1Color.r);
    st.BindDouble(rec.skinColors.detail1Color.g);
    st.BindDouble(rec.skinColors.detail1Color.b);
    st.BindDouble(rec.skinColors.detail1Color.a);
    st.BindDouble(rec.skinColors.eyesColor.r);
    st.BindDouble(rec.skinColors.eyesColor.g);
    st.BindDouble(rec.skinColors.eyesColor.b);
    st.BindDouble(rec.skinColors.eyesColor.a);
    st.BindString(rec.steamId64);
    st.BindString(rec.status);
    st.BindDouble(rec.pointsPerHour);
    st.BindDouble(rec.pointsMultiplier);
    st.BindDouble(rec.skinUnlockWatchHours);
    if (!st.Execute()) {
        LOG_WARN("[Companion][Affiliates] DbUpsertRecord execute failed: %hs", st.LastError().c_str());
        return false;
    }
    // The creator's animation lives in anim_* columns of the SAME row (columns added on first
    // use; any anim_* column the creator no longer uses is set NULL) - same layout as the skin preset tables.
    {
        std::vector<ETUM::mysql::wide::Cell> cells;
        for (const auto& cell : ETUM::companion::BuildSkinAnimationColumns(rec.skinAnimation)) cells.push_back({ cell.name, cell.type, cell.sql });
        ETUM::mysql::wide::UpdateManagedColumns(m_mysql, "affiliates", "file_name", "'" + m_mysql.Escape(fileName) + "'", std::move(cells), "anim_");
    }
    {   // one managed column, added on first use; NULL when none
        std::vector<ETUM::mysql::wide::Cell> shot;
        shot.push_back({ "shot_url", "VARCHAR(512)", rec.skinScreenshot.empty() ? std::string("NULL") : "'" + m_mysql.Escape(rec.skinScreenshot) + "'" });
        ETUM::mysql::wide::UpdateManagedColumns(m_mysql, "affiliates", "file_name", "'" + m_mysql.Escape(fileName) + "'", std::move(shot), "shot_");
    }
    return true;
}

bool AffiliateRegistry::DbSeededMarkerExists() const
{
    ETUM::mysql::ResultSet rs;
    if (!m_mysql.Query("SELECT 1 FROM seed_markers WHERE marker_name = 'affiliates' LIMIT 1", &rs)) return false;
    return !rs.empty();
}

void AffiliateRegistry::DbWriteSeededMarker() const
{
    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("INSERT INTO seed_markers (marker_name, seeded_at) VALUES ('affiliates', NOW(3)) "
                     "ON DUPLICATE KEY UPDATE marker_name = marker_name"))
    {
        LOG_WARN("[Companion][Affiliates] DbWriteSeededMarker prepare failed: %hs", st.LastError().c_str());
        return;
    }
    if (!st.Execute())
        LOG_WARN("[Companion][Affiliates] DbWriteSeededMarker execute failed: %hs", st.LastError().c_str());
}

// skin_colors_json read side — see
// DbUpsertRecord's own comment on the write side. SELECT * rather than a
// named column list since the 40 color columns would make that list
// unwieldy for no real benefit (the idx() lookups below are by name
// regardless, so column order in the result set doesn't matter).
bool AffiliateRegistry::DbLoadAll(std::vector<AffiliateRecord>& loaded) const
{
    ETUM::mysql::ResultSet rs;
    if (!m_mysql.Query("SELECT * FROM affiliates", &rs)) {
        LOG_WARN("[Companion][Affiliates] DbLoadAll query failed");
        return false;
    }

    const auto& cols = rs.columnNames();
    auto idx = [&cols](const char* name) -> size_t {
        for (size_t i = 0; i < cols.size(); ++i) if (cols[i] == name) return i;
        return SIZE_MAX;
    };
    size_t cFile = idx("file_name"), cName = idx("name"), cLink = idx("link"), cPlat = idx("platform"),
           cType = idx("content_type"), cSkin = idx("skin_name"),
           cSteam = idx("steam_id64"), cStatus = idx("status"), cPph = idx("points_per_hour"),
           cMult = idx("points_multiplier"), cUnlock = idx("skin_unlock_watch_hours");

    struct ColorCols { size_t r, g, b, a; };
    auto colorIdx = [&idx](const char* prefix) -> ColorCols {
        return { idx((std::string(prefix) + "_r").c_str()), idx((std::string(prefix) + "_g").c_str()),
                 idx((std::string(prefix) + "_b").c_str()), idx((std::string(prefix) + "_a").c_str()) };
    };
    ColorCols cMale = colorIdx("maleDisplayColor"), cMark = colorIdx("markingsColor"), cBody = colorIdx("bodyColor"),
              cFlank = colorIdx("flankColor"), cUnder = colorIdx("underbellyColor"), cTeeth = colorIdx("teethColor"),
              cMouth = colorIdx("mouthColor"), cClaws = colorIdx("clawsColor"), cDetail1 = colorIdx("detail1Color"),
              cEyes = colorIdx("eyesColor");

    loaded.clear();
    for (const auto& row : rs.rows()) {
        AffiliateRecord rec;
        auto getS = [&row](size_t c) { return (c != SIZE_MAX && c < row.size() && row[c].has_value()) ? *row[c] : std::string(); };
        auto getD = [&getS](size_t c, double def) { std::string s = getS(c); return s.empty() ? def : std::strtod(s.c_str(), nullptr); };
        auto getColor = [&getD](const ColorCols& c) {
            dino_restore::LinearColorSnap v;
            v.r = (float)getD(c.r, 0.0); v.g = (float)getD(c.g, 0.0); v.b = (float)getD(c.b, 0.0); v.a = (float)getD(c.a, 0.0);
            return v;
        };
        rec.fileName   = getS(cFile);
        rec.name       = getS(cName);
        rec.link       = getS(cLink);
        rec.platform   = getS(cPlat);
        rec.contentType = getS(cType);
        rec.skin       = getS(cSkin);
        rec.skinColors.maleDisplayColor = getColor(cMale);
        rec.skinColors.markingsColor    = getColor(cMark);
        rec.skinColors.bodyColor        = getColor(cBody);
        rec.skinColors.flankColor       = getColor(cFlank);
        rec.skinColors.underbellyColor  = getColor(cUnder);
        rec.skinColors.teethColor       = getColor(cTeeth);
        rec.skinColors.mouthColor       = getColor(cMouth);
        rec.skinColors.clawsColor       = getColor(cClaws);
        rec.skinColors.detail1Color     = getColor(cDetail1);
        rec.skinColors.eyesColor        = getColor(cEyes);
        rec.steamId64  = getS(cSteam);
        rec.status     = getS(cStatus);
        rec.pointsPerHour       = getD(cPph, 0.0);
        rec.pointsMultiplier    = getD(cMult, 1.0);
        rec.skinUnlockWatchHours = getD(cUnlock, 0.0);
        for (size_t ci = 0; ci < cols.size(); ++ci) {                      // anim_* columns, if any exist yet
            if (cols[ci].compare(0, 5, "anim_") == 0) ETUM::companion::ApplySkinAnimationColumn(rec.skinAnimation, cols[ci], getS(ci));
            else if (cols[ci] == "shot_url") {
                std::string shot;
                if (ETUM::companion::NormalizeScreenshotUrl(getS(ci), shot)) rec.skinScreenshot = shot;
            }
        }
        ETUM::companion::FinishSkinAnimationColumns(rec.skinAnimation);
        ETUM::companion::ApplyAnimationStillColors(rec.skinColors, rec.skinAnimation);
        loaded.push_back(std::move(rec));
    }

    return true;
}

void AffiliateRegistry::ReloadFromDb()
{
    std::vector<AffiliateRecord> loaded;
    if (!DbLoadAll(loaded)) return; // keep the previous cache on a failed query, same as before
    std::unique_lock<std::shared_mutex> wl(m_mtx);
    m_records = std::move(loaded);
}

// ── Public API ───────────────────────────────────────────────────────────

void AffiliateRegistry::LoadOrSeed(const std::wstring& affiliatesDir)
{
    m_dir = affiliatesDir;

    if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) {
        ETUM::mysql::MySqlConfig cfg;
        cfg.host = ETUM::g_cfg.mysqlHost; cfg.port = ETUM::g_cfg.mysqlPort; cfg.user = ETUM::g_cfg.mysqlUser;
        cfg.password = ETUM::g_cfg.mysqlPassword; cfg.database = ETUM::g_cfg.mysqlDatabase;
        if (!m_mysql.Connect(cfg)) {
            LOG_WARN("[Companion][Affiliates] mysql_mirroring is on but the initial MySQL connect failed — "
                "will keep retrying on each call until it comes up (same replace-not-mirror contract as "
                "PlayerStore/mod_dino_folders.cpp — no file fallback while it's down).");
        }
    }

    if (useMysql()) {
        ReloadFromDb();
        if (!DbSeededMarkerExists()) {
            LOG_DIAG("[Companion][Affiliates] First-ever run for this MySQL affiliates table — "
                "seeding example_creator template row");
            AffiliateRecord tmpl;
            tmpl.name = "Example Creator";
            tmpl.link = "https://twitch.tv/exampleuser";
            tmpl.platform = "Twitch";
            tmpl.contentType = "Livestreams";
            tmpl.status = "example";
            tmpl.pointsPerHour = 10.0;
            tmpl.pointsMultiplier = 1.0;
            DbUpsertRecord("example_creator", tmpl);
            DbWriteSeededMarker();
            ReloadFromDb();
        }
        size_t count;
        { std::shared_lock<std::shared_mutex> rl(m_mtx); count = m_records.size(); }
        LOG_BASIC("[Companion][Affiliates] Loaded %zu affiliate record(s) from MySQL", count);
        return;
    }

    CreateDirectoryW(m_dir.c_str(), nullptr); // idempotent — mirrors companion.ini loader's own reportsDir creation

    Reload();

    // Gate on the sentinel, NOT on "is the folder currently empty" — see
    // this class's own for why: emptiness would reseed the template
    // every restart after an operator deletes it, which defeats "delete it
    // if you don't want it".
    DWORD markerAttrs = GetFileAttributesW(SeededMarkerPath().c_str());
    bool alreadySeeded = (markerAttrs != INVALID_FILE_ATTRIBUTES);

    if (!alreadySeeded) {
        LOG_DIAG("[Companion][Affiliates] First-ever run for this affiliates\\ folder — seeding example_creator.ini template");
        WriteTemplateFile();
        Reload();

        // Write the sentinel LAST, after the template is safely down —
        // if the process died between WriteTemplateFile() and here, the
        // next start just re-seeds once more rather than silently having
        // neither the template nor a way to ever get it.
        HANDLE h = CreateFileW(SeededMarkerPath().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            const char note[] = "This file marks that the example_creator.ini template has already "
                "been seeded once for this affiliates folder. Delete example_creator.ini freely -- "
                "it will NOT be recreated. Deleting THIS file would cause it to reseed on next start.";
            DWORD written = 0;
            WriteFile(h, note, (DWORD)(sizeof(note) - 1), &written, nullptr);
            CloseHandle(h);
        } else {
            LOG_WARN("[Companion][Affiliates] Could not write seed marker (err=%lu) — "
                "template may be reseeded on next restart if deleted", GetLastError());
        }
    }

    size_t count;
    { std::shared_lock<std::shared_mutex> rl(m_mtx); count = m_records.size(); }
    LOG_BASIC("[Companion][Affiliates] Loaded %zu affiliate record(s) from %ls", count, m_dir.c_str());
}

bool AffiliateRegistry::ScanDirFiles(std::vector<AffiliateRecord>& loaded) const
{
    loaded.clear();
    std::wstring pattern = m_dir + L"\\*.ini";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return true; // no files == empty folder, a normal state
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring wName = fd.cFileName;
        std::string  narrowName(wName.begin(), wName.end());

        AffiliateRecord rec;
        if (ParseRecordFile(m_dir + L"\\" + wName, narrowName, rec))
            loaded.push_back(std::move(rec));
        else
            LOG_WARN("[Companion][Affiliates] Failed to parse %ls — skipping", wName.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}

void AffiliateRegistry::Reload()
{
    // AdminCreate/AdminUpdate/AdminDelete/
    // SelfServiceUpdate below all call this unconditionally after writing —
    // branching here, not just in LoadOrSeed, is what makes every one of
    // those correct in MySQL mode without each needing its own dispatch.
    if (useMysql()) { ReloadFromDb(); return; }

    std::vector<AffiliateRecord> loaded;
    ScanDirFiles(loaded);

    std::unique_lock<std::shared_mutex> wl(m_mtx);
    m_records = std::move(loaded);
}

std::vector<AffiliateRecord> AffiliateRegistry::ListAll() const
{
    std::shared_lock<std::shared_mutex> rl(m_mtx);
    return m_records;
}

std::optional<AffiliateRecord> AffiliateRegistry::FindBySteamId(const std::wstring& steamId64) const
{
    std::string narrow(steamId64.begin(), steamId64.end());
    std::shared_lock<std::shared_mutex> rl(m_mtx);
    for (const auto& r : m_records)
        if (!r.steamId64.empty() && r.steamId64 == narrow) return r;
    return std::nullopt;
}

bool AffiliateRegistry::AdminCreate(const std::string& fileNameIn, const AffiliateRecord& rec)
{
    std::string fileName = SanitizeFileName(fileNameIn);

    if (useMysql()) {
        // Create is for NEW entries only — refuse to clobber an existing
        // row. AdminUpdate is the deliberate-overwrite path, same policy
        // as the file version just below.
        if (DbRecordExists(fileName)) {
            LOG_WARN("[Companion][Affiliates] AdminCreate: %hs already exists — use AdminUpdate instead",
                fileName.c_str());
            return false;
        }
        if (!DbUpsertRecord(fileName, rec)) return false;
        Reload();
        return true;
    }

    std::wstring path = PathFor(fileName);

    // Create is for NEW entries only — refuse to clobber an existing file.
    // AdminUpdate is the deliberate-overwrite path.
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        LOG_WARN("[Companion][Affiliates] AdminCreate: %ls already exists — use AdminUpdate instead", path.c_str());
        return false;
    }

    if (!WriteRecordFile(path, rec)) return false;
    Reload();
    return true;
}

bool AffiliateRegistry::AdminUpdate(const std::string& fileNameIn, const AffiliateRecord& rec)
{
    std::string fileName = SanitizeFileName(fileNameIn);

    if (useMysql()) {
        if (!DbUpsertRecord(fileName, rec)) return false;
        Reload();
        return true;
    }

    if (!WriteRecordFile(PathFor(fileName), rec)) return false;
    Reload();
    return true;
}

bool AffiliateRegistry::AdminDelete(const std::string& fileNameIn)
{
    std::string fileName = SanitizeFileName(fileNameIn);

    if (useMysql()) {
        ETUM::mysql::PreparedStatement st(m_mysql);
        if (!st.Prepare("DELETE FROM affiliates WHERE file_name = ?")) {
            LOG_WARN("[Companion][Affiliates] AdminDelete prepare failed: %hs", st.LastError().c_str());
            return false;
        }
        st.BindString(fileName);
        if (!st.Execute() || st.AffectedRows() == 0) {
            LOG_WARN("[Companion][Affiliates] AdminDelete: no row for %hs", fileName.c_str());
            return false;
        }
        Reload();
        return true;
    }

    std::wstring path = PathFor(fileName);
    if (!DeleteFileW(path.c_str())) {
        LOG_WARN("[Companion][Affiliates] AdminDelete: DeleteFileW failed for %ls (err=%lu)",
            path.c_str(), GetLastError());
        return false;
    }
    Reload();
    return true;
}

bool AffiliateRegistry::SelfServiceUpdate(const std::wstring& callerSteamId64,
    const std::string& newLink, const std::string& newPlatform, const std::string& newContentType)
{
    std::string narrowCaller(callerSteamId64.begin(), callerSteamId64.end());

    AffiliateRecord rec;
    bool found = false;
    {
        std::shared_lock<std::shared_mutex> rl(m_mtx);
        for (const auto& r : m_records) {
            if (!r.steamId64.empty() && r.steamId64 == narrowCaller) { rec = r; found = true; break; }
        }
    }
    if (!found) return false;

    // Only the creator-owned fields — Affiliate_Status/Points_* are simply
    // never touched by this function (they aren't parameters), so `rec`
    // (loaded fresh from disk above) carries them through unchanged.
    if (!newLink.empty())        rec.link = newLink;
    if (!newPlatform.empty())    rec.platform = newPlatform;
    if (!newContentType.empty()) rec.contentType = newContentType;

    if (useMysql()) {
        // rec was loaded fresh from m_records above (itself kept correct
        // by Reload()), so the full-row upsert reproduces every
        // untouched field unchanged — same effect as the file path's
        // read-modify-write, just via DbUpsertRecord instead of
        // WriteRecordFile.
        if (!DbUpsertRecord(rec.fileName, rec)) return false;
        Reload();
        return true;
    }

    if (!WriteRecordFile(PathFor(rec.fileName), rec)) return false;
    Reload();
    return true;
}

// ── MySQL Transfer ────────────────────────────

std::string AffiliateRegistry::NormalizeName(const std::string& raw)
{
    std::string n = SanitizeFileName(raw);
    if (n.size() < 4 || _stricmp(n.c_str() + n.size() - 4, ".ini") != 0) n += ".ini";
    return n;
}

namespace {
// Field-wise equality for "identical on both sides". Numbers are compared via
// std::to_string — the exact precision the file format itself round-trips at.
bool SameAffiliate(const AffiliateRecord& a, const AffiliateRecord& b)
{
    return a.name == b.name && a.link == b.link && a.platform == b.platform &&
           a.contentType == b.contentType && a.skin == b.skin && a.steamId64 == b.steamId64 &&
           a.status == b.status && a.skinScreenshot == b.skinScreenshot &&
           std::to_string(a.pointsPerHour) == std::to_string(b.pointsPerHour) &&
           std::to_string(a.pointsMultiplier) == std::to_string(b.pointsMultiplier) &&
           std::to_string(a.skinUnlockWatchHours) == std::to_string(b.skinUnlockWatchHours) &&
           BuildSkinColorsJson(a.skinColors) == BuildSkinColorsJson(b.skinColors) &&
           ETUM::companion::BuildSkinAnimationJson(a.skinAnimation) == ETUM::companion::BuildSkinAnimationJson(b.skinAnimation);
}
} // anonymous namespace

void AffiliateRegistry::TransferCount(ETUM::transfer::Counts& out) const
{
    if (!m_dir.empty()) {
        std::vector<AffiliateRecord> f;
        ScanDirFiles(f);
        out.file = (int64_t)f.size();
    }
    if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring) && m_mysql.EnsurePing()) {
        std::vector<AffiliateRecord> d;
        if (DbLoadAll(d)) out.mysql = (int64_t)d.size();
    }
}

void AffiliateRegistry::Transfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& o)
{
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) {
        o.Fatal("MySQL mirroring is off — turn it on in feature_toggle.ini first.");
        return;
    }
    if (!m_mysql.EnsurePing()) { o.Fatal("Could not reach the MySQL server."); return; }
    if (m_dir.empty())         { o.Fatal("The affiliates folder path isn't initialised yet."); return; }

    std::vector<AffiliateRecord> fileRecs, dbRecs;
    ScanDirFiles(fileRecs);
    if (!DbLoadAll(dbRecs)) { o.Fatal("Could not read the affiliates table."); return; }

    std::unordered_map<std::string, const AffiliateRecord*> fileBy, dbBy;
    for (const auto& r : fileRecs) fileBy[NormalizeName(r.fileName)] = &r;
    for (const auto& r : dbRecs)   dbBy[NormalizeName(r.fileName)]   = &r;

    if (dir == ETUM::transfer::Direction::FileToMysql) {
        for (const auto& [name, rec] : fileBy) {
            auto it = dbBy.find(name);
            if (it != dbBy.end()) {
                if (SameAffiliate(*rec, *it->second)) o.Identical(name);
                else o.Skip("affiliate '" + name + "' exists in both with different contents — MySQL copy kept");
                continue;
            }
            if (DbUpsertRecord(name, *rec)) o.Moved(name);
            else o.Fail("affiliate '" + name + "': the database write failed");
        }
        // The DB-side example-template seeding is keyed off this marker; without it the next
        // start would add a second "example_creator" row beside the transferred ".ini" one.
        if (!o.transferredKeys.empty() && !DbSeededMarkerExists()) DbWriteSeededMarker();
        ReloadFromDb(); // DB is the live source in this mode
        return;
    }

    // MysqlToFile
    CreateDirectoryW(m_dir.c_str(), nullptr);
    for (const auto& [name, rec] : dbBy) {
        auto it = fileBy.find(name);
        if (it != fileBy.end()) {
            if (SameAffiliate(*rec, *it->second)) o.Identical(name);
            else o.Skip("affiliate '" + name + "' exists in both with different contents — file copy kept");
            continue;
        }
        if (WriteRecordFile(PathFor(name), *rec)) o.Moved(name);
        else o.Fail("affiliate '" + name + "': the file write failed");
    }
    // Same reasoning as above, file-mode flavour: without the sentinel the next file-mode start
    // would re-seed example_creator.ini. Only create it if absent.
    if (!o.transferredKeys.empty() && GetFileAttributesW(SeededMarkerPath().c_str()) == INVALID_FILE_ATTRIBUTES) {
        HANDLE h = CreateFileW(SeededMarkerPath().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
}

size_t AffiliateRegistry::TransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys)
{
    size_t removed = 0;
    if (dir == ETUM::transfer::Direction::FileToMysql) {
        // Source = files.
        for (const auto& k : keys)
            if (DeleteFileW(PathFor(k).c_str())) ++removed;
        return removed;
    }
    // Source = MySQL. Rows may have been stored with or without ".ini" (see header note) — match either.
    if (!m_mysql.EnsurePing()) return 0;
    for (const auto& k : keys) {
        std::string bare = k.size() > 4 ? k.substr(0, k.size() - 4) : k;
        ETUM::mysql::PreparedStatement st(m_mysql);
        if (!st.Prepare("DELETE FROM affiliates WHERE file_name = ? OR file_name = ?")) continue;
        st.BindString(k);
        st.BindString(bare);
        if (st.Execute() && st.AffectedRows() > 0) ++removed;
    }
    ReloadFromDb();
    return removed;
}

} // namespace ETUM::companion
