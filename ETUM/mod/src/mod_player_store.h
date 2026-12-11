#pragma once
// ============================================================
// PURPOSE: Per-player data persistence. Writes player state, sessions, chat
//          and position streams to per-player directories under TheIsleETUM\data\players\.
//
// Notes:
//   Files per player (under TheIsleETUM\data\players\<steamid64>\):
//   player_data.json   — identity + last-known state (MERGED, see below)
//   sessions.ndjson    — append: one line per session event
//   chat_log.txt       — append: one line per chat message
//   points_ledger.ndjson — append: one line per points change —
//                                  immutable history; player_data.json's
//                                  merged "points" field is always the fast
//                                  current-balance read path, this file is
//                                  the audit trail behind it.
//   playtime.json      — {"playtimeTotalSec":N,"confirmedPlaytimeSec":M}
//                                  own file, unmerged,.
//   All writes are queued into a single-consumer async queue and
//   processed by ONE dedicated write thread, in FIFO order, to
//   avoid blocking the game thread. Because every write for a
//   given player funnels through that same single thread/queue,
//   read-modify-write on player_data.json (see [Rework] below) is
//   race-free against every other writer in this class without
//   any additional locking.
//   MySQL wiring is in. When feature_toggle.ini's
//   mysql_mirroring is on and the connection is up, processItem()
//   writes to MySQL INSTEAD OF the file for that WriteKind — this
//   is a REPLACE, not a mirror, by design: no dual-write, no file
//   fallback on a DB error. A failed DB write is logged and that
//   write is simply lost, same "soft failure, not fatal to the
//   mod" philosophy this project uses for every other
//   network-adjacent feature — it does NOT silently drop back to
//   writing the file, since that would leave a confusing mix of
//   some data in MySQL and some in files depending on when a
//   blip happened. If that tradeoff ever needs revisiting
//   (e.g. an explicit fallback-to-file mode), that's a real
//   design change to discuss, not something to add quietly.
//   useMysql() (private, below) is the single gate every branch
//   in processItem() and every Peek*/Read* method checks; it
//   folds in both "is the feature on" and "is the connection
//   actually up right now" (via Connection::EnsurePing()).
//
//   playtime.json is DELIBERATELY its own file, written via a
//   blind overwriteFile() (WriteKind::PlaytimeState), NOT merged
//   into player_data.json like points/credentials are. Playtime
//   updates once per accrual tick for every currently-connected
//   player — far more frequently than credential/points
//   changes — so routing it through mergeIntoPlayerData's
//   read-the-whole-file-parse-patch-rewrite cycle on every tick,
//   for every player, was a real, measurable source of latency
//   both in how quickly the number lands on disk and in how
//   quickly the app sees it. A small dedicated file holding
//   exactly {"playtimeTotalSec":N,"confirmedPlaytimeSec":M} and
//   nothing else removes that cost entirely — same pattern
//   camera_curves.json already used for the same reason.
//
//   [Rework — player_data.json is now MERGED, not overwritten] Previously,
//   WriteKind::PlayerData was a blind overwrite of the whole file
//   with a small fixed field set (steamId64/displayName/
//   isAdminCred/lastSeen) — anything else living in that file
//   (e.g. companion credential fields) would be silently wiped out
//   on the next ordinary connect/heartbeat. player_data.json is now
//   the single authoritative per-player state file this whole
//   project uses: PlayerData and CompanionCredential write items
//   are both applied as a read-existing → merge-new-fields-in →
//   write-back operation (see processItem()), so any subset of
//   fields can be updated by any caller without clobbering fields
//   owned by a different subsystem. camera_curves.json remains its
//   own separate file (unchanged) — that one is genuinely a
//   different, large, independently-shaped payload, not simple
//   scalar identity fields, so keeping it merged in here would add
//   parsing cost for no benefit.
//   [Rework — companion_links.ndjson removed] There is no longer any
//   separate NDJSON credential store. CompanionCredentialStore
//   (mod_companion_credentials.h) persists mumble hash / machine
//   hash / hash source / last-known IP directly into each player's
//   own player_data.json via onCompanionCredentialUpdate() below —
//   this is the "unique per-player data" file already used for
//   everything else about that player, so credential state lives
//   there too instead of a parallel per-server file.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <string>
#include <vector>
#include <deque>
#include <mutex>
#include <thread>
#include <atomic>
#include <cstdint>
#include <unordered_map>
#include <utility>

#include "mod_mysql_client.h"
#include "mod_data_transfer.h" // Outcome/Counts/Direction

namespace ETUM {

// ── Write event types ─────────────────────────────────────────────────────────

enum class WriteKind : uint8_t {
    PlayerData = 0,  // Merge into player_data.json
    SessionEvent,    // Append to sessions.ndjson
    ChatLine,        // Append to chat_log.txt
    MumbleLink,      // Append to sessions.ndjson (link/unlink event)
    CameraCurveState,   // camera_curves.json (Advanced_Boom sampling) — own file, unmerged
    CompanionCredential, // NEW — merge into player_data.json (companion hash/IP fields)
    PointsLedgerEvent,   // NEW — append to points_ledger.ndjson
    PlaytimeState,       // NEW — overwrite playtime.json — own file, unmerged
    WatchtimeState,      // NEW — overwrite watchtime.json — own file, unmerged,
                         // composite-keyed per creator (see mod_companion_points.h's
                         // CreatorWatchTimeCache for why this is a blind overwrite too,
                         // same as PlaytimeState, despite holding N creators' data not 2 scalars)
    PointTotalsState,    // NEW — overwrite
                         // point_totals.json — own file, unmerged, plain flat
                         // {"source": totalPoints} map (see mod_companion_points.h's
                         // PointTotalsCache)
    DinoStorageState,    // NEW (Dino Storage) — overwrite dino_storage.json — own
                         // file, unmerged, {"purchasedSlots":N} — see
                         // mod_dino_folders.h's DinoStorageSlotsCache, the only caller
    SkinsState,          // NEW — overwrite skins.json — own
                         // file, unmerged, full nested payload (owned preset ids +
                         // optional custom skin colors) built by the caller — see
                         // mod_dino_skins.h's PlayerSkinsCache, the only caller. Same
                         // "caller builds the whole JSON string, this just queues +
                         // overwrites the file" contract as WatchtimeState, NOT the
                         // flat single-field contract DinoStorageState uses, because
                         // this payload is genuinely nested (10 colors x 4 floats for
                         // a custom skin, plus an array of owned preset ids) rather
                         // than one scalar.
};

struct WriteItem {
    WriteKind    kind;
    std::wstring steamId64;  // player directory key
    std::string  payload;    // pre-formatted JSON (for merge kinds: FLAT JSON fields-to-set only) or text line
};

// ── PlayerStore ───────────────────────────────────────────────────────────────

class PlayerStore {
public:
    PlayerStore()  = default;
    ~PlayerStore() { stop(); }

    PlayerStore(const PlayerStore&)            = delete;
    PlayerStore& operator=(const PlayerStore&) = delete;

    // Start the async write thread.
    // playersDir: full path to TheIsleETUM\data\players  (directory is created if absent)
    void start(const std::wstring& playersDir);

    // Flush and stop the write thread.
    void stop();

    // Called by camerapositionmath.cpp — see WriteKind::CameraCurveState.
    // Own file (camera_curves.json), NOT merged with player_data.json.
    void onCameraCurveState(const std::wstring& steamId64, const std::string& jsonPayload);

    // ── Enqueue helpers (any thread) ──────────────────────────────────────────

    // Called when SetAdminCred fires for a new or known player.
    // Merges steamId64/displayName/isAdminCred/lastSeen into player_data.json
    // and appends a session start event. Any companion-credential fields
    // already present in player_data.json (see onCompanionCredentialUpdate)
    // are untouched by this call.
    void onConnect(const std::wstring& steamId64,
                   const std::wstring& displayName,
                   bool isAdminCred);

    // Called when a player is evicted from the presence registry.
    // Appends a session end event.
    void onDisconnect(const std::wstring& steamId64, bool safeLogged = false);

    // Called when a Mumble cert hash is successfully linked.
    void onMumbleLink(const std::wstring& steamId64, const std::string& certHash,
        bool linkedWithoutIp);

    // Called when a chat message is received (UpdateChat or GetChatMessage hook).
    void onChat(const std::wstring& steamId64,
                const std::wstring& senderName,
                const std::wstring& messageText,
                const std::string&  chatMode,
                bool isAdmin);

    // ── NEW: Companion App credential + auth-event persistence ────────────────

    // Merges whichever of these four companion-credential fields are
    // non-empty into player_data.json (an empty string means "leave this
    // field unchanged" — callers pass only what actually changed).
    // hashSourceName is the literal string "mumble" or "machine" (or empty
    // to leave unchanged) — see HashSourceName() in mod_companion_credentials.h.
    void onCompanionCredentialUpdate(const std::wstring& steamId64,
                                      const std::string& mumbleHash,
                                      const std::string& machineHash,
                                      const std::string& hashSourceName,
                                      const std::string& lastKnownIp);

    // Appends a "companion_auth" event to sessions.ndjson — this is the
    // "we can also log their companion connections" requirement: every
    // companion-app AUTH attempt (success or failure) becomes part of the
    // same session history file already used for game connect/disconnect
    // and Mumble link/unlink events, rather than living only in the
    // suspicious-activity reports (which only ever record failures).
    void onCompanionAuth(const std::wstring& steamId64, const std::string& ip, bool success);

    // ── NEW: Point System — ledger + balance persistence ──────────────

    // Queues TWO items, in this order: an append to points_ledger.ndjson
    // (the immutable history — one line per change, never rewritten) and a
    // merge of the new "points" field into player_data.json (the fast
    // current-balance read path everything else uses). Both funnel through
    // the same single-consumer write thread as every other write in this
    // class, so the ledger line for a given change is always written
    // before (or, worst case, in the same batch flush as) the balance
    // update it corresponds to — never after a balance that doesn't yet
    // reflect it. source is a short machine-readable tag ("playtime",
    // "watchtime:<creatorId>", "admin_grant", "admin_deduct"); reason is a
    // free-text note (e.g. an admin's typed justification, or empty for
    // the two automatic accrual paths).
    void onPointsChange(const std::wstring& steamId64, int64_t newBalance,
                         const std::string& source, int64_t delta, const std::string& reason);

    // Synchronous, DIRECT (not queued) read of player_data.json's "points"
    // field, used ONLY to warm-start PointsCache (mod_companion_points.h)
    // the first time a given steamId is touched this process lifetime —
    // see that file's own header comment for why an occasional stale read
    // racing an in-flight queued write is an accepted tradeoff here, same
    // spirit as AdminStatusCache's documented staleness contract. Returns
    // 0 if the file/field doesn't exist yet (brand-new player, never
    // granted or spent a point).
    int64_t PeekPointsBalance(const std::wstring& steamId64) const;

    // ── NEW: real per-player cumulative playtime, backing both the app's
    // playtime display AND the point system's confirmed/unconfirmed
    // formula (see mod_companion_points.h's PlaytimeCache /
    // ConfirmedPlaytimeCache / PlaytimeAccrualThread). Both numbers live
    // together in their OWN dedicated playtime.json (WriteKind::PlaytimeState,
    // a blind overwrite — see this header for why this is
    // deliberately NOT routed through mergeIntoPlayerData like points are:
    // this updates once per accrual tick per connected player, and the
    // full-file merge cost was a real source of update latency). ─────────

    // Overwrites playtime.json with BOTH current totals in one write —
    // called once per player per tick from PlaytimeAccrualThread, so
    // combining what used to be two separate merge-into-player_data.json
    // calls into a single dedicated-file write cut both the per-tick I/O
    // cost and the update latency the app was seeing.
    void onPlaytimeStateChange(const std::wstring& steamId64,
        int64_t playtimeTotalSec, int64_t confirmedPlaytimeSec);

    // Synchronous, direct reads of playtime.json's two fields — same
    // warm-start-only contract as PeekPointsBalance above. Each returns 0
    // for a brand-new player with no playtime.json yet.
    int64_t PeekPlaytimeSeconds(const std::wstring& steamId64) const;
    int64_t PeekConfirmedPlaytimeSeconds(const std::wstring& steamId64) const;

    // ──: per-creator watch time (watchtime.json) ───────────
    // Same "own dedicated file, blind overwrite" design as playtime.json
    // above, generalized from a fixed 2-scalar shape to an N-creator flat
    // map — see mod_companion_points.h's CreatorWatchTimeCache for the
    // full reasoning (that class is what actually calls these; nothing
    // else should touch watchtime.json directly).

    // jsonPayload is the caller's already-built COMPLETE flat object for
    // this player (every creator they've ever watched, not just the one
    // that changed) — see CreatorWatchTimeCache::ApplyDelta, which is the
    // only caller and is why it's safe for this to be a blind overwrite
    // rather than a read-modify-write merge.
    void onWatchtimeStateChange(const std::wstring& steamId64, const std::string& jsonPayload);

    // Synchronous, direct read of watchtime.json, parsed into
    // {creatorId -> {rawSec, confirmedSec}} for every creator entry found.
    // Same warm-start-only contract as the other Peek* methods here —
    // returns an empty map for a brand-new player with no watchtime.json
    // yet, or one who's never watched any creator.
    std::unordered_map<std::string, std::pair<int64_t, int64_t>>
        PeekAllCreatorWatchTimes(const std::wstring& steamId64) const;

    // ──: "Point Total Tracker" (point_totals.json) ─────────
    // Same "own dedicated file, blind overwrite" design as watchtime.json
    // above, but a plain flat {"source": totalPoints} map — no composite
    // keys needed, each source maps to exactly one running number. See
    // mod_companion_points.h's PointTotalsCache, the only caller.
    void onPointsTotalsStateChange(const std::wstring& steamId64, const std::string& jsonPayload);
    std::unordered_map<std::string, int64_t> PeekAllPointTotals(const std::wstring& steamId64) const;

    // ── Dino Storage — purchased slot count (dino_storage.json) ─────────
    // Same "own dedicated file, blind overwrite" pattern as playtime.json
    // above — see mod_dino_folders.h's DinoStorageSlotsCache, the only
    // caller. purchasedSlots is ONLY the count bought via the Point Shop,
    // NOT including companion.ini's dinoStorageDefaultSlots (that's a
    // config constant, never persisted per-player).
    void onDinoStorageStateChange(const std::wstring& steamId64, int32_t purchasedSlots);
    int64_t PeekPurchasedStorageSlots(const std::wstring& steamId64) const;

    // ── Point Shop Skins — owned presets + custom skin (skins.json) ─────
    // Same "own dedicated file, blind overwrite, caller builds the whole
    // JSON payload" contract as onWatchtimeStateChange above — chosen over
    // DinoStorageState's flat-single-field contract because this payload
    // is genuinely nested (an array of owned preset ids + an optional
    // 10-color custom skin). PeekSkinsJson is a raw pass-through of
    // skins.json's current contents (empty string if the file doesn't
    // exist yet) — unlike PeekPurchasedStorageSlots/PeekAllPointTotals,
    // this class does NOT parse the payload itself; that's
    // mod_dino_skins.h's PlayerSkinsCache's job (via ETUM::json::Parse),
    // same separation-of-concerns as onDinoStorageStateChange's caller
    // owning the "purchasedSlots" field's meaning. See mod_dino_skins.h.
    void onSkinsStateChange(const std::wstring& steamId64, const std::string& jsonPayload);
    std::string PeekSkinsJson(const std::wstring& steamId64) const;

    // Synchronous, direct read of player_data.json's displayName field.
    // Returns UTF-8 exactly as stored (see PeekStringField's own remarks
    // in the private section below) — empty for a brand-new player or one
    // whose player_data.json predates this field existing.
    std::string PeekDisplayName(const std::wstring& steamId64) const;

    // ── Points ledger read-back ─────────────────────────────────────────
    // One entry from points_ledger.ndjson, which onPointsChange has been
    // appending to since and which nothing has ever read.
    struct PointsLedgerEntry {
        std::string ts;        // ISO-8601 UTC, exactly as written
        std::string source;    // who/what caused it, e.g. "playtime", "shop", "admin"
        int64_t     delta = 0; // signed change
        int64_t     balance = 0; // balance AFTER the change
        std::string reason;    // free text
    };

    // Reads a player's ledger back, NEWEST FIRST, capped at maxRows.
    //
    // Synchronous and direct, like PeekDisplayName: this is a
    // request-scoped read of one small append-only file, not something the
    // write queue should be involved in. A player with no ledger yet
    // returns empty, which is not an error.
    //
    // Newest-first because every consumer wants the recent end — a player
    // checking where their points went, or an admin checking a dispute.
    // Reading the whole file and reversing is fine: it is one line per
    // points change for one player.
    std::vector<PointsLedgerEntry> ReadPointsLedger(const std::wstring& steamId64,
                                                    size_t maxRows = 200) const;

    // backs the admin Player Management dropdown. "Known"
    // means "has a players\<steamId64>\ folder", i.e. has connected at
    // least once ever — NOT limited to currently-online players, since an
    // admin may reasonably want to adjust points for someone offline too.
    struct KnownPlayer {
        std::wstring steamId64;
        std::string  displayName; // UTF-8, may be empty (never connected far enough to have one recorded)
        int64_t      points = 0;
    };
    std::vector<KnownPlayer> ListAllKnownPlayers() const;

    // ── MySQL Transfer page — player data ─────
    // Implemented in mod_player_store_transfer.cpp. Each dataset below is
    // its own Transfer-page group, keyed by player (transferredKeys =
    // steamId64). Merge behavior per dataset — see TransferDatasets().
    struct TransferDatasetInfo { std::string id, label, description; };
    static std::vector<TransferDatasetInfo> TransferDatasets();
    void   TransferCount(const std::string& datasetId, ETUM::transfer::Counts& out);
    void   Transfer(const std::string& datasetId, ETUM::transfer::Direction dir, ETUM::transfer::Outcome& out);
    size_t TransferDeleteSource(const std::string& datasetId, ETUM::transfer::Direction dir,
        const std::vector<std::string>& keys);

private:
    friend struct PlayerStoreTransfer; // mod_player_store_transfer.cpp — needs the private db*/file helpers
    // Shared implementation behind PeekPointsBalance (player_data.json) and
    // PeekPlaytimeSeconds/PeekConfirmedPlaytimeSeconds (playtime.json) —
    // quotedKey must include the surrounding quotes, e.g. "\"points\"".
    int64_t PeekNumericField(const std::wstring& steamId64, const std::wstring& fileName,
        const std::string& quotedKey) const;

    // Reads a quoted string field back out of one of this player's files.
    // Returns it exactly as stored on disk (UTF-8 bytes, since every write
    // path in this class already converts via WideToUtf8 before writing —
    // see onConnect's own pdata/sev construction) — no wide/narrow
    // round-trip needed or performed here, unlike the numeric peek above.
    // Simple backslash-unescape only (\" and \\), same trust level
    // PeekNumericField's own comment already establishes for this class.
    std::string PeekStringField(const std::wstring& steamId64, const std::wstring& fileName,
        const std::string& quotedKey) const;

    void writeThread();
    void processItem(const WriteItem& item);
    void ensurePlayerDir(const std::wstring& steamId64);

    // Reads existing player_data.json for steamId64 (if any), parses
    // item.payload as a flat JSON fields-to-set object, merges the two
    // (item.payload's fields win), and writes the merged result back to
    // player_data.json. Shared by WriteKind::PlayerData and
    // WriteKind::CompanionCredential — see the header notes above for why
    // this is safe without extra locking (single consumer thread).
    void mergeIntoPlayerData(const std::wstring& dir, const std::string& fieldsJson);

    // Atomic enqueue — called from any thread
    void enqueue(WriteItem item);

    // ── File write helpers ───────────────────────────────────────────────────
    static bool appendLine(const std::wstring& path, const std::string& line);
    static bool overwriteFile(const std::wstring& path, const std::string& content);
    static std::string readFileUtf8(const std::wstring& path); // empty string if missing/unreadable

    // ── MySQL ( above) ──────────────────────────────────────────
    // True iff feature_toggle.ini's mysql_mirroring is on AND the
    // connection is confirmed live right now (calls m_mysql.EnsurePing(),
    // so this can trigger a reconnect attempt — cheap, but not free;
    // called once per processItem()/Peek*/Read* call, not in a hot loop).
    bool useMysql() const;

    // Makes sure a `players` row exists for steamId64 before any
    // child-table write — every other table's FK requires it. A no-op,
    // near-free upsert (INSERT IGNORE-equivalent) when the row already
    // exists, which is the overwhelmingly common case; only matters the
    // first time a given player is ever seen.
    bool dbEnsurePlayerRow(const std::wstring& steamId64);

    // Parses fieldsJson (same flat "fields-to-set" convention
    // mergeIntoPlayerData uses for the file path) and upserts only the
    // columns actually present into the `players` table — same "only
    // touch what the caller set" contract as the file merge, just
    // expressed as a dynamic INSERT .. ON DUPLICATE KEY UPDATE instead of
    // a read-modify-write. Shared by WriteKind::PlayerData and
    // WriteKind::CompanionCredential, same as mergeIntoPlayerData is.
    bool dbUpsertPlayers(const std::wstring& steamId64, const std::string& fieldsJson);

    // "Store this whole JSON payload" upsert, shared by the four former
    // blob tables (player_watchtime, player_point_totals, player_skins,
    // player_camera_curves) — the payload is split into real columns (see
    // dbWriteWatchtime etc. below). tableName must be a fixed internal literal, never
    // user/caller-controlled text (it's interpolated into the SQL,
    // can't be a bind parameter).
    bool dbUpsertBlob(const char* tableName, const std::wstring& steamId64, const std::string& jsonPayload);

    bool dbUpsertPlaytime(const std::wstring& steamId64, int64_t totalSec, int64_t confirmedSec);
    bool dbUpsertDinoStorage(const std::wstring& steamId64, int32_t purchasedSlots);

    // eventJson is the exact payload PlayerStore already built for the
    // file path (sessions.ndjson's line) — "event" and "ts" and every
    // other field are pulled out into their own columns (no JSON copy kept).
    bool dbInsertSession(const std::wstring& steamId64, const std::string& eventJson);

    bool dbInsertPointsLedger(const std::wstring& steamId64, const std::string& ts,
        const std::string& source, int64_t delta, int64_t balance, const std::string& reason);

    bool dbInsertChatLog(const std::wstring& steamId64, const std::string& ts,
        const std::string& senderNameUtf8, const std::string& chatMode, bool isAdmin,
        const std::string& messageTextUtf8);

    // ── MySQL read helpers — mirror the Peek*/Read* file paths above ────
    // tableName/column are fixed internal literals only, never caller
    // text (interpolated into SQL — see dbUpsertBlob's own note on why
    // that's fine here and never a place to pass untrusted text).
    int64_t dbPeekNumeric(const char* tableName, const std::wstring& steamId64, const char* column) const;
    std::string dbPeekString(const char* tableName, const std::wstring& steamId64, const char* column) const;
    std::string dbPeekBlob(const char* tableName, const std::wstring& steamId64) const;

    // dbUpsertBlob/dbPeekBlob dispatch to these. Each takes/returns
    // the SAME whole-JSON payload the file backend stores, but keeps it as real columns/rows in
    // MySQL (one item = one row; see schema.sql). The Peek*Json ones return "" if the player has
    // no data of that kind yet.
    bool dbWriteWatchtime(const std::wstring& steamId64, const std::string& jsonPayload);
    bool dbWritePointTotals(const std::wstring& steamId64, const std::string& jsonPayload);
    bool dbWriteSkins(const std::wstring& steamId64, const std::string& jsonPayload);
    bool dbWriteCameraCurve(const std::wstring& steamId64, const std::string& jsonPayload);
    std::string dbPeekWatchtimeJson(const std::wstring& steamId64) const;
    std::string dbPeekPointTotalsJson(const std::wstring& steamId64) const;
    std::string dbPeekSkinsJson(const std::wstring& steamId64) const;
    std::string dbPeekCameraCurveJson(const std::wstring& steamId64) const;
    std::vector<PointsLedgerEntry> dbReadPointsLedger(const std::wstring& steamId64, size_t maxRows) const;
    std::vector<KnownPlayer> dbListAllKnownPlayers() const;

    std::wstring m_playersDir;

    mutable ETUM::mysql::Connection m_mysql;

    std::mutex           m_queueMtx;
    std::deque<WriteItem> m_queue;
    std::thread          m_thread;
    std::atomic<bool>    m_running{false};
};

// Global instance
extern PlayerStore g_playerStore;

} // namespace ETUM
