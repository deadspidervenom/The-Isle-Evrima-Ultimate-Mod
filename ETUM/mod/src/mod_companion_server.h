#pragma once
#include "mod_map_zones.h"   // MapZone — PushMapZoneUpdate's payload
// ============================================================
// PURPOSE: The Companion App's own TCP server. Fully independent of mod_tcp_server.h (the Mumble plugin's
//          TCP server) — separate port, separate protocol, separate session
//          type. It carries the whole companion protocol: authentication and
//          session info first, then every player and admin command.
//
// Notes:
//   Architecture mirrors mod_tcp_server.h/.cpp closely (accept
//   thread + per-client recv thread + per-client send thread +
//   idle-timeout sweep thread) since that pattern is already
//   proven at this project's target scale (500+ players) — see
//   that file's own notes. This is a DELIBERATE code
//   duplication rather than a shared base class: the two servers'
//   session types, protocols, and lifecycle events are different
//   enough (NDJSON vs. fixed-format lines; admin/hash auth vs.
//   certHash-only) that a forced shared abstraction would cost
//   more clarity than it saves at this project's size.
//   Session lifecycle:
//             1. Accept -> unauthenticated CompanionSession (peerIp known,
//                steamId64 empty, authenticated=false).
//             2. Every command EXCEPT AUTH, GET_MY_HASH, and HEARTBEAT
//                requires authenticated=true — anything else pre-auth gets
//                a generic rejection (no distinguishing detail —'s
//                "nothing happens client-side" framing applied to the
//                session layer itself).
//             3. AUTH succeeds only if: (a) the credential store's
//                VerifyMatch() passes, AND (b) the credential
//                store's CheckIpMatch() passes. Both gate session
//                establishment before a session is established. On success, the
//                session is marked authenticated, isAdmin is read from
//                AdminStatusCache, and hashSource is refreshed from
//                SyncFromPresence().
//             4. [Bootstrap fix] VerifyMatch() has NOTHING to compare
//                against for a brand-new SteamID — CompanionCredentialStore
//                starts with zero records, and nothing ever populated one
//                before AUTH's own success path used to run. That made
//                every first-ever AUTH from a genuinely new player fail
//                with the same generic "unknown or wrong hash" rejection a
//                real mismatch produces ( — by design they're
//                indistinguishable to the client), which looked exactly
//                like a hash bug even though the credential file was
//                correct. handleGetMyHash() now closes this gap: the
//                moment the presence registry can resolve a SteamID for
//                the connecting IP, it calls
//                CompanionCredentialStore::BootstrapFromIpLink() with the
//                client's own presented machine hash, creating the record
//                AUTH will need. This is also the "trade credentials" step
//                described in the project outline — companion app hands
//                over its machine hash, server hands back steamId +
//                mumbleHash (if any) + which hash source is authoritative
//                — and it has to happen at GET_MY_HASH time, not AUTH time,
//                precisely because AUTH can't succeed without it.
//   Every request (pre- and post-auth) passes through
//   ConnectionRateLimiter::AllowRequest() first — silently
//   dropped (no response) if the ceiling is exceeded. Admin
//   sessions are exempt once authenticated=true && isAdmin=true.
//   Response envelope for every command:
//             {"reqId":"<echoed>","ok":true,"data":{...}}
//             {"reqId":"<echoed>","ok":false,"error":"<code>"}
//   Error codes are deliberately terse/non-descriptive for
//   auth-path failures — do not
//   add a human-readable reason string to any auth-failure
//   response; that defeats the point of not disclosing which
//   check failed.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <WinSock2.h>
#include <Windows.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <atomic>
#include <queue>
#include <condition_variable>

#include "mod_companion_credentials.h"   // HashSource
#include "mod_companion_json.h"          // json::FlatObject — used by the affiliate CRUD handlers

namespace ETUM::companion {

struct CompanionSession {
    SOCKET       sock           = INVALID_SOCKET;
    std::string  peerIp;
    uint64_t     lastActivityMs = 0;

    bool         authenticated  = false;
    std::wstring steamId64;
    bool         isAdmin        = false;

    // [Map zones] One-shot guard so the "zones are disabled" notice is
    // logged once per session rather than on every 15s poll.
    bool         loggedZonesDisabled = false;
    HashSource   hashSource     = HashSource::Machine;

    std::string  recvBuf;

    std::mutex               sendMtx;
    std::queue<std::string>  sendQueue;
    std::condition_variable  sendCv;
    std::thread              sendThread;
    std::atomic<bool>        sendRunning{false};

    CompanionSession()  = default;
    ~CompanionSession() = default;
    CompanionSession(const CompanionSession&)            = delete;
    CompanionSession& operator=(const CompanionSession&) = delete;
};

class CompanionTcpServer {
public:
    CompanionTcpServer()  = default;
    ~CompanionTcpServer() { stop(); }

    CompanionTcpServer(const CompanionTcpServer&)            = delete;
    CompanionTcpServer& operator=(const CompanionTcpServer&) = delete;

    bool start(const std::string& bindAddr, uint16_t port, int maxConns, int timeoutSec);
    void stop();
    bool isRunning() const { return m_running.load(std::memory_order_relaxed); }

    // ── server-initiated pushes ─────────────────────────────────────
    // Sends a complete, already-JSON-encoded push line (must start
    // "{\"push\":\"...\"" per the protocol's own push convention — see
    // CompanionPush client-side, ConnectionService.cs's HandleIncomingLine)
    // to every currently-AUTHENTICATED session belonging to steamId64.
    // Normally that's 0 or 1 sessions; the same SteamID connected from two
    // companion app instances at once is an edge case this still handles
    // correctly by pushing to both rather than picking one arbitrarily.
    // A steamId64 with no matching session is a silent no-op — callers
    // (e.g. mod_companion_points.cpp's grant paths) don't need to check
    // "is this player's companion app even open" themselves first.
    void PushToSteamId(const std::wstring& steamId64, const std::string& pushJson);

    // True when at least one authenticated companion app session belongs to
    // this SteamID right now.
    bool HasAuthenticatedSession(const std::wstring& steamId64) const;

    // Server Log/Mod Log/Mixed Log — broadcasts to every currently-
    // AUTHENTICATED session with sess->isAdmin true. Uses the CACHED
    // isAdmin flag (last set at AUTH/GET_SESSION_INFO/GET_ACCOUNT_INFO),
    // not a fresh AdminRegistry re-check — acceptable here since this is
    // a broadcast FILTER for incidental content (log lines), not an
    // authorization gate for an action; the worst case of a few seconds'
    // staleness is a transient content visibility question, not a
    // security bypass, same risk tolerance already applied to cached
    // isAdmin elsewhere in this codebase for non-gating purposes.
    void PushToAllAdmins(const std::string& pushJson);

    /// Sends MAP_ZONE_UPDATE to every authenticated session, rebuilt per
    /// session because activeForYou is a per-player answer. Called by the
    /// MapZoneTracker watcher when zone state actually flips.
    void PushMapZoneUpdate(const std::vector<MapZone>& changed);

    /// Tells every authenticated session that the skin preset
    /// catalog changed — a preset created, edited, retired or restored, or
    /// an affiliate deleted with "keep skin" (which mints a legacy preset).
    ///
    /// Carries NO catalog data, deliberately. Each panel already knows how
    /// to fetch its own view, and those views genuinely differ per player:
    /// handleListSkinPresets hides retired presets from anyone who doesn't
    /// own them, so a single broadcast payload would be wrong for almost
    /// everyone receiving it. A notification costs one small frame per
    /// session and lets each client ask its own question — the same
    /// per-player-answer problem PushMapZoneUpdate solves by rebuilding
    /// per session, solved here by not sending a payload at all.
    ///
    /// Sent to everyone, not just admins: a retired preset changes what
    /// PLAYERS see in the Point Shop, which is the case that prompted this.
    void PushSkinCatalogChanged(const char* reason);

    /// Tells ONE player that their own skin entitlements changed —
    /// an admin granted or revoked a preset, the custom-skin unlock, or a
    /// slot. Distinct from PushSkinCatalogChanged, which is about the
    /// catalog everyone sees; this is about what this player owns of it.
    /// Without it a grant or revoke only showed up after the player
    /// restarted their app.
    void PushMySkinsChanged(const std::wstring& steamId64, const char* reason);

    /// Admin-scoped preset listing. See handleAdminListSkinPresets for why
    /// the Shop Editor and the grant dropdown cannot use the player-facing
    /// LIST_SKIN_PRESETS.
    void handleAdminListSkinPresets(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    /// Grants (or revokes) a content creator's skin to a player.
    ///
    /// A creator skin is not a preset. It is a palette written inline in
    /// the affiliate's own ini, and until now the only thing the server did
    /// with it was compute an informational "skinUnlocked" badge from watch
    /// hours that granted nothing wearable. This makes it real by giving
    /// the player a PRESET, which is the only thing the Skins panel knows
    /// how to wear.
    ///
    /// Two sources, in order:
    ///   1. If Content_Creator_Skin names an existing preset, grant that —
    ///      the creator was pointing at a Point Shop item all along and
    ///      minting a duplicate would be wrong.
    ///   2. Otherwise, if the creator has their own configured palette,
    ///      mint it into skins\Content_Creators\ as <fileName> (once) and
    ///      grant that. A dedicated folder rather than the shop, because
    ///      it is not for sale — see AdminCreateContentCreator and
    ///      SkinPresetRegistry's "Three folders, one registry" comment
    ///      (mod_dino_skins.h) for why this is a separate folder from
    ///      Legacy\, not the same call as preserving a deleted affiliate's
    ///      skin.
    void handleAdminGrantCreatorSkin(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);

private:
    void acceptThread();
    void recvThread(std::shared_ptr<CompanionSession> sess);
    void sendThreadFunc(std::shared_ptr<CompanionSession> sess);
    void sweepThread();

    // Dispatches one complete NDJSON line for `sess`. Runs on that
    // session's own recv thread.
    void dispatchLine(std::shared_ptr<CompanionSession> sess, const std::string& line);

    // ── Core command handlers ──────────────────────────────────────────
    void handleAuth        (std::shared_ptr<CompanionSession> sess, const std::string& reqId,
                             const std::string& steamIdA, const std::string& mumbleHash,
                             const std::string& machineHash);
    void handleGetSessionInfo(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    // presentedMachineHash: the connecting app's own always-computed machine
    // hash, sent unconditionally with every GET_MY_HASH call
    // regardless of whether identity has been resolved yet. This is what
    // lets the server bootstrap a credential record for a brand-new
    // install the moment the presence registry resolves a SteamID for its
    // IP — see CompanionCredentialStore::BootstrapFromIpLink() and this
    // function's .cpp body for why that step has to happen here rather
    // than waiting for AUTH.
    void handleGetMyHash    (std::shared_ptr<CompanionSession> sess, const std::string& reqId,
                              const std::string& presentedMachineHash);

    void handleHeartbeat    (std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    // Real account summary (steamId/isAdmin/points) — supersedes
    // GET_SESSION_INFO for anything the Account Info panel needs beyond
    // link status,'s field list. GET_SESSION_INFO itself is left
    // exactly as-is (still used by the link/auth sequence in the app).
    void handleGetAccountInfo(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // admin-only manual grant/deduct. Re-verifies sess->isAdmin
    // fresh (never trusts the value cached at AUTH time), same pattern as
    // handleGetSessionInfo's own isAdmin re-read.
    void handleAdminAdjustPoints(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& targetSteamIdA, double deltaRaw, const std::string& reason);

    // companion app calls this on a timer while a content-creator
    // stream/video panel is open. creatorId is matched against
    // AffiliateRegistry's fileName/name (see handler body for which).
    void handleWatchHeartbeat(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& creatorId);

    // player-facing affiliate list (economy/internal fields
    // omitted from the response — see handler body).
    void handleListAffiliates(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // items 1-2 query surface — exposes CreatorWatchTimeCache/
    // PointTotalsCache to the session's OWN steamId64 (never another
    // player's — no target-steamId parameter exists on this command by
    // design). Reads watchtime.json/point_totals.json directly (not
    // through the in-memory caches — see the .cpp implementation's own
    // remarks for why that's an acceptable, deliberate staleness
    // trade-off for a stats-display read).
    void handleGetMyCreatorStats(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // backs the admin Player Management dropdown ("known"
    // = has ever connected, not just currently online — see PlayerStore::
    // ListAllKnownPlayers's own remarks). Re-verifies sess->isAdmin fresh,
    // same pattern as every other admin-gated handler in this class.
    void handleAdminListPlayers(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // mode = "party" | "species" | "self".
    // [Correction] species is no longer a client-supplied parameter —
    // species mode's target is derived server-side from the CALLER's own
    // current, alive species (see the .cpp implementation), so a player
    // can't request an arbitrary species to scout. Filtering (party
    // GroupId/code match, same-species-and-alive match, or "self") all
    // happens server-side — see the .cpp implementation for the full
    // rule set. Not admin-gated; every authenticated player can call
    // this (same "player asking about themselves and their own
    // party/species peers" posture as e.g. handleListAffiliates).
    void handleGetLiveMapPositions(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& mode);

    // Sets/clears the caller's own
    // optional party code (see mod_party.h). No target-steamId parameter
    // by design, same posture as handleGetMyCreatorStats — a player can
    // only ever set THEIR OWN code.
    void handleSetPartyCode(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& code);
    void handleClearPartyCode(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // Player-authored waypoints, shared with the author's
    // party. Same "a player only ever acts on their OWN records" posture
    // as the party-code pair above: ADD and DELETE are scoped to
    // sess->steamId64 and never take an owner from the request, so a
    // crafted client can't create or remove someone else's marker.
    //
    // GET is the only one that returns other players' data, and it
    // resolves visibility LIVE (see handleGetWaypoints) rather than
    // trusting anything stored, because party membership changes
    // constantly while a saved waypoint does not.
    void handleAddWaypoint(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& label, double worldX, double worldY, bool shared);
    void handleSetWaypointShared(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        uint64_t id, bool shared);
    void handleDeleteWaypoint(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        uint64_t id);
    void handleGetWaypoints(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // [Map zones] Migration / mass-migration / patrol / sanctuary overlay.
    // Server-gated by CompanionConfig::mapZonesEnabled: knowing where the
    // migrations currently are is a real gameplay advantage, so whether
    // players get it is an operator decision, not a client one.
    void handleGetMapZones(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleAdminSetCustomZones(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
                                   const std::string& zonesJson, int required);
    void handleGetMapHeatmap(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // [Map calibration] ADMIN ONLY, and genuinely so — unlike the client's
    // own visibility gate on the calibration UI, this one is a real
    // boundary: the calibration is served to every player, so a bad one
    // moves everybody's map, not just the sender's.
    // [Multi-point] Takes the whole request: either the four legacy bounds, or an affine (affineA..affineF) plus
    // the readings it was solved from (pointsJson).
    void handleSetMapCalibration(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);

    // Shared by handleGetLiveMapPositions and handleGetWaypoints so the
    // two can never drift apart: whatever "in my party" means for who
    // shows up as a dot must mean exactly the same thing for whose
    // waypoints are visible, or one becomes a way to infer the other.
    bool isPartyVisibleTo(const std::wstring& viewerSteamId, int32_t viewerGroupId,
        const std::wstring& viewerPartyCode, const std::wstring& candidateSteamId) const;

    // admin-only full-field list (steamId64/pointsPerHour/
    // pointsMultiplier/"example"-status rows INCLUDED, unlike
    // handleListAffiliates above — the admin editor needs to see and
    // round-trip these to actually edit an existing creator's economy
    // tier or SteamID gate, not just the player-facing subset). Re-
    // verifies sess->isAdmin fresh, same pattern as the three CRUD
    // handlers below.
    void handleAdminListAffiliates(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // Server-side engine is
    // mod_data_transfer.h; these three are thin admin-only wrappers. All re-verify
    // sess->isAdmin fresh and are gated on FeatureId::MySQLMirroring in kCommandFeatures.
    void handleAdminListDataGroups(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleAdminTransferDataGroup(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);
    void handleAdminConfirmDeleteSource(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);

    // admin CRUD. All three re-verify sess->isAdmin fresh.
    void handleAdminCreateDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);
    void handleAdminGrant(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);

    // Factored out of handleAdminGrant
    // so handleAdminMassGrantCommit can reuse the exact same logic per
    // target. A member function (not a free function) specifically
    // because it calls PushMySkinsChanged, which only resolves unqualified
    // from inside the class.
    bool ApplyAdminGrant(const std::wstring& adminSteamId64, const std::wstring& target,
        const std::string& what, bool revoke, const std::string& presetId, std::string& outError);

    // mass grant/revoke. Two-step (preview then
    // commit) — see handleAdminMassGrantPreview's own comment for why.
    void handleAdminMassGrantPreview(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);
    void handleAdminMassGrantCommit(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);
    // [Self-hosting] Skin screenshot images stored on this server - see mod_skin_images.h.
    void handleAdminUploadSkinImageChunk(std::shared_ptr<CompanionSession> sess, const std::string& reqId, const json::FlatObject& obj);
    void handleGetSkinImage(std::shared_ptr<CompanionSession> sess, const std::string& reqId, const json::FlatObject& obj);
    void handleAdminCreateSkinPreset(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);
    void handleAdminUpdateSkinPreset(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);
    void handleAdminDeleteSkinPreset(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);
    void handleAdminCreateAffiliate(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);
    void handleAdminUpdateAffiliate(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);
    void handleAdminDeleteAffiliate(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& fileName, bool preserveSkin);

    // creator self-service. Query counterpart to
    // handleUpdateMyAffiliate below: lets a session that IS a known
    // creator fetch their own current record (to populate the
    // self-service edit form) and lets ANY session cheaply check whether
    // they're a creator at all (client-side panel-visibility check —
    // GET_ACCOUNT_INFO's isContentCreator field is the primary source for
    // that, this is just the fallback/on-demand path). Same gate as
    // UPDATE_MY_AFFILIATE: NOT_A_CREATOR if the caller's own SteamID
    // doesn't match an existing affiliate record — no other session's
    // record is ever reachable through this command.
    void handleGetMyAffiliate(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // creator self-service. Gate (caller's steamId must match an
    // existing affiliate record) is enforced in the handler body, not in
    // AffiliateRegistry itself — see mod_companion_affiliates.h.
    void handleUpdateMyAffiliate(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const json::FlatObject& obj);

    // Generic auth-path rejection — always the SAME terse error code
    // regardless of which specific check failed.
    void rejectAuth(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void rejectUnauthenticated(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // ── RCON admin panel ───────────────────────────────────────
    // All six re-verify sess->isAdmin fresh against AdminRegistry, same
    // pattern as every other admin-gated handler above. None of these ever
    // touch RconPassword/ice_secret client-side — version.dll holds the
    // RCON client (mod_rcon_client.h), the companion app only ever sees
    // the relayed response.
    void handleAdminRconGetPlayerList(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleAdminRconKickPlayer(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& targetSteamIdA, const std::string& reason);
    void handleAdminRconBanPlayer(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& targetSteamIdA, const std::string& reason, double durationMinutesRaw);
    void handleAdminRconUnbanPlayer(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& targetSteamIdA);
    void handleAdminRconListBans(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleAdminRconAnnounce(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& message);
    void handleAdminRconDirectMessage(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& targetSteamIdA, const std::string& message);
    // Advanced/raw passthrough — the project's "raw command entry for
    // advanced use". opcode arrives as a 0-255 number from the client;
    // args is sent to the game server exactly as given.
    void handleAdminRconExec(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        double opcodeRaw, const std::string& args);

    // ── Admin Dino Restore ────────────────
    // Both re-verify sess->isAdmin fresh, same pattern as every other
    // admin-gated handler above. See mod_dino_apply.h for the live-apply
    // mechanics these call into.
    void handleAdminListRestorableDinos(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& targetSteamIdA);
    void handleAdminListDinoSnapshots(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& targetSteamIdA, const std::string& category, const std::string& baseNameA);
    void handleAdminGetDinoSnapshot(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& targetSteamIdA, const std::string& category, const std::string& baseNameA,
        const std::string& timestampMsA);
    void handleAdminListKnownMutationNames(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleAdminRestoreDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& targetSteamIdA, const std::string& category, const std::string& baseNameA,
        const std::string& timestampMsA, const std::string& snapshotJsonOverride);

    // Admin griefer lookup. Reads reports\killfeed.ndjson back
    // (mod_killfeed.h's QueryDeaths) rather than any per-player folder:
    // the whole point is asking "what has THIS steam id been doing to
    // OTHER people", which is a question no per-victim record can answer.
    // targetSteamIdA may be empty — that means "the most recent deaths on
    // the server", the useful default when an admin has no suspect yet.
    // role is "killer" | "victim" | "any" (anything else is treated as
    // "any", so a client typo degrades to a wider search rather than an
    // error).
    /// The caller's own points history, newest first, from
    /// points_ledger.ndjson. Self-only, like every other GET_MY_* command:
    /// an admin wanting someone else's history has the Admin Overrides
    /// panel and the ledger file itself.
    void handleGetMyPointsHistory(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        int32_t limit);

    void handleAdminQueryKillfeed(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& targetSteamIdA, const std::string& role, int32_t limit);

    // ── Dead Dinos ───────────
    // Self-only — always operates on sess->steamId64, never a targetSteamId
    // (unlike every Admin Dino Restore handler above). Just needs
    // sess->authenticated, same bar as handleGetAccountInfo/
    // handleWatchHeartbeat, not sess->isAdmin.
    void handleListMyDeadDinos(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleRenameDeadDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& baseNameA, const std::string& customNameA);
    void handleSetDeadDinoFavorite(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& baseNameA, bool favorited);

    // ── Dino detail view (player-facing, self-only — used by both the Dead
    // Dinos row-click popup AND the Account Info active-dino card) ──────────
    // Both return the full DinoFullSnapshot JSON blob (same shape
    // ADMIN_GET_DINO_SNAPSHOT already returns) under data.snapshot — the
    // client reuses one JSON-walking display component for both call sites,
    // same way the admin edit UI's Path-based field list already works.
    void handleGetMyDeadDinoDetail(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& baseNameA);
    void handleGetMyLiveDinoDetail(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // Player-facing (self-accessible, NOT admin-gated) twin of
    // handleAdminListKnownMutationNames below — same underlying
    // ListCachedFNames() data (session-opportunistic, not a hardcoded
    // authoritative list). UPDATE: the companion app's dino-detail view's
    // Mutation Requirements group ended up NOT using this — a real curated
    // reference list (sourced from the project's own uploaded mutation/prime
    // docs) replaced it for that one purpose, see DinoDetailViewModel.cs's
    // own KnownUnlockableMutations comment. Left in place as generic
    // infrastructure for any future feature that wants "every mutation name
    // this server has actually observed," not currently called by anything.
    void handleListKnownMutationNamesSelf(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // ── Dino Storage (player-facing, self-only) ──────────────────────────────
    // Mirrors the Dead Dinos self-only handlers' shape — always
    // sess->steamId64, never a targetSteamId. See mod_dino_folders.h's
    // DinoStorageSlotsCache/GetTotalStorageSlots and
    // mod_dino_apply.h's KillCurrentDinoForStorage for the pieces these
    // wire together.
    void handleListMyStoredDinos(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleStoreDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleStoreAndLoadDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& baseNameA);
    void handleLoadStoredDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& baseNameA);
    void handleRenameStoredDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& baseNameA, const std::string& customNameA);
    void handleGetMyStoredDinoDetail(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& baseNameA);
    void handleDeleteStoredDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& baseNameA);

    // ── Point Shop (player-facing, self-only) ─────────────────────────────
    // First (and so far only) real shop item — see mod_companion_config.h's
    // [dino_storage] section for the price/ceiling this reads, and
    // mod_companion_points.h's SpendPoints for the actual deduction. Every
    // other Point Shop sub-panel (Skins, Content Creator Skins) stays a
    // client-side placeholder until their own underlying systems exist —
    // this handler does NOT try to be a generic "buy any item" dispatcher,
    // since there's only one real item to buy right now.
    void handleBuyStorageSlot(std::shared_ptr<CompanionSession> sess, const std::string& reqId);

    // ── Point Shop Skins (player-facing, self-only) —, see mod_dino_skins.h ──
    void handleListSkinPresets(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleGetMySkins(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleBuySkinPreset(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& presetId);
    void handleUnlockCustomSkins(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    // separate unlock + the player's own on/off — see mod_skin_animation.h
    void handleUnlockAnimatedSkins(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleSetAnimationEnabled(std::shared_ptr<CompanionSession> sess, const std::string& reqId, bool enabled);
    void handleBuyCustomSkinSlot(std::shared_ptr<CompanionSession> sess, const std::string& reqId);
    void handleClearCustomSkin(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        int32_t slotIndex);
    void handleSetSkinReapplyPrefs(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        bool onLogin, bool onRespawn);
    void handleSetWantsGroupChannel(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        bool wants);
    void handleSaveCustomSkin(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        int32_t slotIndex, const std::string& colorsJson, bool hasAnimation = false, const std::string& animationJson = std::string());
    void handleApplySkin(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
        const std::string& skinType, const std::string& presetId, int32_t slotIndex);

    static void enqueueResponse(std::shared_ptr<CompanionSession> sess, std::string msg);
    static std::string sessionKeyFor(const CompanionSession& sess);

    void closeSession(const std::string& key, const char* reason);

    SOCKET            m_listenSock = INVALID_SOCKET;
    int               m_maxConns   = 600;
    int               m_timeoutSec = 30;
    std::atomic<bool> m_running{false};

    mutable std::shared_mutex m_sessionsMtx;
    std::unordered_map<std::string, std::shared_ptr<CompanionSession>> m_sessions;

    std::thread m_acceptThread;
    std::thread m_sweepThread;
};

extern CompanionTcpServer g_companionServer;

} // namespace ETUM::companion
