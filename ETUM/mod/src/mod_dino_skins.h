#pragma once
// ============================================================
// PURPOSE: Point Shop "Skins" feature — admin-defined presets
//          (buy-only from the Shop, apply-only once owned from the
//          separate Skins page — client-side split, see IsleCompanion's
//          SkinShopViewModel vs SkinsViewModel), a one-time-unlock,
//          slot-based player-made custom skin system (unlock grants a
//          fixed number of save slots, each saved slot gets a shareable
//          color code), and the live, in-place (no respawn) customizer
//          color write onto a player's CURRENTLY ALIVE dino.
//          Backs LIST_SKIN_PRESETS / GET_MY_SKINS / BUY_SKIN_PRESET /
//          UNLOCK_CUSTOM_SKINS / SAVE_CUSTOM_SKIN / APPLY_SKIN in
//          mod_companion_server.cpp.
//
// Notes:
//   "Skin" here means EXACTLY the 10 FLinearColor fields
//   FCustomizerDataBase carries (MaleDisplayColor, MarkingsColor,
//   BodyColor, FlankColor, UnderbellyColor, TeethColor,
//   MouthColor, ClawsColor, Detail1Color, EyesColor — see
//   mod_dino_restore.h's off::cust namespace for the struct-
//   relative sub-offsets, reused unchanged here) — NOT
//   PatternIndex/ThemeIndex/SkinVariation/bIsFemale/SkinCode.
//   Two skin sources — revised:
//             - SkinPresetRegistry: admin-defined, ini-file-per-preset
//               (same shape as mod_companion_affiliates.h's
//               AffiliateRegistry). Each preset has its own price. Now
//               strictly BUY-ONLY from the Point Shop's Skin Shop page —
//               apply only happens from the separate, owned-only Skins
//               page (a client-side split, this file just needs to keep
//               exposing "is this owned" per preset so each page can
//               filter/gate correctly). A preset's colors ARE sent to the
//               client (for swatch previews on both pages) but are never
//               fed into the custom-skin editor as a starting point
//               anywhere in this codebase — that remains the "can't be
//               copied" requirement. The seeded example_preset.ini is
//               tagged status="example" and excluded from every
//               player-facing list, same convention
//               mod_companion_affiliates.h's AffiliateRecord already uses
//               for its own seeded template.
//             - PlayerSkinsCache: back to a ONE-TIME UNLOCK (it was
//               incremental per-slot purchasing, and before that a single
//               unlocked skin with no slots at all) — UNLOCK_CUSTOM_SKINS charges
//               customSkinUnlockPointsCost once and grants exactly
//               companion.ini's customSkinSlotCount save slots, fixed at
//               unlock time, not separately purchasable afterward — the
//               project owner's own words: "they simply have 2 save slots when
//               they unlock it." Each SAVED slot carries a shareCode (see
//               GenerateShareCode) a player can hand to someone else to
//               recreate the same colors — the client decodes that
//               locally (no server round trip needed just to preview a
//               pasted code before saving). Also: slots are
//               NOT individually editable anymore — the companion app now
//               has exactly ONE color editor, and a slot is just a named
//               save target that editor's current colors get written
//               into (or loaded back out of) — this file's own contract
//               doesn't change for that (SaveCustomSlot already just
//               takes "the colors to save" regardless of where the caller
//               got them from), it's purely a client-side UI change.
//   ApplyColorsToLivePawn patches 10 color blocks *in place*
//   inside an ALREADY-VALID, engine-constructed
//   FCustomizerDataBase on a live character actor. Fields such as vtable/
//   bIsFemale/PatternIndex are deliberately untouched.
//   Confirmed real offset: TICharacterBase:CustomizerData @
//   0x1470 (mod_config.h's char_CustomizerData). Uses
//   mod_memory.h's safeWrite<T>.
//   REMOVED: the "too similar to a known
//   preset/affiliate skin" protection this used to describe
//   (IsColorPaletteProtected) has been removed at the project owner's
//   request — custom skins can now freely match a paid preset or
//   an affiliate's skin. See mod_companion_config.h's
//   presetProtectionEnabled/affiliateProtectionEnabled comment,
//   which now serves only as an admin-facing warning.
//   No auto-restore-on-respawn/relogin loop here still (see
//   for the known recipe) — out of
//   scope.
// ============================================================
#include "mod_skin_images.h"   // self-hosted etum: references
#include <cstdint>
#include <string>
#include <vector>
#include <optional>
#include <unordered_map>
#include <shared_mutex>

#include "mod_dino_restore.h" // ETUM::dino_restore::LinearColorSnap
#include "mod_ini_reader.h"   // ETUM::ini::IniReader — ReadSkinColorsFromIni/WriteSkinColorsToIni below
#include "mod_data_transfer.h" // Outcome/Counts/Direction
#include "mod_skin_animation.h" // SkinAnimation — carried by SkinPresetRecord below
#include "mod_mysql_client.h" // ETUM::mysql::Connection — SkinPresetRegistry::m_mysql below, same ownership pattern as PlayerStore/AffiliateRegistry

namespace ETUM::companion {

// Exactly the 10 color fields FCustomizerDataBase carries.
struct SkinColors {
    dino_restore::LinearColorSnap maleDisplayColor;
    dino_restore::LinearColorSnap markingsColor;
    dino_restore::LinearColorSnap bodyColor;
    dino_restore::LinearColorSnap flankColor;
    dino_restore::LinearColorSnap underbellyColor;
    dino_restore::LinearColorSnap teethColor;
    dino_restore::LinearColorSnap mouthColor;
    dino_restore::LinearColorSnap clawsColor;
    dino_restore::LinearColorSnap detail1Color;
    dino_restore::LinearColorSnap eyesColor;
};

// Shared ini read/write for a SkinColors block — exported so
// mod_companion_affiliates.cpp can store a Content Creator's own skin
// colors using the exact same 10-field key convention (with its own
// keyPrefix, since an affiliate ini's section is "[affiliate]" alongside
// unrelated fields, not a dedicated "[skin_preset]" section) rather than
// re-deriving this loop a second time. keyPrefix is prepended to each
// field's own name, e.g. keyPrefix="Skin_" -> "Skin_MaleDisplayColor_R".
SkinColors ReadSkinColorsFromIni(const ini::IniReader& r, const char* section, const std::string& keyPrefix = "");
void WriteSkinColorsToIni(ini::IniReader& w, const char* section, const SkinColors& colors, const std::string& keyPrefix = "");

// "How different are these two palettes" — average, across all 10 fields,
// of that field's single most-different RGB channel. 0.0 = identical;
// each field contributes at most 1.0 (full black vs full white on one
// channel), so the practical range in use is small (most legitimate
// distinct skins land well above 0.15-0.2; protectionColorTolerance's
// 0.08 default is deliberately tight — "small range," per the project's
// own words). Exported for reuse/testability rather than kept file-local,
// since both the protection check below AND (in principle) a future admin
// "how close is this to preset X" preview tool would want the same metric.
double ColorPaletteDistance(const SkinColors& a, const SkinColors& b);

// ── Admin-defined presets ────────────────────────────────────────────────

struct SkinPresetRecord {
    std::string fileName;   // on-disk file name, e.g. "albino_rex.ini"
    std::string name;       // display name shown in the Point Shop
    int64_t     price = 0;  // this preset's own points cost
    std::string status;     // "" = normal, "example" = seeded template
    SkinColors  colors;
    // Optional per-field animation layered over `colors`. `colors` stays the
    // static look (what the skin applies as, and what shows with animation off / not unlocked); an animated
    // field's colour is then driven by SkinAnimator. Empty = a plain static preset, exactly as before.
    SkinAnimation animation;
    // Optional http(s) URL of an image showing the skin on a dino (Imgur or any host
    // the admin controls; GIF allowed). "" = no screenshot, the preset renders exactly as before. The server only
    // stores and forwards the URL - the companion app fetches and caches the image itself, lazily, so listings stay small.
    std::string screenshotUrl;
};

// ── YouTube links (a skin can carry a VIDEO instead of a picture) ───────────────────────────────────────────
// Security model: a video is only ever accepted when the host is EXACTLY one of YouTube's own and a real 11-character
// video id can be extracted; what gets STORED (and later played) is then rebuilt from that id alone as
// "https://www.youtube.com/watch?v=<id>" - never the text the admin typed. A link that merely LOOKS like YouTube
// (youtube.com.evil.example, youtu.be@evil.example, youtube.evil.example ...) is rejected outright rather than
// being treated as an ordinary image link.
inline bool IsYouTubeHost(const std::string& h)
{
    return h == "youtube.com" || h == "www.youtube.com" || h == "m.youtube.com" || h == "music.youtube.com" ||
           h == "youtu.be" || h == "www.youtu.be" || h == "youtube-nocookie.com" || h == "www.youtube-nocookie.com";
}

inline bool ExtractYouTubeVideoId(const std::string& host, const std::string& pathAndQuery, std::string& idOut)
{
    auto validId = [](const std::string& s) {
        if (s.size() != 11) return false;
        for (unsigned char ch : s)
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) return false;
        return true;
    };
    std::string path = pathAndQuery, query;
    size_t q = path.find('?');
    if (q != std::string::npos) { query = path.substr(q + 1); path = path.substr(0, q); }
    size_t hash = query.find('#'); if (hash != std::string::npos) query = query.substr(0, hash);
    hash = path.find('#'); if (hash != std::string::npos) path = path.substr(0, hash);

    std::vector<std::string> seg;
    { size_t i = 0; while (i <= path.size()) { size_t j = path.find('/', i); if (j == std::string::npos) j = path.size(); if (j > i) seg.push_back(path.substr(i, j - i)); i = j + 1; } }

    std::string cand;
    if (host == "youtu.be" || host == "www.youtu.be") {
        if (!seg.empty()) cand = seg[0];
    } else if (seg.size() >= 2 && (seg[0] == "shorts" || seg[0] == "embed" || seg[0] == "live" || seg[0] == "v")) {
        cand = seg[1];
    } else if (seg.size() == 1 && seg[0] == "watch") {
        size_t i = 0;
        while (i <= query.size()) {
            size_t j = query.find('&', i); if (j == std::string::npos) j = query.size();
            const std::string pair = query.substr(i, j - i);
            if (pair.compare(0, 2, "v=") == 0) { cand = pair.substr(2); break; }
            i = j + 1;
        }
    }
    if (!validId(cand)) return false;
    idOut = cand;
    return true;
}

// Validates/normalises an admin-typed screenshot reference. Returns false (and leaves `out` untouched) when it is
// non-empty but unusable. Accepted forms:
//   * "etum:<sha256>.<ext>"      an image hosted by this server (primary)
//   * "https://..."              an image link (Imgur etc.) - https ONLY, <= 512 chars, no whitespace/control chars/
//                                quotes/backslashes/';' (the value goes into an ini file, a JSON line and a SQL literal),
//                                no user-info ('@') or port tricks in the authority
//   * a YouTube video link       canonicalised to https://www.youtube.com/watch?v=<id> (see above)
// Empty input is valid and yields "".
inline bool NormalizeScreenshotUrl(const std::string& in, std::string& out)
{
    size_t b = 0, e = in.size();
    while (b < e && (in[b] == ' ' || in[b] == '\t')) ++b;
    while (e > b && (in[e - 1] == ' ' || in[e - 1] == '\t')) --e;
    std::string s = in.substr(b, e - b);
    if (s.empty()) { out.clear(); return true; }
    if (s.size() > 512) return false;
    {   // [Self-hosting] "etum:<sha256>.<ext>" - a file this server stores itself (see mod_skin_images.h); strictly validated there
        std::string h, x;
        if (skinimg::IsSelfHostedRef(s)) { if (!skinimg::ParseRef(s, h, x)) return false; out = s; return true; }
    }
    if (s.compare(0, 8, "https://") != 0) return false;                       // plain http:// is not accepted
    for (unsigned char ch : s)
        if (ch <= 0x20 || ch == 0x7F || ch == '"' || ch == '\'' || ch == '\\' || ch == '<' || ch == '>' || ch == ';') return false;   // ';' starts an inline comment in the preset .ini - percent-encode it

    // authority = everything up to the first '/', '?' or '#'
    const size_t authEnd = s.find_first_of("/?#", 8);
    const std::string authority = s.substr(8, authEnd == std::string::npos ? std::string::npos : authEnd - 8);
    const std::string rest = authEnd == std::string::npos ? std::string() : s.substr(authEnd);
    if (authority.empty() || authority.find('@') != std::string::npos) return false;     // no user-info ("youtube.com@evil.example")
    std::string host = authority, port;
    { size_t colon = authority.find(':'); if (colon != std::string::npos) { host = authority.substr(0, colon); port = authority.substr(colon + 1); } }
    for (char& ch : host) ch = (char)((ch >= 'A' && ch <= 'Z') ? ch - 'A' + 'a' : ch);
    if (host.empty() || host.front() == '.' || host.back() == '.') return false;
    for (unsigned char ch : host)
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '-')) return false;   // no IPv6 literals, unicode or odd characters

    if (IsYouTubeHost(host)) {
        if (!port.empty()) return false;
        std::string id;
        if (!ExtractYouTubeVideoId(host, rest, id)) return false;                  // YouTube host but not a playable video link
        out = "https://www.youtube.com/watch?v=" + id;                             // stored form is rebuilt from the id alone
        return true;
    }
    {   // lookalike guard: any label that starts with "youtu" on a host that is NOT exactly YouTube's is a spoof attempt
        size_t i = 0;
        while (i <= host.size()) {
            size_t j = host.find('.', i); if (j == std::string::npos) j = host.size();
            if (host.compare(i, 5, "youtu") == 0) return false;
            i = j + 1;
        }
    }
    out = s;
    return true;
}

class SkinPresetRegistry {
public:
    // Same one-shot seed-a-template-on-first-ever-run contract as
    // AffiliateRegistry::LoadOrSeed —
    // gated on a sentinel file, not on folder emptiness, for the same
    // "deleting the example should be permanent" reason. Takes the skins\
    // PARENT dir (data\skins\), not Presets\ itself — Presets\,
    // Content_Creators\, and Legacy\ are all derived from it internally.
    void LoadOrSeed(const std::wstring& skinsDir);

    // Re-scans presetsDir from disk. Called internally after every
    // Admin* write below; exposed publicly for the same "operator
    // hand-edited a file directly" rescan-without-restart case
    // AffiliateRegistry::Reload() is exposed for.
    void Reload();

    // [Self-hosting] skins\Screenshots\ - content-addressed image store (<sha256>.<ext>). Used for BOTH storage backends:
    // the images stay files on the ETUM server's disk even with MySQL mirroring on; only the preset's reference is mirrored.
    std::wstring ScreenshotsDir() const { return m_skinsRootDir + L"\\Screenshots"; }

    // ── Three folders, one registry ─────────────────────────────────────
    //
    // Presets live in `skins\Presets\`, retired ones in `skins\Legacy\`,
    // and content-creator-granted skins (minted from an affiliate's own
    // inline palette — see handleAdminGrantCreatorSkin in
    // mod_companion_server.cpp) in `skins\Content_Creators\`. All three
    // are siblings under one `skins\` parent (data\ reorg —
    // previously `skin_presets\` and a suffix-named sibling
    // `skin_presets_legacy\`, with content-creator skins wrongly minted
    // INTO the legacy folder with a `creator_` filename prefix, which is
    // what made them show as "Owned — no longer available" in the shop —
    // a real retired-preset status, incorrectly applied to an active
    // creator's skin). The split is structural rather than a status flag
    // on purpose: "the shop only reads one folder" is enforced by where
    // the file is, not by every reader remembering to filter.
    //
    // Content-creator skins are ONLY treated differently at the Skin Shop
    // listing (ListAll(), below) — once owned, they resolve/apply through
    // the exact same FindByFileName/ownedPresetFileNames path as every
    // other preset. Filename is the creator's own fileName, unprefixed —
    // there's no folder-collision risk with Presets\/Legacy\ since they're
    // now separate directories, so the old prefix-as-namespacing trick is
    // no longer needed.
    //
    // Deleting a preset used to unlink the .ini. Ownership is
    // recorded as a file name in the player's ownedPresetFileNames, so once
    // the file was gone the entry resolved to nothing — the preset
    // disappeared for players who had bought it. Retiring moves the file
    // instead, so an owner's record still resolves.

    /// Shop-visible presets only — excludes legacy AND content-creator
    /// skins (the latter surface on the separate Content Creator Skins
    /// page, driven by LIST_AFFILIATES, not this list — see
    /// ContentCreatorSkinsViewModel). Use for anything a player can BUY.
    std::vector<SkinPresetRecord> ListAll() const;

    /// Shop-visible, legacy, AND content-creator. Use for anything a
    /// player can OWN, APPLY, or that needs a palette resolved.
    std::vector<SkinPresetRecord> ListAllIncludingLegacy() const;

    /// Looks in all three folders — an owned preset must resolve
    /// regardless of which one it lives in.
    std::optional<SkinPresetRecord> FindByFileName(const std::string& fileName) const;

    /// True when this file name lives in the legacy folder.
    bool IsLegacy(const std::string& fileName) const;

    /// True when this file name lives in the content-creator folder.
    bool IsContentCreator(const std::string& fileName) const;

    // ── Admin CRUD ───────────────────────────────────────────────────────
    // No command surface calls these yet — presets are
    // hand-authored .ini files for now.
    bool AdminCreate(const std::string& fileName, const SkinPresetRecord& rec);
    bool AdminUpdate(const std::string& fileName, const SkinPresetRecord& rec);
    /// Moves the preset into `skins\Legacy\` — removed from the shop, still
    /// resolvable for players who own it. This is what the Shop Editor's
    /// delete does.
    bool AdminRetire(const std::string& fileName);

    /// Brings a retired preset back into the shop.
    bool AdminRestore(const std::string& fileName);

    /// Writes a preset straight into `skins\Legacy\` without ever having
    /// been on the shop. For preserving a palette whose original owner is
    /// going away — an affiliate being removed for policy reasons
    /// shouldn't take their skin's colours with them if the operator
    /// wants to keep them (handleAdminDeleteAffiliate's preserveSkin
    /// path — a genuinely retired/departed creator, not an active one).
    bool AdminCreateLegacy(const std::string& fileName, const SkinPresetRecord& rec);

    /// Writes a preset straight into `skins\Content_Creators\` — an
    /// active creator's own palette, minted so it can be owned/applied
    /// like any other preset. Distinct from AdminCreateLegacy: this is
    /// for a creator who is still active (handleAdminGrantCreatorSkin's
    /// mint path), not one being removed.
    bool AdminCreateContentCreator(const std::string& fileName, const SkinPresetRecord& rec);

    /// Unlinks the file for real, from whichever folder it is in. Players
    /// who own it LOSE it — there is nothing left to resolve against. Not
    /// reachable from the Shop Editor; kept for an operator who genuinely
    /// wants the file gone.
    bool AdminDelete(const std::string& fileName);

    // ── MySQL Transfer page ───────────────────
    // One Transfer-page group covering all THREE catalog tiers (shop presets,
    // legacy/retired, content-creator granted) — they're one catalog to an
    // admin, even though they stay three folders / three tables underneath.
    // Each tier is moved to the SAME tier on the other side, never collapsed.
    // No merge: keyed by file name; a name already on the destination
    // — in ANY tier — with different contents, or in a different tier, is
    // skipped and reported (a skin retired on one side and live on the other
    // is a real disagreement, not something to guess at). Identical records
    // count silently. Key format in Outcome::transferredKeys:
    // "P|name.ini" / "L|name.ini" / "C|name.ini" (tier, normalised name).
    void   TransferCount(ETUM::transfer::Counts& out) const;
    void   Transfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& out);
    size_t TransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys);

private:
    static std::string  SanitizeFileName(const std::string& raw);
    std::wstring         PathFor(const std::string& sanitizedFileName) const;
    bool                 WriteRecordFile(const std::wstring& path, const SkinPresetRecord& rec) const;
    static bool          ParseRecordFile(const std::wstring& path, const std::string& fileNameOnly, SkinPresetRecord& out);
    void                 WriteTemplateFile() const;
    std::wstring         SeededMarkerPath() const;

    std::wstring         LegacyDir() const;
    std::wstring         LegacyPathFor(const std::string& sanitizedFileName) const;
    std::wstring         ContentCreatorDir() const;
    std::wstring         ContentCreatorPathFor(const std::string& sanitizedFileName) const;
    static void          ScanDir(const std::wstring& dir, bool legacy,
                                 std::vector<SkinPresetRecord>& out);

    // Same "own Connection, useMysql()
    // gate, replace-not-mirror" pattern as PlayerStore/mod_dino_folders.cpp/
    // AffiliateRegistry — see useMysql()'s own comment in the .cpp.
    // ListAll()/ListAllIncludingLegacy()/IsLegacy()/IsContentCreator()/
    // FindByFileName() need NO changes for MySQL — same reason as
    // AffiliateRegistry's own read methods: they only ever read
    // m_records/m_legacyRecords/m_ccRecords, which Reload() keeps correct
    // regardless of backend.
    bool                 useMysql() const;
    void                 ReloadFromDb();
    // table is one of "skin_presets" | "skin_presets_legacy" |
    // "content_creators_skins" — the three separate tables mirroring the
    // three separate folders (see this class's own header comment on why
    // that split stays a table-per-folder in MySQL too, not one table
    // with a folder column).
    bool                 DbRecordExistsIn(const char* table, const std::string& fileName) const;
    bool                 DbUpsertInto(const char* table, const std::string& fileName, const SkinPresetRecord& rec) const;
    bool                 DbDeleteFrom(const char* table, const std::string& fileName) const;
    bool                 DbSeededMarkerExists() const;
    void                 DbWriteSeededMarker() const;
    mutable ETUM::mysql::Connection m_mysql;

    mutable std::shared_mutex        m_mtx;
    std::wstring                     m_dir;    // skins\Presets — LegacyDir()/ContentCreatorDir() are its siblings, derived from m_skinsRootDir below
    std::wstring                     m_skinsRootDir; // skins\ — parent of m_dir, LegacyDir(), ContentCreatorDir()
    std::vector<SkinPresetRecord>    m_records;        // shop-visible
    std::vector<SkinPresetRecord>    m_legacyRecords;  // retired
    std::vector<SkinPresetRecord>    m_ccRecords;       // content-creator granted
};

extern SkinPresetRegistry g_skinPresets;

// ── Per-player owned skins ───────────────────────────────────────────────

// One custom-skin save slot. `saved == false` means the slot exists (the
// player has it available, whether default or purchased) but nothing has
// been saved into it yet — colors/shareCode are meaningless in that case.
struct CustomSkinSlot {
    bool        saved = false;
    SkinColors  colors;
    std::string shareCode;
    // Optional, PLAYER-made. Same shape as a preset's: `colors` stays the still look, each
    // animated field is driven over it. Needs the animated-skins unlock (or admin) to save. NOT part of the
    // share code, which stays a static 10-colour code.
    SkinAnimation animation;
};

// Which skin a player last successfully applied — see
// PlayerSkinsState::activeSkin's own comment and
// CheckAutoReapplyForPlayer, the only reader of this outside
// handleApplySkin/PlayerSkinsCache::SetActiveSkin.
struct ActiveSkinRef {
    bool        hasActive = false;
    std::string type;        // "preset" | "custom" — meaningless if !hasActive
    std::string presetId;    // meaningful only if type == "preset"
    int32_t     slotIndex = -1; // meaningful only if type == "custom"
};

struct PlayerSkinsState {
    std::vector<std::string>     ownedPresetFileNames;
    bool                          customSkinsUnlocked = false; // one-time unlock — see PlayerSkinsCache::UnlockCustomSkins
    int32_t                       purchasedExtraSlots = 0;     // slots bought beyond companion.ini's customSkinSlotCount initial grant — see BuyExtraSlot
    std::vector<CustomSkinSlot>  customSlots;                  // empty until unlocked; sized to customSkinSlotCount+purchasedExtraSlots (capped at customSkinMaxSlots) once unlocked — see GetOrLoad/ResizeSlots

    // auto-reapply prefs — see
    // CheckAutoReapplyForPlayer's own doc comment for the actual
    // mechanism these gate.
    bool         reapplyOnLogin   = false;
    bool         reapplyOnRespawn = false;
    // Separate one-time unlock (the project's spec) - without it an animated preset still
    // applies, just static. Once unlocked, animationEnabled is the player's own on/off for animating.
    bool         animatedSkinsUnlocked = false;
    bool         animationEnabled      = true;
    ActiveSkinRef activeSkin;      // the last skin APPLY_SKIN successfully wrote — tracked regardless of whether either toggle above is on, so turning a toggle on later doesn't require re-applying manually first
};

class PlayerSkinsCache {
public:
    // Warm-start: returns the cached state if present, else parses
    // skins.json (via PlayerStore::PeekSkinsJson + ETUM::json::Parse) and
    // caches the result. If customSkinsUnlocked, customSlots is resized
    // here to match companion.ini's current customSkinSlotCount +
    // purchasedExtraSlots (capped at customSkinMaxSlots) — so a
    // companion.ini change to those values takes effect for every
    // already-unlocked player immediately on next load (existing saved
    // slots are preserved by index; see ResizeSlots).
    PlayerSkinsState GetOrLoad(const std::wstring& steamId64);

    // Adds fileName to the owned-presets list and persists. Caller
    // (mod_companion_server.cpp's handleBuySkinPreset) is responsible for
    // having already charged the points via SpendPoints AND for checking
    // the preset isn't already owned — this call does not re-check either.
    void AddOwnedPreset(const std::wstring& steamId64, const std::string& fileName);

    // One-time unlock — marks customSkinsUnlocked true and grows
    // customSlots to companion.ini's customSkinSlotCount, then persists.
    // Caller (handleUnlockCustomSkins) is responsible for checking the
    // player isn't already unlocked AND for charging
    // customSkinUnlockPointsCost via SpendPoints BEFORE calling this —
    // same division of responsibility as handleBuyStorageSlot/
    // DinoStorageSlotsCache::ApplyDelta.
    void UnlockCustomSkins(const std::wstring& steamId64);

    // Increments purchasedExtraSlots by 1 and persists. Caller
    // (handleBuyCustomSkinSlot) is responsible for checking
    // customSkinsUnlocked is already true, the ceiling against
    // customSkinMaxSlots, AND for charging customSkinExtraSlotPointsCost
    // via SpendPoints BEFORE calling this.
    void BuyExtraSlot(const std::wstring& steamId64);

    // ── Revoke (Admin Overrides) ─────────────────────────────────────────
    //
    // Counterparts to the three grants above. Same division of
    // responsibility: this class changes the record, the caller decides
    // whether that is allowed and whether anything is refunded. Nothing
    // here refunds points — an admin taking something back is not a
    // purchase being reversed, and guessing at a refund would be worse
    // than not offering one.

    /// Removes one instance of fileName from the owned list. Returns false
    /// when they didn't own it, so the caller can say so rather than
    /// reporting a successful no-op.
    bool RemoveOwnedPreset(const std::wstring& steamId64, const std::string& fileName);

    /// Revokes the custom-skin unlock. Saved custom slots are left on disk
    /// untouched — the player simply can't reach them while locked, and
    /// destroying their work is a bigger action than revoking access to it.
    void LockCustomSkins(const std::wstring& steamId64);

    /// Removes one purchased extra slot. Returns false at zero rather than
    /// going negative — purchasedExtraSlots is added to the configured
    /// base, so a negative would silently cut into slots the player never
    /// bought and was always entitled to.
    bool RemoveExtraSlot(const std::wstring& steamId64);

    // Overwrites one slot's colors/shareCode and marks it saved, then
    // persists. Caller is responsible for every precondition (slotIndex
    // in range, customSkinsUnlocked, customSkinsEnabled) — this call
    // trusts its caller completely.
    // animation: nullptr = leave the slot's existing animation alone; non-null = replace it (an empty
    // SkinAnimation clears it).
    void SaveCustomSlot(const std::wstring& steamId64, int32_t slotIndex,
        const SkinColors& colors, const std::string& shareCode, const SkinAnimation* animation = nullptr);

    // Resets one slot back to unsaved (saved=false, colors/shareCode
    // cleared) and persists. Caller is responsible for slotIndex bounds —
    // this call trusts its caller completely, same posture as
    // SaveCustomSlot. Clearing a slot that's currently this player's
    // ActiveSkinRef target deliberately does NOT clear activeSkin here —
    // see handleClearCustomSkin's own comment on why that's handled at
    // the command layer instead.
    void ClearCustomSlot(const std::wstring& steamId64, int32_t slotIndex);

    // Persists the two auto-reapply toggles. No validation here (a player
    // can turn either on/off freely, regardless of whether they currently
    // have an active skin or even own any skins yet — the toggle just
    // does nothing until both an active skin AND a matching login/respawn
    // event exist).
    void SetReapplyPrefs(const std::wstring& steamId64, bool onLogin, bool onRespawn);

    // The caller charges animatedSkinsUnlockPointsCost via SpendPoints BEFORE Unlock,
    // same split as UnlockCustomSkins. Lock is the admin revoke.
    void UnlockAnimatedSkins(const std::wstring& steamId64);
    void LockAnimatedSkins(const std::wstring& steamId64);
    void SetAnimationEnabled(const std::wstring& steamId64, bool enabled);

    // Records which skin APPLY_SKIN just successfully wrote, so
    // CheckAutoReapplyForPlayer knows what to re-apply later. Called by
    // handleApplySkin on every successful apply, unconditionally — see
    // PlayerSkinsState::activeSkin's own comment on why this isn't gated
    // on the reapply toggles.
    void SetActiveSkin(const std::wstring& steamId64, const ActiveSkinRef& ref);

private:
    void Persist(const std::wstring& steamId64, const PlayerSkinsState& state);
    void ResizeSlots(PlayerSkinsState& state) const; // no-op if !customSkinsUnlocked; else grows/shrinks customSlots to min(customSkinSlotCount+purchasedExtraSlots, customSkinMaxSlots), preserving existing saved slots by index

    mutable std::shared_mutex                              m_mtx;
    std::unordered_map<std::wstring, PlayerSkinsState>     m_cache;
};

extern PlayerSkinsCache g_playerSkins;

// Same 10-key {"maleDisplayColor":{...},...} shape as skins.json's own
// on-disk format — exported so mod_companion_server.cpp's
// handleListSkinPresets/handleGetMySkins can embed a SkinColors directly
// into a wire-protocol response without re-deriving the key ordering.
std::string BuildSkinColorsJson(const SkinColors& colors);

// ── Wire-format helpers ───────────────────────────────────────────────────
// Both the companion protocol (SAVE_CUSTOM_SKIN's colorsJson field, same
// "nested JSON smuggled through one flat string field" convention
// mod_dino_restore.cpp's snapshotJsonOverride already established) and
// skins.json's own on-disk format use the identical 10-key color-object
// shape. Returns false if jsonText isn't a valid JSON object — out is
// untouched on failure.
bool ParseSkinColorsJson(const std::string& jsonText, SkinColors& out);

// ── Share codes ───────────────────────────────────────────────────────────
// A compact, deterministic hex encoding of a SkinColors' 10 RGB triples
// (alpha omitted — always 1.0 for every field in this feature), formatted
// as 10 "RRGGBB" groups separated by "-" (e.g. "3F1A2B-1C1830-..."), short
// enough to paste in a chat message. Colors are quantized to 8 bits per
// channel for this encoding — round-tripping through a share code loses
// sub-1/255 precision, which is invisible in practice for a color picker
// UI. Generation only happens server-side (on a successful
// SAVE_CUSTOM_SKIN); decoding back into editable colors is done
// client-side in the companion app (a pasted code is just local text to
// parse before the player hits Save — Save re-validates everything
// server-side regardless of where the colors came from), so there is no
// server-side decode function here.
std::string GenerateShareCode(const SkinColors& colors);

// ── Palette helpers ──────────────────────────────────────────────────────
/// True when a palette has at least one non-zero channel, i.e. somebody
/// actually set it. SkinColors default-constructs to all zeros, which is
/// pure black, so "unset" and "black" are the same bytes — see this
/// function's definition for why that distinction matters.
bool IsPaletteConfigured(const SkinColors& colors);

// IsColorPaletteProtected (the preset/affiliate
// "too similar" refusal that used to be declared here) was removed at the
// project owner's request. Custom skins can now end up identical to a paid preset
// or an affiliate's skin. See mod_companion_config.h's
// presetProtectionEnabled/affiliateProtectionEnabled comment for the
// admin-facing warning left in its place.

// ── Live, in-place apply (no respawn) ────────────────────────────────────
// outError is set to a stable code string on failure:
//   "NOT_CONFIGURED" — char_CustomizerData is still 0 (undiscovered offset)
//   "WRITE_FAILED"   — a safeWrite call failed partway through (bad pointer)
bool ApplyColorsToLivePawn(uintptr_t pawnAddr, const SkinColors& colors, std::string& outError);

// A skin's STILL colours (what shows with animation off, not unlocked, or the feature
// off) are the FIRST colour of each animated field's animation - the project's rule - rather than
// a separately-chosen colour. This overwrites the still colour of every animated field with that first
// colour (leaving alpha alone and un-animated fields untouched), then re-applies the engine's
// pure-black nudge. Called wherever a record is read or written, so stored data, previews and every
// consumer agree. A no-op when the animation is empty.
void ApplyAnimationStillColors(SkinColors& colors, const SkinAnimation& anim);

// Writes ONE colour field (r,g,b,a at its offset in FCustomizerDataBase) on a live pawn.
// Same dinosaur-only guard as ApplyColorsToLivePawn. fieldKey is a kSkinFieldKeys name.
bool ApplyFieldToLivePawn(uintptr_t pawnAddr, const std::string& fieldKey,
                          float r, float g, float b, float a, std::string& outError);

// ── Auto-reapply on login/respawn ────────────────────────────────────────
// The project's own ask: two per-player toggles
// ("re-apply on login" / "re-apply on respawn") that make their active
// skin come back automatically instead of reverting to the engine's
// default on every relog/respawn (the known gap above already
// flagged). It was hoped this wouldn't need a poll loop — it does,
// but not a NEW one: this project's existing hooks for login/respawn
// (K2_OnLogout, RequestRespawn, AddSpawnRequest — see mod_hooks.cpp) are
// explicitly documented there as "diagnostic-only... not required for any
// feature," installed opportunistically and never confirmed reliable
// enough to hang a real feature on (RequestRespawn's own investigation
// history in this codebase is exactly why). Building a real feature on an
// exploratory hook would be trading a known-working mechanism for an
// unverified one. Instead this reuses mod_heartbeat.cpp's ALREADY-RUNNING
// position-poll tick (every positionPollMs, already iterating every
// online player and already resolving their controllerAddr for position
// tracking) — one new line there calls this function per player per tick;
// no new thread, timer, or loop is created. Same pawn-address-change
// detection trick's own reference SkinMod
// uses for the identical problem, for the identical reason (the
// underlying engine event isn't reliably hookable, so watching for the
// pawn itself to change is the proven fallback).
//
// Login vs respawn is inferred, not signaled: if this is the first time
// THIS TICK LOOP has seen a live pawn for this steamId64 (no prior
// tracked address), it's treated as a login; if a DIFFERENT pawn address
// was already tracked for them, it's a respawn. A player who disconnects
// is naturally forgotten (their steamId64 stops being polled at all once
// presence drops them), so their next appearance is correctly a "login"
// again. Best-effort and silent on failure — a missed auto-reapply just
// means the player sees the default skin until they hit Apply manually
// once, not worth logging at BASIC level every tick.
void CheckAutoReapplyForPlayer(const std::wstring& steamId64, uintptr_t controllerAddr);

} // namespace ETUM::companion
