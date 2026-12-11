#pragma once
// ============================================================
// PURPOSE: — the affiliates\ folder (one .ini per
//          content creator), its in-memory AffiliateRegistry, and the
//          admin CRUD + creator self-service operations on top of it.
//          Backs LIST_AFFILIATES / ADMIN_CREATE_AFFILIATE /
//          ADMIN_UPDATE_AFFILIATE / ADMIN_DELETE_AFFILIATE /
//          UPDATE_MY_AFFILIATE in mod_companion_server.cpp.
//
// Notes:
//   One .ini file per creator under TheIsleETUM\data\affiliates\, single
//   section "[affiliate]", reusing ETUM::ini::IniReader
//   (mod_ini_reader.h) rather than hand-rolling another parser —
//   this is exactly the scalar-key/value shape IniReader already
//   exists for. Field names deliberately mirror the
//   table's own naming (Content_Creator_Name, Content_Creator_Link,
//   Platform, Content_Type, Content_Creator_Skin,
//   Content_Creator_SteamId, Affiliate_Status, Points_Per_Hour,
//   Points_Multiplier) so a server operator hand-editing one of
//   these files can cross-reference the directly.
//   "Empty on server start" — LoadOrSeed() writes a single
//   example_creator.ini template the FIRST TIME THIS SERVER HAS
//   EVER STARTED with an affiliates\ folder, tracked by a small
//   sentinel file (_affiliates_seeded.marker, NOT a *.ini so
//   Reload()'s glob never picks it up as a creator record) rather
//   than by "is the folder currently empty". That distinction
//   matters: checking emptiness alone would reseed the template
//   right back every restart after an operator deletes it once
//   every real creator is also gone — the sentinel makes seeding a
//   true one-shot, so deleting the example is actually permanent,
//   same as deleting any other file here. The seeded record is
//   also tagged Affiliate_Status="example" specifically so
//   handleListAffiliates (mod_companion_server.cpp) can exclude it
//   from the player-facing directory without deleting it outright.
//   The in-memory list is always a straight re-scan of the folder
//   after any Create/Update/Delete (Reload()), never a hand-patched
//   in-place edit of m_records — same "re-parse the authoritative
//   file" convention AdminRegistry::Reload() already uses. At this
//   project's expected affiliate-count scale (dozens, not
//   thousands), a full directory re-scan per admin edit is cheap
//   and removes an entire class of "memory drifted from disk" bugs
//   for free.
//   self-service gate: SelfServiceUpdate() looks up the
//   caller's OWN record by steamId64 (never by an admin-supplied
//   fileName) and only ever touches Link/Platform/Content_Type —
//   Affiliate_Status and the two Points_* economy fields are
//   carried over unchanged from the existing on-disk record no
//   matter what the caller passes, because this function's own
//   signature doesn't even accept those fields. The caller
//   (mod_companion_server.cpp's handleUpdateMyAffiliate) is
//   expected to have already confirmed FindBySteamId() resolves
//   for the calling session before invoking this — see that
//   handler for the actual "only usable by the matching
//   creator" enforcement point.
// ============================================================
#include <string>
#include <vector>
#include <optional>
#include <shared_mutex>

#include "mod_dino_skins.h"    // ETUM::companion::SkinColors — AffiliateRecord::skinColors below
#include "mod_data_transfer.h" // Outcome/Counts/Direction
#include "mod_mysql_client.h"  // ETUM::mysql::Connection — see useMysql() below, same ownership pattern as PlayerStore's own m_mysql

namespace ETUM::companion {

struct AffiliateRecord {
    std::string fileName;           // on-disk file name, e.g. "example_creator.ini"
    std::string name;                // Content_Creator_Name
    std::string link;                // Content_Creator_Link
    std::string platform;            // Platform: Youtube|Twitch|TikTok|X (free text, not enum-enforced here)
    std::string contentType;         // Content_Type: Videos|Livestreams
    std::string skin;                // Content_Creator_Skin (may be empty)
    // the actual 10 FLinearColor values behind
    // Content_Creator_Skin's name, same SkinColors type/ini-field
    // convention mod_dino_skins.h's SkinPresetRecord uses (via that
    // file's own ReadSkinColorsFromIni/WriteSkinColorsToIni, called with
    // keyPrefix="Skin_" so these coexist in the same "[affiliate]"
    // section as every other field here without colliding with a
    // hypothetical future non-skin use of "MaleDisplayColor_R" etc.).
    // Only meaningful when `skin` above is non-empty — an affiliate with
    // no configured skin name has no colors to show or protect.
    ETUM::companion::SkinColors skinColors;
    // Optional per-field animation of this creator's skin — admin-authored, so it
    // can use far more colours per field than a player's (up to the safety bound), which is what makes a truly
    // unique creator skin possible. `skinColors` above is the STILL look (shown with animation off / not
    // unlocked) and, for any animated field, is simply that animation's first colour (the project's rule) —
    // see ApplyAnimationStillColors. Stored in the creator's ini ([animation]) or as anim_* columns on the
    // affiliates row; carried into the minted content-creator preset when the skin is granted.
    ETUM::companion::SkinAnimation skinAnimation;
    // Optional picture of this creator's skin on a dino: "etum:<sha256>.<ext>" (hosted by this
    // server - the primary method) or an http(s) link. "" = none. Carried into the minted content-creator preset
    // so the owned-skins views show it too.
    std::string skinScreenshot;
    std::string steamId64;           // Content_Creator_SteamId (may be empty until claimed)
    std::string status = "affiliate"; // Affiliate_Status: dev|affiliate|ex_affiliate|featured_streamer
    double      pointsPerHour = 0.0;    // Points_Per_Hour — admin/economy only, never player-facing
    double      pointsMultiplier = 1.0; // Points_Multiplier — admin/economy only, never player-facing
    // hours of THIS creator's watch time (CreatorWatchTimeCache's
    // rawSec, see mod_companion_points.h) a player needs before Content_Creator_Skin
    // (above) unlocks for them, once that unlock check is actually built (still
    // TBA — this field only stores the threshold so far). Deliberately per-creator
    // rather than one global companion.ini value, since different creators/tiers
    // may reasonably want different unlock bars. 0 = disabled/no unlock via
    // watch-time for this creator (the skin, if any, isn't watch-time-gated).
    double      skinUnlockWatchHours = 0.0;
};

class AffiliateRegistry {
public:
    // Ensures affiliatesDir exists, loads every *.ini already in it, and
    // — only if a sentinel file marking "we've already seeded once" is
    // ABSENT — writes the example_creator.ini template (, tagged
    // Affiliate_Status="example") and reloads once more, then writes the
    // sentinel. Call exactly once at startup (mod_main.cpp integration).
    void LoadOrSeed(const std::wstring& affiliatesDir);

    // Re-scans affiliatesDir from disk. Called internally after every
    // Admin*/SelfService write below — exposed publicly too in case an
    // operator hand-edits/adds a file directly and an admin later wants a
    // "rescan" affordance without a full server restart (not currently
    // wired to any command, but harmless and cheap to expose now).
    void Reload();

    std::vector<AffiliateRecord> ListAll() const;

    // At most one match expected (Content_Creator_SteamId should be unique
    // across the folder, but this is NOT enforced at write time — an
    // operator hand-editing two files to the same SteamID would just make
    // this a "first match wins" lookup, same as any other unindexed scan
    // in this project).
    std::optional<AffiliateRecord> FindBySteamId(const std::wstring& steamId64) const;

    // ── admin CRUD ─────────────────────────────────────────────────
    // fileName is sanitized (path-separator/reserved characters stripped;
    // a missing ".ini" suffix is appended) before touching disk in all
    // three of these.
    bool AdminCreate(const std::string& fileName, const AffiliateRecord& rec); // fails if fileName already exists
    bool AdminUpdate(const std::string& fileName, const AffiliateRecord& rec); // overwrites; fails only on I/O error
    bool AdminDelete(const std::string& fileName);

    // ── creator self-service ──────────────────────────────────────
    // Any of newLink/newPlatform/newContentType left empty
    // leaves that field unchanged (same "empty = leave unchanged" caller
    // convention as PlayerStore::onCompanionCredentialUpdate).
    bool SelfServiceUpdate(const std::wstring& callerSteamId64,
        const std::string& newLink, const std::string& newPlatform, const std::string& newContentType);

    // ── MySQL Transfer page ───────────────────
    // No merge: keyed by file name; a creator present on both sides
    // with any field different is skipped and reported, with identical
    // records counted silently. File names are compared normalised (path
    // chars stripped, ".ini" ensured) because the DB path historically
    // stored names WITHOUT ".ini" ("example_creator") while the file
    // path always has it. Key format in Outcome::transferredKeys: the
    // normalised name, ".ini" included.
    void   TransferCount(ETUM::transfer::Counts& out) const;
    void   Transfer(ETUM::transfer::Direction dir, ETUM::transfer::Outcome& out);
    size_t TransferDeleteSource(ETUM::transfer::Direction dir, const std::vector<std::string>& keys);

private:
    static std::string   NormalizeName(const std::string& raw);
    bool                 ScanDirFiles(std::vector<AffiliateRecord>& out) const; // file side, no m_records touch
    bool                 DbLoadAll(std::vector<AffiliateRecord>& out) const;    // DB side, no m_records touch
    static std::string  SanitizeFileName(const std::string& raw);
    std::wstring         PathFor(const std::string& sanitizedFileName) const;
    bool                 WriteRecordFile(const std::wstring& path, const AffiliateRecord& rec) const;
    static bool          ParseRecordFile(const std::wstring& path, const std::string& fileNameOnly, AffiliateRecord& out);
    void                 WriteTemplateFile() const;
    std::wstring         SeededMarkerPath() const; // _affiliates_seeded.marker

    // Same "own Connection, useMysql()
    // gate, replace-not-mirror" pattern as PlayerStore/mod_dino_folders.cpp
    // — see useMysql()'s own comment in the .cpp for details. ListAll()/
    // FindBySteamId() need NO changes at all for MySQL — they only ever
    // read m_records, which Reload() keeps correct regardless of backend.
    bool                 useMysql() const;
    void                 ReloadFromDb();     // Reload()'s MySQL-mode body
    bool                 DbRecordExists(const std::string& fileName) const;
    bool                 DbUpsertRecord(const std::string& fileName, const AffiliateRecord& rec) const;
    bool                 DbSeededMarkerExists() const; // DB equivalent of SeededMarkerPath()'s file-existence check
    void                 DbWriteSeededMarker() const;
    mutable ETUM::mysql::Connection m_mysql;

    mutable std::shared_mutex     m_mtx;
    std::wstring                  m_dir;
    std::vector<AffiliateRecord>  m_records;
};

extern AffiliateRegistry g_companionAffiliates;

} // namespace ETUM::companion
