// ============================================================
// PURPOSE: CompanionTcpServer implementation. See mod_companion_server.h.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <vector>
#include <algorithm>
#include <cctype>   // std::tolower — creator-skin name resolution in handleListAffiliates
#include <optional>  // resolved-preset colour fallback in handleListAffiliates
#include <mutex>            // s_simPatrolMtx
#include <unordered_set>   // s_simPatrolZones
#include <unordered_map>   // command→FeatureId gate table in dispatchLine
#include <cmath>

#include "mod_companion_server.h"
#include "mod_custom_prime.h"
#include "mod_companion_config.h"
#include "mod_companion_credentials.h"
#include "mod_companion_admin.h"
#include "mod_companion_validation.h"
#include "mod_companion_json.h"
#include "mod_presence.h"
#include "mod_snapshot.h"           // SnapshotStore/ETUMPlayerState
#include "mod_party.h"                // party codes
#include "mod_waypoints.h"            // WaypointStore
#include "mod_map_zones.h"
#include "mod_heatmap.h"            // [Heatmap] HeatmapTracker / g_heatmap
#include "mod_memory.h"
#include "mod_logger.h"
#include "mod_player_store.h"
#include "mod_companion_points.h"      // Point System
#include "mod_data_transfer.h"
#include "mod_companion_affiliates.h"  // Content Creator System
#include "mod_features.h"              // command→FeatureId gate table in dispatchLine
#include "mod_ini_reader.h"            // Config & Offsets admin panel
#include "mod_companion_bans.h"        // RCON — ban list, enforced via RconClient::KickPlayer
#include "mod_rcon_client.h"           // RCON — the game server's own RCON, relayed here
#include "mod_group_channel_prefs.h"   // JOIN_GROUP_CHANNEL/LEAVE_GROUP_CHANNEL
#include "mod_dino_folders.h"          // Dino Restore — folder listing/bookkeeping
#include "mod_killfeed.h"              // QueryDeaths — admin griefer lookup
#include "mod_dino_skins.h"            // Point Shop — Skins (admin presets + custom skins)
#include "mod_skin_images.h"           // self-hosted image store (SHA-256 / base64 / chunked upload)
#include "mod_json_value.h"            // [Map calibration] nested JSON parse for the multi-point readings list
#include <cmath>
#include <fstream>
#include "mod_dino_restore.h"          // Dino Restore — DinoFullSnapshot / ParseJsonToSnapshot
#include "mod_dino_apply.h"            // Dino Restore — live in-game apply
#include "mod_config.h"                // ctrl_Pawn offset — resolving a target's live pawn

#pragma comment(lib, "ws2_32.lib")

namespace ETUM { extern InjConfig g_cfg; } // ctrl_Pawn offset, admin dino-restore handlers

namespace ETUM::companion {

// [Map calibration - multi-point] used by GET_SESSION_INFO (early in this file); defined next to handleSetMapCalibration.
// Declared INSIDE the namespace on purpose: the definitions live here, and a declaration at file scope would be a
// different, never-defined function (the call sites inside the namespace bind to it).
static std::string BuildMapCalPointsJson(const std::vector<CompanionConfig::MapCalPoint>& pts);
static std::string BuildMapCalAffineJson(const double (&a)[6]);

CompanionTcpServer g_companionServer;

// ── Local helpers ─────────────────────────────────────────────────────────

static std::string MakeSessionKey(const std::string& ip, SOCKET s)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%s:%llu", ip.c_str(), (unsigned long long)s);
    return std::string(buf);
}

std::string CompanionTcpServer::sessionKeyFor(const CompanionSession& sess)
{
    return MakeSessionKey(sess.peerIp, sess.sock);
}

static std::wstring NarrowSteamToWide(const std::string& s)
{
    std::wstring w(s.begin(), s.end());
    return w;
}

//
// A real UTF-16 -> UTF-8 conversion, mirroring the WideToUtf8 helper that
// already exists (but is file-local, mod_player_store.cpp) — needed
// because json::JsonEscape's own std::wstring overload (mod_companion_json.h)
// truncates each wchar_t to its low 7 bits (`(char)(c & 0x7F)`), which is
// harmless for SteamID64 (always plain ASCII digits, that overload's only
// other real caller) but silently mangles any display name containing an
// accented letter, non-Latin script, or emoji — exactly what a live
// PresenceRegistry display name or a persisted player_data.json
// displayName can legitimately contain. Used for display names
// specifically; steamId64 itself keeps using the simple narrow-cast above,
// since digits never need this.
static std::string WideToUtf8(const std::wstring& ws)
{
    if (ws.empty()) return {};
    int need = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string s(need, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), need, nullptr, nullptr);
    if (!s.empty() && s.back() == '\0') s.pop_back(); // drop the null terminator WideCharToMultiByte included
    return s;
}

// ── Send-thread ────────────────────────────────────────────────────────────

void CompanionTcpServer::sendThreadFunc(std::shared_ptr<CompanionSession> sess)
{
    while (sess->sendRunning.load(std::memory_order_relaxed))
    {
        std::unique_lock<std::mutex> lk(sess->sendMtx);
        sess->sendCv.wait_for(lk, std::chrono::milliseconds(100),
            [&] { return !sess->sendQueue.empty() || !sess->sendRunning.load(); });

        while (!sess->sendQueue.empty())
        {
            std::string msg = std::move(sess->sendQueue.front());
            sess->sendQueue.pop();
            lk.unlock();

            int total = (int)msg.size();
            int sent  = 0;
            while (sent < total) {
                int rc = ::send(sess->sock, msg.c_str() + sent, total - sent, 0);
                if (rc == SOCKET_ERROR) {
                    int err = WSAGetLastError();
                    if (err == WSAEINTR) continue;
                    LOG_DIAG("[Companion][%s] send() error %d — closing session",
                        sess->peerIp.c_str(), err);
                    return;
                }
                sent += rc;
            }
            lk.lock();
        }
    }
}

void CompanionTcpServer::enqueueResponse(std::shared_ptr<CompanionSession> sess, std::string msg)
{
    if (msg.empty()) return;
    msg.push_back('\n');
    std::lock_guard<std::mutex> lk(sess->sendMtx);
    sess->sendQueue.push(std::move(msg));
    sess->sendCv.notify_one();
}

void CompanionTcpServer::PushToSteamId(const std::wstring& steamId64, const std::string& pushJson)
{
    // Copy matching shared_ptrs out under the lock, then enqueue outside
    // it — enqueueResponse takes sess->sendMtx (a different, per-session
    // lock), but there's no reason to hold m_sessionsMtx any longer than
    // it takes to find the matches.
    std::vector<std::shared_ptr<CompanionSession>> targets;
    {
        std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
        for (const auto& kv : m_sessions) {
            const auto& sess = kv.second;
            if (sess->authenticated && sess->steamId64 == steamId64)
                targets.push_back(sess);
        }
    }
    for (auto& sess : targets)
        enqueueResponse(sess, pushJson); // enqueueResponse just appends '\n' + queues — same path as any reqId response
}

bool CompanionTcpServer::HasAuthenticatedSession(const std::wstring& steamId64) const
{
    std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
    for (const auto& kv : m_sessions) {
        const auto& sess = kv.second;
        if (sess->authenticated && sess->steamId64 == steamId64) return true;
    }
    return false;
}

void CompanionTcpServer::PushToAllAdmins(const std::string& pushJson)
{
    std::vector<std::shared_ptr<CompanionSession>> targets;
    {
        std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
        for (const auto& kv : m_sessions) {
            const auto& sess = kv.second;
            if (sess->authenticated && sess->isAdmin)
                targets.push_back(sess);
        }
    }
    for (auto& sess : targets)
        enqueueResponse(sess, pushJson);
}

void CompanionTcpServer::PushSkinCatalogChanged(const char* reason)
{
    std::vector<std::shared_ptr<CompanionSession>> targets;
    {
        std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
        for (const auto& kv : m_sessions) {
            const auto& sess = kv.second;
            if (sess->authenticated) targets.push_back(sess);
        }
    }

    const std::string pushJson =
        "{\"push\":\"SKIN_CATALOG_CHANGED\",\"reason\":\"" +
        json::JsonEscape(reason ? reason : "") + "\"}";

    LOG_DIAG("[Companion][Skins] SKIN_CATALOG_CHANGED (%hs) -> %zu session(s).",
        reason ? reason : "", targets.size());

    for (auto& sess : targets)
        enqueueResponse(sess, pushJson);
}

void CompanionTcpServer::PushMySkinsChanged(const std::wstring& steamId64, const char* reason)
{
    std::vector<std::shared_ptr<CompanionSession>> targets;
    {
        std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
        for (const auto& kv : m_sessions) {
            const auto& sess = kv.second;
            if (sess->authenticated && sess->steamId64 == steamId64) targets.push_back(sess);
        }
    }
    if (targets.empty()) return;   // offline: they'll load fresh state next time anyway

    const std::string pushJson =
        "{\"push\":\"MY_SKINS_CHANGED\",\"reason\":\"" +
        json::JsonEscape(reason ? reason : "") + "\"}";

    LOG_DIAG("[Companion][Skins] MY_SKINS_CHANGED (%hs) -> %ls (%zu session(s)).",
        reason ? reason : "", steamId64.c_str(), targets.size());

    for (auto& sess : targets)
        enqueueResponse(sess, pushJson);
}

// Admin-scoped preset listing.
//
// The Shop Editor and the Admin Overrides grant dropdown both used the
// PLAYER-facing LIST_SKIN_PRESETS, whose own comment claimed it "already
// returns everything an editor needs". It does not: handleListSkinPresets
// returns shop-visible presets plus retired ones THE CALLER OWNS. So any
// retired preset the admin personally doesn't own was invisible to them —
// not editable in the Shop Editor, and not grantable to anyone.
//
// That is what made a revoked skin look like it vanished everywhere:
// revoke a retired preset from its last owner and it left the shop (right),
// left that player's skins (right), AND left every admin surface that could
// have handed it back (wrong). The preset was on disk the whole time.
//
// This listing has no ownership filter. It still hides the seeded "example"
// template, which is a template rather than a preset.
void CompanionTcpServer::handleAdminListSkinPresets(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    auto owned = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64).ownedPresetFileNames;

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"presets\":[";
    bool first = true;
    for (const auto& p : ETUM::companion::g_skinPresets.ListAllIncludingLegacy()) {
        if (p.status == "example") continue;

        const bool isOwned = std::find(owned.begin(), owned.end(), p.fileName) != owned.end();
        if (!first) resp += ",";
        first = false;
        resp += "{\"id\":\"" + json::JsonEscape(p.fileName) + "\","
            "\"name\":\"" + json::JsonEscape(p.name) + "\","
            "\"price\":" + std::to_string(p.price) + ","
            "\"owned\":" + (isOwned ? "true" : "false") + ","
            "\"status\":\"" + json::JsonEscape(p.status) + "\","
            "\"legacy\":" + std::string(ETUM::companion::g_skinPresets.IsLegacy(p.fileName) ? "true" : "false") + ","
            "\"isContentCreator\":" + std::string(ETUM::companion::g_skinPresets.IsContentCreator(p.fileName) ? "true" : "false") + ","
            "\"colors\":" + ETUM::companion::BuildSkinColorsJson(p.colors) +
            ",\"animation\":" + ETUM::companion::BuildSkinAnimationJson(p.animation) +
            (p.screenshotUrl.empty() ? std::string() : ",\"screenshot\":\"" + json::JsonEscape(p.screenshotUrl) + "\"") + "}";   // {} = static preset; beside it, only when set
    }
    resp += "],\"animationTypes\":" + ETUM::companion::BuildAnimationTypesJson() + "}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminGrantCreatorSkin(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    const std::string targetA   = json::GetString(obj, "targetSteamId");
    const std::string creatorId = json::GetString(obj, "creatorId");
    const bool revoke = json::GetBool(obj, "revoke", false);

    if (targetA.empty() || creatorId.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring target(targetA.begin(), targetA.end());

    // Matched on fileName OR display name, the same dual-match convention
    // handleGetMyCreatorStats and handleWatchHeartbeat already use — the
    // client identifies a creator by name in some places and by file in
    // others, and this shouldn't care which one it was handed.
    const ETUM::companion::AffiliateRecord* found = nullptr;
    auto affiliates = g_companionAffiliates.ListAll();
    for (const auto& a : affiliates) {
        if (a.status == "example") continue;
        if (a.fileName == creatorId || a.name == creatorId) { found = &a; break; }
    }
    if (!found) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CREATOR_NOT_FOUND\"}");
        return;
    }

    // Source 1: the creator names a preset that actually exists.
    std::string presetFile;
    if (!found->skin.empty()) {
        auto eqNoCase = [](const std::string& x, const std::string& y) {
            if (x.size() != y.size()) return false;
            for (size_t i = 0; i < x.size(); ++i)
                if (std::tolower((unsigned char)x[i]) != std::tolower((unsigned char)y[i])) return false;
            return true;
        };
        for (const auto& p : ETUM::companion::g_skinPresets.ListAllIncludingLegacy()) {
            if (p.status == "example") continue;
            if (eqNoCase(p.fileName, found->skin) || eqNoCase(p.name, found->skin)) {
                presetFile = p.fileName;
                break;
            }
        }
    }

    // Source 2: mint the creator's own inline palette as a content-creator
    // preset (skins\Content_Creators\ — see SkinPresetRegistry's "Three
    // folders, one registry" comment in mod_dino_skins.h). Filename is the
    // creator's own fileName, unprefixed — this used to be
    // "creator_" + fileName minted into the LEGACY folder, which is why a
    // granted creator skin showed up as "Owned — no longer available" in
    // the Skin Shop: that status is real for an actually-retired preset,
    // and was wrong here, since the creator is still active.
    bool mintedPreset = false;
    if (presetFile.empty()) {
        if (!ETUM::companion::IsPaletteConfigured(found->skinColors)) {
            // Nothing to grant: no preset named, and no colours of their
            // own. This is the "example_id with no Skin_* lines" case.
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CREATOR_HAS_NO_SKIN\"}");
            return;
        }

        const std::string candidate = found->fileName;
        if (ETUM::companion::g_skinPresets.FindByFileName(candidate).has_value()) {
            presetFile = candidate;   // minted by an earlier grant
        } else if (!revoke) {
            ETUM::companion::SkinPresetRecord preset;
            preset.name   = found->skin.empty() ? found->name : found->skin;
            preset.price  = 0;      // not for sale — it is a grant, not a shop item
            preset.status = "";
            preset.colors = found->skinColors;
            preset.animation = found->skinAnimation;   // granted/preserved copy keeps the animation
            preset.screenshotUrl = found->skinScreenshot;
            if (!ETUM::companion::g_skinPresets.AdminCreateContentCreator(candidate, preset)) {
                enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"MINT_FAILED\"}");
                return;
            }
            presetFile = candidate;
            mintedPreset = true;
            LOG_BASIC("[Companion][AdminOverrides] Minted content-creator skin preset '%hs' from affiliate '%hs'.",
                candidate.c_str(), found->fileName.c_str());
        } else {
            // Revoking something that was never minted. Not an error worth
            // failing on — the end state the admin asked for is already
            // true.
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOTHING_TO_REVOKE\"}");
            return;
        }
    }

    if (revoke) {
        if (!ETUM::companion::g_playerSkins.RemoveOwnedPreset(target, presetFile)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOTHING_TO_REVOKE\"}");
            return;
        }
    } else {
        ETUM::companion::g_playerSkins.AddOwnedPreset(target, presetFile);
    }

    LOG_BASIC("[Companion][AdminOverrides] %ls %hs creator skin '%hs' (preset '%hs') %hs %ls.",
        sess->steamId64.c_str(), revoke ? "revoked" : "granted", found->name.c_str(),
        presetFile.c_str(), revoke ? "from" : "to", target.c_str());

    PushMySkinsChanged(target, revoke ? "creator_skin_revoked" : "creator_skin_granted");
    // Only when a preset actually appeared — a grant that reused an
    // existing one changed nobody else's catalog.
    if (mintedPreset) PushSkinCatalogChanged("creator_skin_minted");

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
        "\",\"ok\":true,\"data\":{\"presetId\":\"" + json::JsonEscape(presetFile) + "\"}}");
}

// ── Rejection helpers ──────────────────────────────────────────────────────

void CompanionTcpServer::rejectAuth(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    // deliberately terse and identical regardless of whether the
    // failure was "unknown SteamID", "hash mismatch", or "IP mismatch".
    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"1337\"}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::rejectUnauthenticated(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_AUTHENTICATED\"}";
    enqueueResponse(sess, resp);
}

// ── Command handlers ────────────────────────────────────────────────────────

void CompanionTcpServer::handleAuth(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& steamIdA, const std::string& mumbleHash, const std::string& machineHash)
{
    std::wstring steamId = NarrowSteamToWide(steamIdA);

    if (!mem::isValidSteamId(steamId)) {
        rejectAuth(sess, reqId);
        return;
    }

    ETUM::companion::AuthFailReason failReason = ETUM::companion::AuthFailReason::None;
    // kAntiCheatIpMatchEnabled, not g_companionCfg.ipMatchEnabled
    // (removed) — IP-match anti-cheat is a hardcoded compile-time decision now,
    // see mod_companion_credentials.h's own comment on the constant.
    bool ok = g_companionCredentials.VerifyAuth(steamId, mumbleHash, machineHash, sess->peerIp,
        ETUM::companion::kAntiCheatIpMatchEnabled, g_companionCfg.allowLoopbackAlways, failReason);

    if (!ok) {
        std::string reasonStr = (failReason == ETUM::companion::AuthFailReason::UnknownSteamId) ? "unknown_steamid"
            : (failReason == ETUM::companion::AuthFailReason::IpMismatch) ? "ip_mismatch"
            : "hash_mismatch";
        std::string line = "AUTH_FAIL steam=" + steamIdA + " ip=" + sess->peerIp + " reason=" + reasonStr;
        AppendSharedSuspiciousLog(g_companionCfg.suspiciousActivityLogPath, line);

        // Mark pending for EVERY failure reason, not just IpMismatch — any
        // AUTH_FAIL line should self-clear the next time this SteamID
        // completes a real, fully-validated GAME connection. Previously
        // only ip_mismatch entries were ever eligible to resolve, which is
        // why hash_mismatch (and unknown_steamid) entries never cleared.
        g_companionCredentials.MarkUnresolvedMismatch(steamId);

        if (failReason == ETUM::companion::AuthFailReason::IpMismatch)
            g_companionCredentials.MarkUnresolvedMismatch(steamId);

        g_playerStore.onCompanionAuth(steamId, sess->peerIp, /*success=*/false);
        rejectAuth(sess, reqId);
        return;
    }

    g_companionCredentials.ResolveIfPending(steamId, sess->peerIp, g_companionCfg.suspiciousActivityLogPath);
    g_companionCredentials.RecordSeen(steamId, sess->peerIp, mumbleHash, machineHash);
    g_companionCredentials.SyncFromPresence(steamId);

    auto rec = g_companionCredentials.Find(steamId);

    sess->authenticated = true;
    sess->steamId64 = steamId;
    // Every
    // isAdmin check in this file used to read AdminStatusCache
    // (mod_companion_admin.h), populated ONLY when SetAdminCred fires for
    // that SteamID this server process run. That meant an admin who
    // hadn't (re)connected to the actual game server since the last
    // restart showed as NOT admin here — even with player_data.json's own
    // persisted isAdminCred already true — directly defeating the point
    // of the companion app (admins acting from the app without needing to
    // log into the game server each time). Switched to g_companionAdmins
    // (AdminRegistry) directly instead: it's the same Game.ini-backed
    // admin list AdminStatusCache was itself sourced from, already kept
    // fresh independently on its own timer (companion.ini's
    // admin_list_reload_sec, default 60s — see mod_main.cpp's main loop),
    // and just as cheap to query (in-memory unordered_set lookup, no file
    // I/O per call) — there was no real reason to route through the
    // extra, connection-gated cache layer in the first place. Applied at
    // every isAdmin call site in this file, not just this one.
    sess->isAdmin = g_companionAdmins.IsAdmin(steamId);
    sess->hashSource = rec.has_value() ? rec->hashSource : HashSource::Machine;

    g_playerStore.onCompanionAuth(steamId, sess->peerIp, /*success=*/true);

    LOG_BASIC("[Companion] %s authenticated (admin=%d hashSource=%s ip=%s)",
        steamIdA.c_str(), (int)sess->isAdmin, HashSourceName(sess->hashSource), sess->peerIp.c_str());

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"steamId\":\"" + steamIdA + "\","
        "\"isAdmin\":" + (sess->isAdmin ? "true" : "false") + ","
        "\"hashSource\":\"" + HashSourceName(sess->hashSource) + "\"}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleGetSessionInfo(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // Re-read isAdmin fresh (cheap in-memory lookup) rather than trusting
    // the value cached at AUTH time — a companion session can stay open
    // for a long time and the player's admin status can change mid-session
    // (Game.ini edit + AdminRegistry reload) without requiring re-AUTH.
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);

    // /item-6: the app shows "Linked as <name>" using this, not the raw
    // SteamID (which is shown separately already). Prefers PresenceRegistry
    // (the live, game-reported name) when the player is currently game-side
    // present; falls back to the PERSISTED player_data.json displayName
    // when they aren't —
    // previously fell straight through to the raw SteamID any time
    // the companion app was open without having joined the game server
    // this run, even for a returning player with a perfectly good display
    // name already on file from a past session rather than needing a
    // fresh in-game connect just to know who they are.
    std::wstring displayName;
    if (auto rec = ETUM::g_presence.findBySteamId(sess->steamId64); rec.has_value())
        displayName = rec->displayName;
    std::string displayNameUtf8 = displayName.empty()
        ? ETUM::g_playerStore.PeekDisplayName(sess->steamId64)
        // real UTF-8 conversion, not
        // json::JsonEscape's wstring overload's truncating narrow-cast —
        // see WideToUtf8's own comment for why that overload is wrong for
        // this specific field.
        : WideToUtf8(displayName);

    std::string steamNarrow;
    steamNarrow.reserve(sess->steamId64.size());
    for (wchar_t c : sess->steamId64) steamNarrow.push_back((char)(c & 0x7F));

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"steamId\":\"" + steamNarrow + "\","
        "\"isAdmin\":" + (sess->isAdmin ? "true" : "false") + ","
        "\"displayName\":\"" + json::JsonEscape(displayNameUtf8) + "\","
        "\"hashSource\":\"" + HashSourceName(sess->hashSource) + "\","
        // lets the app's Content Creator viewer send
        // WATCH_HEARTBEAT at the SAME cadence this server is actually
        // configured for (companion.ini's [points].watch_heartbeat_interval_sec),
        // instead of a separately hardcoded client-side guess that could
        // silently drift out of sync with whatever an admin sets here.
        "\"watchHeartbeatIntervalSec\":" + std::to_string(g_companionCfg.watchHeartbeatIntervalSec) + ","
        // [New] — companion.ini's [oauth] section (see
        // mod_companion_config.h's own doc comment for why these live here
        // now instead of hardcoded client-side). Blank strings when unset;
        // the companion app treats blank as "chat sending unavailable for
        // this provider" rather than an error.
        "\"twitchClientId\":\"" + json::JsonEscape(g_companionCfg.twitchClientId) + "\","
        "\"twitchClientSecret\":\"" + json::JsonEscape(g_companionCfg.twitchClientSecret) + "\","
        "\"googleClientId\":\"" + json::JsonEscape(g_companionCfg.googleClientId) + "\","
        "\"googleClientSecret\":\"" + json::JsonEscape(g_companionCfg.googleClientSecret) + "\","
        "\"youtubeApiKey\":\"" + json::JsonEscape(g_companionCfg.youtubeApiKey) + "\","
        // Lets MapViewModel hide whichever
        // mode(s) this server has turned off, rather than offering a
        // dropdown option that will just come back MODE_DISABLED — see
        // CompanionConfig::mapPartyModeEnabled's own comment for why the
        // server still enforces this independently either way.
        // Reports the FEATURE-TOGGLE-RESOLVED state
        // (IsEnabled(FeatureId::MapParty)/(FeatureId::MapSpecies)) now,
        // not the raw g_companionCfg flag directly — same bug class as
        // ChannelRouting's own fix: the raw flag never
        // reflected a feature_toggle.ini override, so an operator turning
        // map_party off there would still have this report true.
        "\"mapPartyModeEnabled\":" + (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MapParty) ? "true" : "false") + ","
        "\"mapSpeciesModeEnabled\":" + (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MapSpecies) ? "true" : "false") + ","
        "\"mapRefreshIntervalMs\":" + std::to_string(g_companionCfg.mapRefreshIntervalMs) + ","
        // Every feature's resolved on/off state, keyed by
        // name — lets the companion app hide/disable whatever panel or
        // sub-control the server has turned off, rather than the player
        // discovering it by trying and getting FEATURE_DISABLED back. See
        // mod_features.h's own comment on BuildFeaturesJson.
        "\"features\":" + ETUM::features::BuildFeaturesJson() + ","
        // The server's custom prime condition 6: its name, how to unlock it,
        // this player's progress this life, and the Custom Zones when used.
        "\"customPrime\":" + ETUM::custom_prime::BuildInfoJson(sess->steamId64, sess->isAdmin) + ","
        // [Map calibration] Sent on every session info so a client can
        // notice a change, but the client only adopts (and rewrites its
        // local cache) when `revision` differs from the one it already
        // has — so the normal case costs one integer comparison and no
        // traffic beyond this handshake.
        "\"mapCal\":{"
            "\"minX\":" + std::to_string(g_companionCfg.mapCalMinX) + ","
            "\"maxX\":" + std::to_string(g_companionCfg.mapCalMaxX) + ","
            "\"minY\":" + std::to_string(g_companionCfg.mapCalMinY) + ","
            "\"maxY\":" + std::to_string(g_companionCfg.mapCalMaxY) + ","
            // [Multi-point] present only when the calibration was solved from 3+ readings; absent = bounds only (as before)
            + (g_companionCfg.mapCalHasAffine ? "\"affine\":" + BuildMapCalAffineJson(g_companionCfg.mapCalAffine) + "," : std::string()) +
            (g_companionCfg.mapCalPoints.empty() ? std::string() : "\"points\":" + BuildMapCalPointsJson(g_companionCfg.mapCalPoints) + ",") +
            "\"revision\":" + std::to_string(g_companionCfg.mapCalRevision) + "}}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleGetMyHash(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& presentedMachineHash)
{
    auto steamIdOpt = ETUM::g_presence.findByIp(sess->peerIp);

    std::string steamNarrow, mumbleHash, hashSourceStr = "machine";
    if (steamIdOpt.has_value()) {
        for (wchar_t c : *steamIdOpt) steamNarrow.push_back((char)(c & 0x7F));

        if (!presentedMachineHash.empty())
            g_companionCredentials.BootstrapFromIpLink(*steamIdOpt, sess->peerIp, presentedMachineHash);
        else
            g_companionCredentials.SyncFromPresence(*steamIdOpt);

        auto rec = g_companionCredentials.Find(*steamIdOpt);
        if (rec.has_value()) {
            // Server decides: only hand back the mumble hash when it's
            // actually the currently-expected verification field, so the
            // app can't infer a mumble hash exists for an account that's
            // presently machine-hash-gated.
            if (rec->hashSource == HashSource::Mumble) mumbleHash = rec->mumbleHash;
            hashSourceStr = HashSourceName(rec->hashSource);
        }
    }

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"steamId\":\"" + steamNarrow + "\","
        "\"mumbleHash\":\"" + json::JsonEscape(mumbleHash) + "\","
        "\"hashSource\":\"" + hashSourceStr + "\"}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleHeartbeat(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"pong\":true}}";
    enqueueResponse(sess, resp);
}

// ── Points and content-creator command handlers ──────────────────────────────────────

// Points history. The ledger has been written since and read by
// nothing, so a balance has never been explainable — a player could see 400
// points and no account of where they came from.
//
// Self-only. The caller's own steam id is used, never one from the request,
// so there is no way to ask for someone else's history.
void CompanionTcpServer::handleGetMyPointsHistory(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, int32_t limit)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // Clamped server-side regardless of what was asked for — same posture
    // as every other paged read here.
    int32_t rows = limit;
    if (rows <= 0)   rows = 100;
    if (rows > 500)  rows = 500;

    auto entries = ETUM::g_playerStore.ReadPointsLedger(sess->steamId64, (size_t)rows);

    std::string arr = "[";
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        if (i) arr += ",";
        arr += "{\"ts\":\"" + json::JsonEscape(e.ts) + "\","
            "\"source\":\"" + json::JsonEscape(e.source) + "\","
            "\"delta\":" + std::to_string(e.delta) + ","
            "\"balance\":" + std::to_string(e.balance) + ","
            "\"reason\":\"" + json::JsonEscape(e.reason) + "\"}";
    }
    arr += "]";

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
        "\",\"ok\":true,\"data\":{\"entries\":" + arr + "}}");
}

void CompanionTcpServer::handleGetAccountInfo(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // Re-read isAdmin fresh — same reasoning as handleGetSessionInfo just
    // above. This was previously missing here specifically, which was a
    // real bug: GET_ACCOUNT_INFO (not GET_SESSION_INFO) is the endpoint the
    // app's periodic poll actually calls, so a player whose admin status
    // resolved AFTER their session's cached sess->isAdmin was last set
    // (e.g. SetAdminCred's admin check completing shortly after connect,
    // or an admin.ini/Game.ini reload mid-session) would see "Admin: false"
    // in the app indefinitely, never catching up, even though
    // handleGetSessionInfo had the fresh value the whole time.
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);

    int64_t points = g_companionPoints.GetOrLoad(sess->steamId64);
    int64_t playtimeSec = g_companionPlaytime.GetOrLoad(sess->steamId64);

    // re-checked fresh every call, same reasoning as isAdmin just
    // above: an admin adding/removing this player as an affiliate
    // mid-session should reveal/hide the self-service panel without
    // requiring a reconnect.
    bool isContentCreator = g_companionAffiliates.FindBySteamId(sess->steamId64).has_value();

    // Point Shop — dinoStorageSlotCost/dinoStorageMaxSlots/
    // totalStorageSlots piggyback on this already-polled/pushed-around
    // endpoint rather than needing their own new command: they're cheap,
    // non-admin-sensitive config+state a player needs to see whether they
    // can afford (or have room for) another Dino Storage slot, and
    // GET_ACCOUNT_INFO is already the single "give me my whole account
    // summary" call every session polls periodically (-style
    // reasoning — surfacing economy numbers where a player can actually
    // see and use them, not purely internal plumbing).
    const auto& cfg = g_companionCfg;
    int totalStorageSlots = ETUM::dino_folders::GetTotalStorageSlots(sess->steamId64);

    std::string steamNarrow;
    steamNarrow.reserve(sess->steamId64.size());
    for (wchar_t c : sess->steamId64) steamNarrow.push_back((char)(c & 0x7F));

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"steamId\":\"" + steamNarrow + "\","
        "\"isAdmin\":" + (sess->isAdmin ? "true" : "false") + ","
        "\"isContentCreator\":" + (isContentCreator ? "true" : "false") + ","
        "\"points\":" + std::to_string(points) + ","
        "\"playtimeSec\":" + std::to_string(playtimeSec) + ","
        "\"dinoStorageSlotCost\":" + std::to_string(cfg.dinoStoragePointsPerSlot) + ","
        "\"dinoStorageMaxSlots\":" + std::to_string(cfg.dinoStorageMaxSlots) + ","
        "\"totalStorageSlots\":" + std::to_string(totalStorageSlots) + "}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminAdjustPoints(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& targetSteamIdA, double deltaRaw, const std::string& reason)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // Re-verify fresh, never trust the cached flag alone — same reasoning
    // as handleGetSessionInfo's own isAdmin re-read.
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}";
        enqueueResponse(sess, resp);
        return;
    }

    std::wstring targetSteamId = NarrowSteamToWide(targetSteamIdA);
    if (!mem::isValidSteamId(targetSteamId)) {
        g_companionValidation.ValidateShape(sess->steamId64, sess->peerIp, "ADMIN_ADJUST_POINTS.targetSteamId", false);
        std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_TARGET\"}";
        enqueueResponse(sess, resp);
        return;
    }

    int64_t delta = (int64_t)deltaRaw;
    // bounds check on the admin's OWN steamId — logged against
    // whoever is issuing the adjustment, not the target, if it trips.
    if (!g_companionValidation.Validate(sess->steamId64, sess->peerIp, "ADMIN_ADJUST_POINTS.delta", (double)delta)) {
        return; // silently dropped, matching's own client-side framing
    }

    int64_t newBal = AdminAdjustPoints(sess->steamId64, targetSteamId, delta, reason);

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"targetSteamId\":\"" + targetSteamIdA + "\","
        "\"newBalance\":" + std::to_string(newBal) + "}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleWatchHeartbeat(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& creatorId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // condition (a) — server-observed presence (PresenceRegistry),
    // never inferred from the companion session merely being open/authed.
    bool onGameServer = ETUM::g_presence.findBySteamId(sess->steamId64).has_value();

    // condition (b) — creatorId must resolve to a real, currently-
    // known affiliate record.
    bool creatorKnown = false;
    {
        auto all = g_companionAffiliates.ListAll();
        for (const auto& a : all) {
            if (a.fileName == creatorId || a.name == creatorId) { creatorKnown = true; break; }
        }
    }

    bool shapeOk = onGameServer && creatorKnown;
    bool passedShape = g_companionValidation.ValidateShape(sess->steamId64, sess->peerIp, "WATCH_HEARTBEAT.shape", shapeOk);

    // a rejected/unaccepted heartbeat is never a client-visible
    // ERROR (the app has no reason to treat "not currently eligible for
    // watch-time credit" as a failed request) — ok:true either way, only
    // "accepted" varies.
    if (!passedShape) {
        std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"accepted\":false}}";
        enqueueResponse(sess, resp);
        return;
    }

    // -style pacing check — bounds the rate of ACCEPTED
    // heartbeats for this player (a malformed/ineligible heartbeat never
    // reaches this line, so it can't be used to probe the rate limiter
    // for free).
    if (!g_companionValidation.Validate(sess->steamId64, sess->peerIp, "WATCH_HEARTBEAT.rate", 1.0)) {
        std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"accepted\":false}}";
        enqueueResponse(sess, resp);
        return;
    }

    g_watchTimeTracker.OnValidHeartbeat(sess->steamId64, creatorId,
        g_companionCfg.watchHeartbeatIntervalSec,
        g_companionCfg.watchMilestoneMinutes * 60,
        g_companionCfg.pointsPerWatchMilestone);

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"accepted\":true}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleListAffiliates(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    auto all = g_companionAffiliates.ListAll();
    std::string arr = "[";
    bool first = true;
    for (const auto& a : all) {
        // "example" is the seeded template's own status (/ in
        // mod_companion_affiliates.h) — never shown to players. It still
        // exists on disk and in ListAll()'s full result (an admin CRUD
        // command could still see/edit/delete it later), just excluded
        // from this specific player-facing response.
        if (a.status == "example") continue;

        if (!first) arr += ",";
        first = false;

        // player-facing row — steamId64/pointsPerHour/pointsMultiplier
        // deliberately omitted (admin/economy internals, not part of the
        // player-facing spec).
        arr += "{\"fileName\":\"" + json::JsonEscape(a.fileName) + "\","
            "\"name\":\"" + json::JsonEscape(a.name) + "\","
            "\"link\":\"" + json::JsonEscape(a.link) + "\","
            "\"platform\":\"" + json::JsonEscape(a.platform) + "\","
            "\"contentType\":\"" + json::JsonEscape(a.contentType) + "\","
            "\"skin\":\"" + json::JsonEscape(a.skin) + "\",";

        // Resolve Content_Creator_Skin against the preset
        // registry, HERE rather than on the client.
        //
        // Content_Creator_Skin is a Point Shop item name typed into an
        // affiliate's ini by hand, so it can point at nothing — three of
        // the seeded files carry the placeholder "example_id", which
        // matches no preset that has ever existed. A name that resolves to
        // nothing is not a skin, and the client needs to be able to tell
        // the difference rather than showing a dead reference.
        //
        // The client CANNOT do this itself: LIST_SKIN_PRESETS deliberately
        // hides retired presets from players who don't own them (see
        // handleListSkinPresets), so a creator whose skin has since been
        // retired would look unresolvable to everyone who never bought it.
        // The registry here has no such filter.
        //
        // Matched on fileName OR display name, case-insensitively, because
        // an operator writing this field by hand could reasonably put
        // either — and those are exactly the two fields the client's own
        // preset search matches on, so "what you can search for" and "what
        // resolves here" stay the same set.
        std::string skinDisplayName;
        std::optional<ETUM::companion::SkinColors> resolvedPresetColors;
        std::optional<ETUM::companion::SkinAnimation> resolvedPresetAnimation;
        std::string resolvedPresetScreenshot;
        if (!a.skin.empty()) {
            auto eqNoCase = [](const std::string& x, const std::string& y) {
                if (x.size() != y.size()) return false;
                for (size_t i = 0; i < x.size(); ++i)
                    if (std::tolower((unsigned char)x[i]) != std::tolower((unsigned char)y[i])) return false;
                return true;
            };
            for (const auto& p : ETUM::companion::g_skinPresets.ListAllIncludingLegacy()) {
                if (p.status == "example") continue;   // same exclusion as the shop listing
                if (eqNoCase(p.fileName, a.skin) || eqNoCase(p.name, a.skin)) {
                    // The DISPLAY name, always — even when the ini matched
                    // on fileName. The client shows players a name, not a
                    // file.
                    skinDisplayName = p.name;
                    resolvedPresetColors = p.colors;   // the tile's fallback palette
                    resolvedPresetAnimation = p.animation;
                    resolvedPresetScreenshot = p.screenshotUrl;
                    break;
                }
            }
        }
        {   // the creator's own picture wins; else the preset their skin name resolves to
            const std::string& shot = !a.skinScreenshot.empty() ? a.skinScreenshot : resolvedPresetScreenshot;
            if (!shot.empty()) arr += "\"screenshot\":\"" + json::JsonEscape(shot) + "\",";
        }
        arr += "\"skinDisplayName\":\"" + json::JsonEscape(skinDisplayName) + "\",";
        arr += "\"skinResolved\":" + std::string(skinDisplayName.empty() ? "false" : "true") + ",";

        // skinResolved must NOT be what decides whether a creator has
        // a showable skin.
        //
        // Content_Creator_Skin is a Point Shop item NAME, but the Content
        // Creator Skins page renders the affiliate's OWN inline palette
        // (Skin_* lines in their ini) — not a preset's. Those are two
        // independent things, and a creator can legitimately have one
        // without the other: most affiliate files name a preset and carry
        // no Skin_* lines, while others (OG_Vilcan) carry a full palette
        // under a name that matches no preset at all.
        //
        // Gating the page on resolution emptied it completely. What
        // actually makes a row showable is having COLOURS to show, from
        // either source: the affiliate's own palette if configured,
        // otherwise the named preset's if the name resolves. Only when
        // neither exists is there nothing to display — which is exactly
        // the "example_id with no Skin_* lines" case the queue item was
        // about.
        const bool ownPalette = ETUM::companion::IsPaletteConfigured(a.skinColors);
        arr += "\"skinHasColors\":" + std::string((ownPalette || !skinDisplayName.empty()) ? "true" : "false") + ",";
        // Colors only included when there's actually a skin name to attach
        // them to — an affiliate with a blank skin has nothing meaningful
        // to preview (see AffiliateRecord::skinColors' own comment).
        // Requirement: the Content Creator Skins page shows a
        // full swatch set, not just one representative color, same as the
        // Skin Shop/Skins pages now do for presets.
        // Colours for the preview tile, from whichever source has them.
        // Own palette wins: an affiliate who wrote Skin_* lines meant those
        // specific colours, even if the name they typed also happens to
        // match a preset.
        if (ownPalette) {
            arr += "\"colors\":" + BuildSkinColorsJson(a.skinColors) + ",";
            // the creator's own animation goes with their own palette
            if (!a.skinAnimation.Empty()) arr += "\"animation\":" + ETUM::companion::BuildSkinAnimationJson(a.skinAnimation) + ",";
        } else if (!skinDisplayName.empty() && resolvedPresetColors.has_value()) {
            arr += "\"colors\":" + BuildSkinColorsJson(*resolvedPresetColors) + ",";
            if (resolvedPresetAnimation.has_value() && !resolvedPresetAnimation->Empty())
                arr += "\"animation\":" + ETUM::companion::BuildSkinAnimationJson(*resolvedPresetAnimation) + ",";
        }
        arr += "\"status\":\"" + json::JsonEscape(a.status) + "\"}";
    }
    arr += "]";

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"affiliates\":" + arr + "}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminListPlayers(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    auto players = ETUM::g_playerStore.ListAllKnownPlayers();

    std::string arr = "[";
    bool first = true;
    for (const auto& p : players) {
        std::string steamNarrow;
        steamNarrow.reserve(p.steamId64.size());
        for (wchar_t c : p.steamId64) steamNarrow.push_back((char)(c & 0x7F));

        if (!first) arr += ",";
        first = false;
        // p.displayName is already UTF-8 (see PlayerStore::PeekStringField's
        // own remarks) — just JSON-escape it, no wide-conversion needed
        // here, unlike handleGetSessionInfo's own displayName handling.
        arr += "{\"steamId\":\"" + json::JsonEscape(steamNarrow) + "\","
            "\"displayName\":\"" + json::JsonEscape(p.displayName) + "\","
            "\"points\":" + std::to_string(p.points) + "}";
    }
    arr += "]";

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"players\":" + arr + "}}";
    enqueueResponse(sess, resp);
}

// Not admin-gated — any authenticated
// player can ask "who should I see on the map", same posture as
// handleListAffiliates/handleGetMyCreatorStats. Filtering happens
// entirely here, server-side — the client never receives a position it
// didn't ask to see and wasn't entitled to.
void CompanionTcpServer::handleGetLiveMapPositions(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& mode)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // FeatureId::Map — the whole-map parent (see
    // mod_features.h's own comment on it). Checked here rather than via
    // the usual kCommandFeatures table because this single command
    // multiplexes several modes (self/party/species) that individually
    // stay gated below regardless — this is specifically "is there a map
    // at all," which even isSelfMode's own "never disabled" comment above
    // doesn't override: turning off the WHOLE map means the whole map,
    // full stop, as specified.
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::Map)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"FEATURE_DISABLED\"}");
        return;
    }

    bool showAll = g_companionCfg.mapShowAllPlayers;
    bool isPartyMode = (mode == "party");
    bool isSpeciesMode = (mode == "species");
    // [Correction] "self" — always allowed regardless of the two toggles
    // below or showAll; as specified the map must
    // never be fully "disabled," worst case it only ever shows the
    // caller's own location. MapViewModel offers this as the dropdown's
    // fallback option whenever both party and species are turned off.
    bool isSelfMode = (mode == "self");
    if (!showAll && !isPartyMode && !isSpeciesMode && !isSelfMode) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_MODE\"}");
        return;
    }
    // Enforced here regardless of what
    // MapViewModel actually offers in its dropdown — a hidden option is a
    // UI convenience, not a security boundary; the server is what
    // actually decides which mode(s) exist on this install. showAll
    // bypasses this entirely by design (it's a stronger, admin-opted-into
    // override of both individual mode toggles, same relationship
    // mapShowAllPlayers already has to party/species filtering itself).
    // isSelfMode is deliberately never gated here at all — see its own
    // comment above.
    if (!showAll) {
        // IsEnabled(FeatureId::MapParty/MapSpecies) now,
        // not the raw g_companionCfg flag — this is actual enforcement,
        // so using the raw flag meant a feature_toggle.ini override of
        // map_party/map_species had no real effect here even though the
        // session-info report above (now fixed too) would have shown the
        // correct state.
        if (isPartyMode && !ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MapParty)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"MODE_DISABLED\"}");
            return;
        }
        if (isSpeciesMode && !ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MapSpecies)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"MODE_DISABLED\"}");
            return;
        }
    }

    auto reqSnap = ETUM::g_snapshots.get(sess->steamId64);
    int32_t requesterGroupId = reqSnap.has_value() ? reqSnap->groupId : 0;
    std::wstring requesterPartyCode = g_partyCodes.GetCode(sess->steamId64);
    // [Correction] Species mode's target is the CALLER's OWN current,
    // ALIVE species — never a client-supplied name (the old design let a
    // player type any species and scout for prey/threats they weren't
    // actually playing, which is a cheat vector). A dead requester, or
    // one with no captured species yet, simply sees nobody in species
    // mode — not an error, just "nothing to compare against yet."
    std::wstring requesterSpecies;
    if (isSpeciesMode && reqSnap.has_value() && reqSnap->isAlive)
        requesterSpecies = ETUM::dino_restore::GetCachedSpecies(sess->steamId64);

    std::string arr = "[";
    bool first = true;
    for (const auto& sid : ETUM::g_presence.allSteamIds()) {
        auto snap = ETUM::g_snapshots.get(sid);
        if (!snap.has_value()) continue;
        // [Correction] Added "|| !snap->isAlive" — a dead player (health
        // <= 0) never appears on the map, themselves included. As specified: species mode especially must never
        // let a dead player linger as a visible (and species-matchable)
        // dot — a corpse can otherwise stay hasValidPawn==true for a
        // while after death (see mod_dino_restore.cpp's own death-edge
        // comments), so hasValidPawn alone isn't enough here.
        // [Map calibration] Admin free-cam is now an exception FOR THE
        // REQUESTER ONLY. Everyone else in free-cam stays hidden exactly
        // as before — an admin ghosting around must never appear on other
        // players' maps.
        //
        // Two reasons to show it to yourself. First, calibration: lining
        // the map up needs two readings from opposite corners of the
        // island, and flying there in free-cam is the difference between
        // a minute and a long swim. Second, and less obvious: without
        // this, entering free-cam removed you from your own map, which
        // the client's death detection (absence for three consecutive
        // polls) could not distinguish from dying — so it discarded the
        // trail and fired the capture-at-death screenshot every time an
        // admin opened free-cam.
        //
        // Reading position off an admin pawn is safe, unlike the dino
        // reads that caused the free-cam crash: RootComponent (0x1C0) and
        // RelativeLocation (0x148) are AActor/USceneComponent offsets
        // present on every pawn, not TICharacterBase ones that fall past
        // the end of a smaller object.
        bool selfInFreeCam = snap->isAdminFreeCam && sid == sess->steamId64;
        if (!snap->hasValidPawn || snap->isSpectating || !snap->isAlive) continue;
        if (snap->isAdminFreeCam && !selfInFreeCam) continue;

        // [Correction] Your own dot is ALWAYS included (once past the
        // alive/valid-pawn filter above), in EVERY mode — as specified, the map must never hide you from
        // yourself. party/species matching below only ever ADDS other
        // players on top of this; it never gates your own inclusion.
        bool include = showAll || sid == sess->steamId64;
        if (!include && isPartyMode) {
            bool sameGroup = requesterGroupId != 0 && snap->groupId == requesterGroupId;
            std::wstring candidateCode = g_partyCodes.GetCode(sid);
            bool sameCode = !requesterPartyCode.empty() && !candidateCode.empty() &&
                candidateCode == requesterPartyCode;
            include = sameGroup || sameCode;
        }
        else if (!include && isSpeciesMode) {
            // [Correction — respawn/entomb] HasCannibalMutationCached/
            // GetCachedSpecies are the respawn-aware caches (mod_dino_restore.h)
            // — cleared to false/empty the moment a player's pawn changes,
            // not left showing a previous dino's values. growth is the
            // live per-heartbeat-tick value, not cached.
            include = snap->growth >= 0.5f && !requesterSpecies.empty() &&
                !ETUM::dino_restore::HasCannibalMutationCached(sid) &&
                ETUM::dino_restore::GetCachedSpecies(sid) == requesterSpecies;
        }
        // isSelfMode adds no further matching — include is already
        // showAll||self from above, which is exactly "just me" (or
        // everyone, under showAll).
        if (!include) continue;

        std::string steamNarrow;
        steamNarrow.reserve(sid.size());
        for (wchar_t c : sid) steamNarrow.push_back((char)(c & 0x7F));

        std::string displayNameUtf8;
        if (auto rec = ETUM::g_presence.findBySteamId(sid); rec.has_value())
            displayNameUtf8 = WideToUtf8(rec->displayName);

        // [Map position fix] Prefer the capture-cached position over the
        // heartbeat's own worldPosX/Y. The two read the position from
        // different places and disagree in practice: with a player parked
        // at the Gateway facility (Long -40,836 / Lat 114,066 per the
        // game's own Asset Location box, corroborated by that same
        // player's live_dino.json capture reading x=-40671 y=114039), the
        // heartbeat-sourced dot rendered near the map image's top-left
        // corner — hundreds of thousands of units away, and off the map
        // entirely on the Y axis.
        //
        // The capture path is the one that has actually been checked
        // against ground truth, so the map uses it and falls back to the
        // heartbeat value only when no capture exists yet (a player in
        // their first few seconds online). The fallback is deliberately
        // kept rather than dropped: an unverified dot beats no dot, and
        // it self-corrects within one capture interval.
        double wx = snap->worldPosX, wy = snap->worldPosY, wz = snap->worldPosZ;

        // Which position source to serve is now an operator
        // choice — see CompanionConfig::mapPositionSource.
        //
        //   "capture"   (default) — GetCharacterData's TIPlayerData.Location.
        //                Verified against the game's own Asset Location box,
        //                but only as fresh as live_update_interval_ms.
        //   "heartbeat" — USceneComponent::RelativeLocation off the live
        //                pawn, refreshed every position_poll_ms (50ms by
        //                default). Far fresher, and the same read that feeds
        //                Mumble positional audio, so it is also the one that
        //                exhibited the ~10x scaling problem.
        //
        // Both paths still compute the other value and log any disagreement
        // below, so switching to heartbeat does not stop us noticing if it
        // drifts again — and does not silently hide a regression.
        bool wantCapture = (g_companionCfg.mapPositionSource != "heartbeat");
        double capX = wx, capY = wy, capZ = wz;
        long long captureAgeMs = 0;
        bool haveCapture = ETUM::dino_restore::GetCachedWorldPosition(sid, capX, capY, capZ, &captureAgeMs);

        // Capture is the fallback for heartbeat mode too: a snapshot with no
        // valid pawn read yet would otherwise serve a zeroed position, which
        // renders as a marker sitting in the middle of the island.
        bool fromCapture = haveCapture && (wantCapture || (wx == 0.0 && wy == 0.0));
        if (fromCapture) { wx = capX; wy = capY; wz = capZ; }

        // Logged unconditionally while the heartbeat read is still
        // suspect: this is the single line that will identify what
        // USceneComponent::RelativeLocation is actually returning, which
        // matters beyond the map — Mumble positional audio reads the same
        // pawnX/Y/Z and has never been tested, so if these two columns
        // disagree, proximity audio is placing every player wrong too.
        // [Correction] Gated on the capture being FRESH.
        //
        // This originally compared the two sources unconditionally and
        // produced a stream of warnings — 54 in one short session, all of
        // them false. The capture refreshes every
        // dinoLiveUpdateIntervalMs (5s) while the heartbeat refreshes
        // every 50ms, so a moving player's two values legitimately differ
        // by however far they travelled in between. The giveaway in those
        // logs was that only 2 distinct capture values appeared against 19
        // heartbeat values, with dz exactly 0.0 — a frozen reading, not a
        // wrong one.
        //
        // Comparing only within 500ms of a capture makes any remaining
        // difference genuine. The original ~10x discrepancy this was built
        // to catch would still trip it instantly, since that showed up in
        // Z as well and at a magnitude no amount of travel explains.
        if (haveCapture && captureAgeMs >= 0 && captureAgeMs < 500) {
            double dx = capX - snap->worldPosX, dy = capY - snap->worldPosY;
            if (dx * dx + dy * dy > 1000.0 * 1000.0) {
                // Ratio as well as the raw pair: a constant ratio across
                // players and positions means a pure scale error (the ~10x
                // case) and is directly actionable; a varying one means
                // something other than scale and needs different treatment.
                double rx = (snap->worldPosX != 0.0) ? (snap->worldPosX / capX) : 0.0;
                double ry = (snap->worldPosY != 0.0) ? (snap->worldPosY / capY) : 0.0;
                LOG_WARN("[Map] Position source disagreement for %ls (capture was %lldms old): capture=(%.1f, %.1f, %.1f) "
                    "heartbeat/RelativeLocation=(%.1f, %.1f, %.1f) ratio=(%.4f, %.4f). Serving the %s "
                    "value. The heartbeat read also feeds Mumble positional audio, so a gap here "
                    "means proximity audio is mispositioned by the same factor.",
                    sid.c_str(), captureAgeMs, capX, capY, capZ,
                    snap->worldPosX, snap->worldPosY, snap->worldPosZ, rx, ry,
                    fromCapture ? "capture" : "heartbeat");
            }
        }

        // Look direction, SENT ONLY TO THE PLAYER THEMSELVES.
        // Deliberately not broadcast even to party members: where someone
        // is looking is tactically far more revealing than where they are,
        // and a party overlay showing every member's facing would change
        // how the game is played in a way a position dot does not.
        //
        // The snapshot already carries the camera forward vector, but in
        // MUMBLE space (right-handed, Y-up). Converting back to the map
        // plane here keeps that coordinate-system knowledge next to
        // coord::ue5_to_mumble, which defines it, rather than duplicating
        // the convention in the client where it would silently rot if the
        // converter ever changed:
        //     Mumble X =  UE Y   ->  map vertical component
        //     Mumble Z = -UE X   ->  map horizontal component (negated)
        std::string lookFields;
        if (sid == sess->steamId64) {
            double lookX = -static_cast<double>(snap->fwdZ); // world X component
            double lookY =  static_cast<double>(snap->fwdX); // world Y component
            lookFields = ",\"lookX\":" + std::to_string(lookX) +
                         ",\"lookY\":" + std::to_string(lookY);
        }

        if (!first) arr += ",";
        first = false;
        arr += "{\"steamId\":\"" + json::JsonEscape(steamNarrow) + "\","
            "\"displayName\":\"" + json::JsonEscape(displayNameUtf8) + "\","
            "\"worldX\":" + std::to_string(wx) + ","
            "\"worldY\":" + std::to_string(wy) + ","
            "\"worldZ\":" + std::to_string(wz) + ","
            // Lets the client pick its own marker out of the
            // list without knowing its own SteamID — which it currently
            // doesn't retain anywhere. Same approach GET_WAYPOINTS already
            // uses, and it keeps "which one is me" a server answer rather
            // than a client comparison that could silently mismatch.
            "\"mine\":" + (sid == sess->steamId64 ? "true" : "false") + ","
            // Flagged so the client can treat it differently from ordinary
            // movement — notably by not recording it into the walked
            // trail, which is meant to be where the DINOSAUR went.
            "\"freecam\":" + (selfInFreeCam ? "true" : "false") + lookFields + "}";
    }

    arr += "]";

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"positions\":" + arr + "}}");
}

// No target-steamId — a player can
// only ever set/clear THEIR OWN code, same posture as
// handleGetMyCreatorStats. Length-capped defensively (party codes are
// meant to be short tags like "ABC123", not free text) — matched exactly
// on GET_LIVE_MAP_POSITIONS' party-mode filter, so no case-folding here:
// what a player types is what their party-mates need to type back.
void CompanionTcpServer::handleSetPartyCode(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& code)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    std::string trimmed = code;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) trimmed.pop_back();
    if (trimmed.empty() || trimmed.size() > 24) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_CODE\"}");
        return;
    }

    bool ok = g_partyCodes.SetCode(sess->steamId64, std::wstring(trimmed.begin(), trimmed.end()));
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":" + (ok ? "true" : "false") + "}");
}

void CompanionTcpServer::handleClearPartyCode(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    g_partyCodes.ClearCode(sess->steamId64);
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true}");
}

// The single definition of "is in my party", used by BOTH
// GET_LIVE_MAP_POSITIONS and GET_WAYPOINTS. Extracted deliberately: if the
// two grew separate copies, a difference between them would become an
// oracle — e.g. seeing a waypoint from someone whose dot is hidden would
// leak that they exist and roughly where they are.
//
// Note this needs the CANDIDATE to be online, because GroupId only exists
// on the live per-tick snapshot. An offline party member's waypoints
// therefore don't show. That's intentional rather than a limitation to
// route around: their group membership at this instant is genuinely
// unknown, and assuming it persisted is how a player keeps seeing markers
// from someone who left the group hours ago.
bool CompanionTcpServer::isPartyVisibleTo(const std::wstring& viewerSteamId, int32_t viewerGroupId,
    const std::wstring& viewerPartyCode, const std::wstring& candidateSteamId) const
{
    if (candidateSteamId == viewerSteamId) return true;

    auto snap = ETUM::g_snapshots.get(candidateSteamId);
    if (!snap.has_value()) return false;

    bool sameGroup = viewerGroupId != 0 && snap->groupId == viewerGroupId;
    std::wstring candidateCode = g_partyCodes.GetCode(candidateSteamId);
    bool sameCode = !viewerPartyCode.empty() && !candidateCode.empty() &&
        candidateCode == viewerPartyCode;
    return sameGroup || sameCode;
}

void CompanionTcpServer::handleAddWaypoint(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& label, double worldX, double worldY, bool shared)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (!g_companionCfg.waypointsEnabled) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"DISABLED\"}");
        return;
    }

    std::string trimmed = label;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) trimmed.pop_back();
    // Length-capped server-side regardless of what the client enforces —
    // the label is echoed to every party member, so an unbounded one is
    // both a storage and a display problem for people who didn't write it.
    if (trimmed.empty() || trimmed.size() > 40) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_LABEL\"}");
        return;
    }

    // Sharing is refused rather than silently downgraded when the server
    // has it off: a player who ticked "share" and got a private waypoint
    // with no explanation would reasonably assume their party could see it.
    if (shared && !g_companionCfg.waypointsSharingAllowed) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SHARING_DISABLED\"}");
        return;
    }

    bool wasDuplicate = false;
    uint64_t id = g_waypoints.Add(sess->steamId64,
        std::wstring(trimmed.begin(), trimmed.end()), worldX, worldY, shared,
        g_companionCfg.waypointsMaxPerPlayer, &wasDuplicate);

    if (wasDuplicate) {
        // WARN rather than DIAG: this firing at all means a second
        // ADD_WAYPOINT arrived for a placement the player made once, and
        // the source of that second request is still unidentified. The
        // store suppresses the duplicate so the player sees the right
        // result, but the line needs to be visible so the cause can
        // finally be traced.
        LOG_WARN("[Waypoints] Suppressed a duplicate ADD_WAYPOINT from %ls "
            "(label='%s', %.1f/%.1f) — an identical waypoint was created within the last "
            "3s and was returned instead of a second one. If this appears once per "
            "placement, the client is sending the request twice.",
            sess->steamId64.c_str(), trimmed.c_str(), worldX, worldY);
    }

    if (id == 0) {
        // Add() refuses on a full list or a non-finite coordinate. LIMIT is
        // the overwhelmingly likely one and the only one a player can act
        // on, so it's what they're told.
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"LIMIT\"}");
        return;
    }

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
        "\",\"ok\":true,\"data\":{\"id\":" + std::to_string(id) + "}}");
}

void CompanionTcpServer::handleDeleteWaypoint(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    uint64_t id)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    // Ownership is enforced inside Delete() by keying on sess->steamId64 —
    // the request never supplies an owner, so a party member's id is
    // simply not found rather than deleted.
    bool ok = g_waypoints.Delete(sess->steamId64, id);
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":" + (ok ? "true" : "false") + "}");
}

void CompanionTcpServer::handleSetWaypointShared(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    uint64_t id, bool shared)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (shared && !g_companionCfg.waypointsSharingAllowed) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SHARING_DISABLED\"}");
        return;
    }
    // Un-sharing is always permitted, even when sharing is disabled —
    // turning the server setting off must not strand a player with a
    // waypoint they can no longer make private.
    bool ok = g_waypoints.SetShared(sess->steamId64, id, shared);
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":" + (ok ? "true" : "false") + "}");
}

void CompanionTcpServer::handleGetWaypoints(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (!g_companionCfg.waypointsEnabled) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"waypoints\":[]}}");
        return;
    }

    auto reqSnap = ETUM::g_snapshots.get(sess->steamId64);
    int32_t viewerGroupId = reqSnap.has_value() ? reqSnap->groupId : 0;
    std::wstring viewerCode = g_partyCodes.GetCode(sess->steamId64);

    // Deliberately NOT gated on mapShowAllPlayers. That toggle is an admin
    // decision about POSITIONS — "everyone can see where everyone is" — and
    // does not extend to broadcasting player-authored notes to the whole
    // server. Waypoints stay party-scoped on every install.
    std::string arr = "[";
    bool first = true;

    // Iterating online players (not the whole store) keeps this O(online)
    // and means an offline player's markers can't be enumerated.
    std::vector<std::wstring> candidates = ETUM::g_presence.allSteamIds();
    if (std::find(candidates.begin(), candidates.end(), sess->steamId64) == candidates.end())
        candidates.push_back(sess->steamId64); // always include yourself

    for (const auto& sid : candidates) {
        if (!isPartyVisibleTo(sess->steamId64, viewerGroupId, viewerCode, sid)) continue;

        bool isMine = (sid == sess->steamId64);
        std::string ownerNarrow;
        ownerNarrow.reserve(sid.size());
        for (wchar_t c : sid) ownerNarrow.push_back((char)(c & 0x7F));

        // Display name comes from PresenceRegistry, not the snapshot —
        // ETUMPlayerState carries no name field. Same source and same
        // WideToUtf8 conversion handleGetLiveMapPositions already uses, so
        // a player's waypoint label and their map dot agree on spelling.
        std::string ownerName;
        if (auto rec = ETUM::g_presence.findBySteamId(sid); rec.has_value())
            ownerName = json::JsonEscape(WideToUtf8(rec->displayName));

        for (const auto& wp : g_waypoints.GetForPlayer(sid)) {
            // You always see all of your own. Someone else's is visible
            // only if THEY marked it shared and the server permits
            // sharing at all — checked here rather than at save time so
            // turning waypoints_sharing_allowed off takes effect
            // immediately for already-shared markers.
            if (!isMine && (!wp.shared || !g_companionCfg.waypointsSharingAllowed)) continue;

            std::string labelNarrow;
            labelNarrow.reserve(wp.label.size());
            for (wchar_t c : wp.label) labelNarrow.push_back((char)(c & 0x7F));

            if (!first) arr += ",";
            first = false;
            arr += "{\"id\":" + std::to_string(wp.id) + ","
                "\"ownerSteamId\":\"" + json::JsonEscape(ownerNarrow) + "\","
                "\"ownerName\":\"" + ownerName + "\","
                "\"label\":\"" + json::JsonEscape(labelNarrow) + "\","
                "\"worldX\":" + std::to_string(wp.worldX) + ","
                "\"worldY\":" + std::to_string(wp.worldY) + ","
                "\"mine\":" + (isMine ? "true" : "false") + ","
                "\"shared\":" + (wp.shared ? "true" : "false") + "}";
        }
    }
    arr += "]";

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
        "\",\"ok\":true,\"data\":{\"waypoints\":" + arr + "}}");
}

// [Multi-point] The map image is 7800 x 7817 px (MapViewModel.ImageWidth/Height). Needed only to derive the four legacy
// bounds from an affine, so an app that predates the multi-point calibration still shows a sensible map.
static constexpr double kMapCalImageW = 7800.0;
static constexpr double kMapCalImageH = 7817.0;
static constexpr size_t kMapCalMaxPoints = 64;

// Lenient on purpose about shape (a non-array or an oversized list is rejected; individual malformed entries are skipped)
// and strict about values: everything stored here is served to every client and written to an ini.
static bool ParseMapCalPointsJson(const std::string& text, std::vector<ETUM::companion::CompanionConfig::MapCalPoint>& out)
{
    out.clear();
    if (text.empty()) return true;
    ETUM::json::JsonValue root;
    if (!ETUM::json::Parse(text, root) || !root.isArray()) return false;
    if (root.arrVal.size() > kMapCalMaxPoints) return false;
    for (const auto& item : root.arrVal) {
        if (!item.isObject()) continue;
        ETUM::companion::CompanionConfig::MapCalPoint p;
        p.wx = item.num("wx", std::nan("")); p.wy = item.num("wy", std::nan(""));
        p.px = item.num("px", std::nan("")); p.py = item.num("py", std::nan(""));
        p.on = item.bl("on", true);
        if (!std::isfinite(p.wx) || !std::isfinite(p.wy) || !std::isfinite(p.px) || !std::isfinite(p.py)) continue;
        if (std::fabs(p.wx) > 1.0e8 || std::fabs(p.wy) > 1.0e8 || std::fabs(p.px) > 1.0e6 || std::fabs(p.py) > 1.0e6) continue;
        out.push_back(p);
    }
    return true;
}

static std::string BuildMapCalPointsJson(const std::vector<ETUM::companion::CompanionConfig::MapCalPoint>& pts)
{
    std::string s = "[";
    char buf[192];
    for (size_t i = 0; i < pts.size(); ++i) {
        snprintf(buf, sizeof(buf), "%s{\"wx\":%.6f,\"wy\":%.6f,\"px\":%.4f,\"py\":%.4f,\"on\":%s}",
            i ? "," : "", pts[i].wx, pts[i].wy, pts[i].px, pts[i].py, pts[i].on ? "true" : "false");
        s += buf;
    }
    return s + "]";
}

static std::string BuildMapCalAffineJson(const double (&a)[6])
{
    char buf[256];
    snprintf(buf, sizeof(buf), "[%.17g,%.17g,%.17g,%.17g,%.17g,%.17g]", a[0], a[1], a[2], a[3], a[4], a[5]);
    return buf;
}

void CompanionTcpServer::handleSetMapCalibration(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const json::FlatObject& obj)
{
    auto fail = [&](const char* err) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + err + "\"}");
    };
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (!sess->isAdmin) { fail("NOT_ADMIN"); return; }

    // Validated here rather than trusting the client's own solver. A zero or non-finite transform divides by zero (or
    // produces non-finite pixels) in every client's WorldToScreen, which crashes their layout pass - so one bad
    // calibration would take down every connected app, not just the sender's.
    const bool hasAffine = json::Has(obj, "affineA");
    double minX = 0, maxX = 0, minY = 0, maxY = 0;
    double af[6] = { 0, 0, 0, 0, 0, 0 };
    std::vector<ETUM::companion::CompanionConfig::MapCalPoint> pts;

    if (hasAffine) {
        static const char* keys[6] = { "affineA", "affineB", "affineC", "affineD", "affineE", "affineF" };
        for (int i = 0; i < 6; ++i) af[i] = json::GetNumber(obj, keys[i], std::nan(""));
        for (int i = 0; i < 6; ++i) if (!std::isfinite(af[i])) { fail("BAD_AFFINE"); return; }
        const double det = af[0] * af[4] - af[1] * af[3];
        if (!(std::fabs(det) > 1e-15) || std::fabs(af[0]) < 1e-15 || std::fabs(af[4]) < 1e-15) { fail("BAD_AFFINE"); return; }
        // Sanity: a real map is ~100-300 world units (cm) per pixel; an affine far outside that is a broken solve, and
        // one such value moves everybody's map. Generous bounds - this is a guard rail, not a tuning knob.
        const double upp = 1.0 / std::sqrt(std::fabs(det));
        if (!(upp > 10.0 && upp < 5000.0)) { fail("BAD_AFFINE"); return; }
        minX = -af[2] / af[0]; maxX = minX + kMapCalImageW / af[0];
        minY = -af[5] / af[4]; maxY = minY + kMapCalImageH / af[4];
        if (!std::isfinite(minX) || !std::isfinite(maxX) || !std::isfinite(minY) || !std::isfinite(maxY) ||
            maxX - minX == 0.0 || maxY - minY == 0.0) { fail("BAD_AFFINE"); return; }
        if (!ParseMapCalPointsJson(json::GetString(obj, "pointsJson"), pts)) { fail("BAD_POINTS"); return; }
    } else {
        minX = json::GetNumber(obj, "minX", 0.0); maxX = json::GetNumber(obj, "maxX", 0.0);
        minY = json::GetNumber(obj, "minY", 0.0); maxY = json::GetNumber(obj, "maxY", 0.0);
        if (!std::isfinite(minX) || !std::isfinite(maxX) || !std::isfinite(minY) || !std::isfinite(maxY) ||
            maxX - minX == 0.0 || maxY - minY == 0.0) { fail("BAD_BOUNDS"); return; }
    }

    g_companionCfg.mapCalMinX = minX;
    g_companionCfg.mapCalMaxX = maxX;
    g_companionCfg.mapCalMinY = minY;
    g_companionCfg.mapCalMaxY = maxY;
    g_companionCfg.mapCalHasAffine = hasAffine;                       // a bounds-only calibration supersedes (and clears) any affine
    for (int i = 0; i < 6; ++i) g_companionCfg.mapCalAffine[i] = hasAffine ? af[i] : 0.0;
    g_companionCfg.mapCalPoints = pts;
    ++g_companionCfg.mapCalRevision;   // clients only re-download when this moves

    ini::IniReader cal;
    cal.load(g_companionCfg.mapCalibrationFile); // keep any unrelated keys
    char buf[96];
    snprintf(buf, sizeof(buf), "%.10f", minX); cal.setString("bounds", "min_x", buf);
    snprintf(buf, sizeof(buf), "%.10f", maxX); cal.setString("bounds", "max_x", buf);
    snprintf(buf, sizeof(buf), "%.10f", minY); cal.setString("bounds", "min_y", buf);
    snprintf(buf, sizeof(buf), "%.10f", maxY); cal.setString("bounds", "max_y", buf);
    cal.setString("bounds", "revision", std::to_string(g_companionCfg.mapCalRevision));
    cal.setString("affine", "enabled", hasAffine ? "1" : "0");
    if (hasAffine) {
        static const char* names[6] = { "a", "b", "c", "d", "e", "f" };
        for (int i = 0; i < 6; ++i) { snprintf(buf, sizeof(buf), "%.17g", af[i]); cal.setString("affine", names[i], buf); }
    }
    cal.setString("points", "count", std::to_string(pts.size()));
    for (size_t i = 0; i < pts.size(); ++i) {
        char line[160];
        snprintf(line, sizeof(line), "%.6f,%.6f,%.4f,%.4f,%d", pts[i].wx, pts[i].wy, pts[i].px, pts[i].py, pts[i].on ? 1 : 0);
        cal.setString("points", ("p" + std::to_string(i)).c_str(), line);
    }

    if (!cal.saveAs(g_companionCfg.mapCalibrationFile)) {
        // In-memory values already updated, so the running server and every client still get the new calibration - it
        // just won't survive a restart. Reported as success with a warning rather than failure, because the admin's
        // calibration DID take effect.
        LOG_WARN("[MapCal] Failed to write %ls - the new calibration is live but will not survive a restart.",
            g_companionCfg.mapCalibrationFile.c_str());
    } else if (hasAffine) {
        LOG_BASIC("[MapCal] Calibration updated by %ls (revision %u): affine from %zu readings, equivalent bounds X[%.1f..%.1f] Y[%.1f..%.1f]",
            sess->steamId64.c_str(), g_companionCfg.mapCalRevision, pts.size(), minX, maxX, minY, maxY);
    } else {
        LOG_BASIC("[MapCal] Calibration updated by %ls (revision %u): X[%.1f..%.1f] Y[%.1f..%.1f]",
            sess->steamId64.c_str(), g_companionCfg.mapCalRevision, minX, maxX, minY, maxY);
    }

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
        "\",\"ok\":true,\"data\":{\"revision\":" + std::to_string(g_companionCfg.mapCalRevision) + "}}");
}

// A stable per-zone identifier for this server run: the spawner's address.
// Stable because the actor pointers are cached and only replaced by a
// rediscovery, which reissues the whole set anyway. It exists so a pushed
// update can be matched to the zone it replaces instead of the client
// having to re-fetch all 82 to learn that one changed.
static std::string ZoneIdOf(const ETUM::companion::MapZone& z)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%llX", (unsigned long long)z.actorPtr);
    return std::string(buf);
}

// The single place a zone becomes JSON.
//
// Extracted so GET_MAP_ZONES and the change push emit byte-identical zone
// objects. They were about to be two copies of the same forty lines, and
// the activeForYou rules in particular have been wrong twice already —
// having them in two places would guarantee a third.
//
// myFoodType is the RECIPIENT's, not the zone's: activeForYou is a
// per-player answer, which is why a pushed update has to be built once per
// session rather than broadcast verbatim.

// True when `id` appears in either stride reading of the array. Checking
// both is deliberate: ETIFoodType's stride turned out to be 8 when every
// reasonable expectation said 1, so the correct stride for TArray<int32> is
// treated as unknown until a real match proves it. A false positive needs
// the player's own ID to appear at the wrong stride by coincidence, which
// is far less likely than silently missing every match.
static bool ContainsId(const std::vector<int32_t>& s4, const std::vector<int32_t>& s8, int32_t id)
{
    if (id <= 0) return false;
    for (int32_t v : s4) if (v == id) return true;
    for (int32_t v : s8) if (v == id) return true;
    return false;
}

static void AppendZoneJson(std::string& out, const ETUM::companion::MapZone& z,
                           uint8_t myFoodType, int32_t myCharacterId, uintptr_t myMigrationZone)
{
    // MigrationVisitorIDs holds the IDs the game has already counted at this
    // zone, so the same lookup tells the client whether the asking player has
    // been here (prime progress, read rather than inferred).
    const bool visited = ContainsId(z.visitorIds4, z.visitorIds8, myCharacterId);

    // The game stores each dinosaur's personal migration zone on the dinosaur
    // itself, so this is a direct pointer match rather than an inference.
    const bool isMyZone = myMigrationZone != 0 && z.actorPtr == myMigrationZone;

    out += "{\"zoneId\":\"" + ZoneIdOf(z) + "\",\"x\":" + std::to_string(z.worldX) +
           ",\"y\":" + std::to_string(z.worldY) +
           ",\"shape\":" + std::to_string((int)z.shape) +
           ",\"radius\":" + std::to_string(z.radius) +
           ",\"extentX\":" + std::to_string(z.extentX) +
           ",\"extentY\":" + std::to_string(z.extentY) +
           ",\"sanctuary\":" + (z.isSanctuary ? "true" : "false") +
           ",\"migrating\":" + (z.isMigrating ? "true" : "false") +
           ",\"massMigration\":" + std::string(z.isMassMigration ? "true" : "false") +
           ",\"active\":" + (z.isActive ? "true" : "false") +
           ",\"alreadyVisited\":" + std::string(visited ? "true" : "false") +
           ",\"usesMigration\":" + std::string(z.usesMigration ? "true" : "false") +
           ",\"eligibleSpecies\":" + std::string(z.eligibleForSpeciesMigration ? "true" : "false") +
           ",\"eligiblePlayer\":" + std::string(z.eligibleForPlayerMigration ? "true" : "false") +
           ",\"yourMigrationZone\":" + std::string(isMyZone ? "true" : "false") +
           ",\"lastMassMigrationZone\":" + std::string(z.isLastMassMigrationZone ? "true" : "false") +
           ",\"areaShapeRaw\":" + std::to_string((int)z.areaShapeRaw) +
           ",\"migrationDinoTypes\":" + std::to_string(z.migrationDinoTypeCount);

    // "Active for you" means something is currently sending this player's
    // species to the zone.
    //
    //  - A sanctuary is a permanent map feature with no on/off state, so it
    //    always reads active.
    //  - The zone the game has assigned to the player's own dinosaur
    //    (PlayerMigrationZone) counts. This is the authoritative signal.
    //  - A species migration that lists the player's species counts. This is
    //    the new migration system, and how the game flags these zones is still
    //    being confirmed from live logs, so treat it as provisional.
    //  - Anything else needs an activity flag (bMigrateHere,
    //    bBecameMassMigration or bStayActive). A mass migration is global. A
    //    basic migration applies when MigrationDinoTypes names the player's
    //    species; an empty list names nobody, so nobody gets it.
    const bool rawActive = z.isMigrating || z.isMassMigration || z.isActive;

    bool speciesForMe = false;
    if (myFoodType != 0xFF) {
        for (uint8_t t : z.speciesMigrationDinoTypes) {
            if (t == myFoodType) { speciesForMe = true; break; }
        }
    }

    bool forMe;
    if (z.isSanctuary)                    forMe = true;   // always on the map
    else if (isMyZone)                    forMe = true;   // the game's own assignment for this dinosaur
    else if (speciesForMe)                forMe = true;   // species migration names this species
    else if (!rawActive)                  forMe = false;
    else if (z.isMassMigration)           forMe = true;   // global by definition
    else if (myFoodType == 0xFF)          forMe = true;   // species unknown, so don't under-report
    else if (z.migrationDinoTypes.empty()) forMe = false;
    else {
        forMe = false;
        for (uint8_t t : z.migrationDinoTypes) {
            if (t == myFoodType) { forMe = true; break; }
        }
    }
    out += ",\"activeForYou\":" + std::string(forMe ? "true" : "false");

    // Named, not just counted, so the client can say which species a
    // species migration is for.
    out += ",\"speciesMigrationSpecies\":[";
    for (size_t si = 0; si < z.speciesMigrationDinoTypes.size(); ++si) {
        if (si) out += ",";
        out += "\"" + json::JsonEscape(std::string(FoodTypeName(z.speciesMigrationDinoTypes[si]))) + "\"";
    }
    out += "]";

    // Named, not just counted, so the client can say WHICH species a
    // migration is for instead of "1 of 3".
    out += ",\"migrationSpecies\":[";
    for (size_t si = 0; si < z.migrationDinoTypes.size(); ++si) {
        if (si) out += ",";
        out += "\"" + json::JsonEscape(std::string(FoodTypeName(z.migrationDinoTypes[si]))) + "\"";
    }
    out += "]";

    // Outline only for spline zones, and omitted entirely when empty —
    // circles and boxes are fully described by centre plus size, so
    // sending an empty array for all ~80 zones would be pure overhead
    // on every refresh.
    if (!z.outline.empty()) {
        out += ",\"outline\":[";
        bool firstPt = true;
        for (const auto& pt : z.outline) {
            if (!firstPt) out += ",";
            firstPt = false;
            out += "[" + std::to_string(pt.first) + "," + std::to_string(pt.second) + "]";
        }
        out += "]";
    }
    out += "}";
}

void CompanionTcpServer::handleAdminSetCustomZones(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& zonesJson, int required)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // Re-verify fresh, never trust the cached flag alone.
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    std::string err;
    if (!ETUM::custom_prime::SetZones(zonesJson, required, err)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" +
            json::JsonEscape(err) + "\"}");
        return;
    }
    LOG_BASIC("[CustomPrime] %ls edited the custom zones.", sess->steamId64.c_str());
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

void CompanionTcpServer::handleGetMapZones(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // Disabled returns an empty list rather than an error, so a client on a
    // server with zones off simply shows nothing instead of surfacing a
    // failure the player can do nothing about.
    if (!g_companionCfg.mapZonesEnabled) {
        // Logged once per session. Without this, a disabled overlay and a
        // client that never asked look identical in the log — both are just
        // an absence of [MapZones] lines — which is exactly the ambiguity
        // that made the first zone test unreadable.
        if (!sess->loggedZonesDisabled) {
            sess->loggedZonesDisabled = true;
            LOG_BASIC("[MapZones] %ls requested the zone overlay but zones_enabled=false in companion.ini — "
                "returning an empty list. Set it to true and restart to enable zone tracking.",
                sess->steamId64.c_str());
        }
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"zones\":[]}}");
        return;
    }

    LOG_DIAG("[MapZones] Zone request from %ls", sess->steamId64.c_str());

    auto zones = ETUM::companion::g_mapZones.GetZones();

    // [Map zones] The requester's own species, so activity can be reported
    // FOR THEM rather than in the abstract. A basic migration names the
    // ETIFoodTypes it applies to; one that doesn't include you is not
    // something you can act on, and showing it lit up is noise that
    // competes with the migrations that are actually yours.
    //
    // 0xFF means unknown (no live pawn, or not a dinosaur). In that case
    // every zone falls back to its raw state rather than being reported as
    // dormant — "we can't tell" must not look like "nothing is happening".
    uint8_t myFoodType = 0xFF;
    int32_t myCharacterId = 0;
    uintptr_t myMigrationZone = 0;
    if (auto reqSnap = ETUM::g_snapshots.get(sess->steamId64); reqSnap.has_value()) {
        myFoodType      = reqSnap->foodType;
        myCharacterId   = reqSnap->characterId;
        myMigrationZone = reqSnap->migrationZone;
    }

    // [Map zones] The requester's own species NAME, for the client's zone
    // labels. A zone whose migration doesn't include your food type is
    // reported dormant, and "dormant for Ceratosaurus" says why in a way
    // that "dormant" alone does not — the player can see it's the zone
    // that's wrong for them, not the zone that's asleep.
    //
    // GetCachedSpecies, not a fresh snapshot read: it's the same
    // respawn-aware cache GET_LIVE_MAP_POSITIONS' species filter already
    // uses, so the Map can't label a zone against one species while
    // filtering dots by another. Empty when there's been no capture yet
    // (fresh login, not possessing a dinosaur) — the client falls back to
    // unqualified "dormant" rather than inventing a species.
    const std::wstring mySpecies = ETUM::dino_restore::GetCachedSpecies(sess->steamId64);

    {
        bool matched = false;
        for (const auto& z : zones) if (myMigrationZone != 0 && z.actorPtr == myMigrationZone) { matched = true; break; }
        if (myMigrationZone == 0)
            LOG_DIAG("[MapZones] %ls has no personal migration zone (pointer is null or no live dino)", sess->steamId64.c_str());
        else
            LOG_DIAG("[MapZones] %ls personal migration zone 0x%llX (%s)", sess->steamId64.c_str(),
                (unsigned long long)myMigrationZone, matched ? "matches a known zone" : "not in the zone list");
    }

    std::string arr = "[";
    bool first = true;
    for (const auto& z : zones) {
        if (!first) arr += ",";
        first = false;
        AppendZoneJson(arr, z, myFoodType, myCharacterId, myMigrationZone);
    }
    arr += "]";

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
        "\",\"ok\":true,\"data\":{\"yourSpecies\":\"" + json::JsonEscape(mySpecies) +
        "\",\"zones\":" + arr + "}}");
}


void CompanionTcpServer::PushMapZoneUpdate(const std::vector<MapZone>& changed)
{
    if (changed.empty()) return;

    std::vector<std::shared_ptr<CompanionSession>> targets;
    {
        std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
        for (const auto& kv : m_sessions)
            if (kv.second->authenticated) targets.push_back(kv.second);
    }
    if (targets.empty()) return;

    // Built per session rather than once and broadcast, because
    // activeForYou depends on the recipient's own species. Two players
    // looking at the same zone get different answers, so there is no
    // single correct payload to send everyone. The cost is bounded: this
    // only runs when a zone actually flips, and it carries the changed
    // zones, not all eighty-two.
    for (auto& sess : targets) {
        uint8_t myFoodType = 0xFF;
        int32_t myCharacterId = 0;
        uintptr_t myMigrationZone = 0;
        if (auto snap = ETUM::g_snapshots.get(sess->steamId64); snap.has_value()) {
            myFoodType      = snap->foodType;
            myCharacterId   = snap->characterId;
            myMigrationZone = snap->migrationZone;
        }

        std::string arr = "[";
        bool first = true;
        for (const auto& z : changed) {
            if (!first) arr += ",";
            first = false;
            AppendZoneJson(arr, z, myFoodType, myCharacterId, myMigrationZone);
        }
        arr += "]";

        // myFoodType is logged because 0xFF short-circuits activeForYou to
        // true for every zone. If pushed zones come back active regardless
        // of species while polled ones do not, this line separates "the
        // push path can't see the player's species" from "the scoping rule
        // is wrong" — two explanations that look identical on the map.
        LOG_DIAG("[MapZones] MAP_ZONE_UPDATE -> %ls: %zu zone(s), myFoodType=%u (%s)",
            sess->steamId64.c_str(), changed.size(), (unsigned)myFoodType,
            myFoodType == 0xFF ? "UNKNOWN — everything will read active" : "known");

        enqueueResponse(sess, "{\"push\":\"MAP_ZONE_UPDATE\",\"zones\":" + arr + "}");
    }
}


void CompanionTcpServer::handleGetMapHeatmap(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    const auto& cfg = g_companionCfg;

    // Both gates are here, server-side, and both refuse by not sending the
    // data rather than by sending it with a flag. A live view of where
    // players are is the kind of thing where a client-side restriction is
    // no restriction at all — the payload is the permission.
    if (!cfg.mapHeatmapEnabled) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
            "\",\"ok\":false,\"error\":\"HEATMAP_DISABLED\"}");
        return;
    }
    if (cfg.mapHeatmapAdminOnly && !sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
            "\",\"ok\":false,\"error\":\"HEATMAP_ADMIN_ONLY\"}");
        return;
    }

    const auto cells = ETUM::companion::g_heatmap.Build();
    const auto thresholds = ETUM::companion::g_heatmap.Thresholds();

    std::string arr = "[";
    for (size_t i = 0; i < cells.size(); ++i) {
        if (i) arr += ",";
        arr += "{\"x\":"      + std::to_string(cells[i].worldX) +
               ",\"y\":"      + std::to_string(cells[i].worldY) +
               ",\"players\":"+ std::to_string(cells[i].players) +
               ",\"tier\":"   + std::to_string(cells[i].tier) + "}";
    }
    arr += "]";

    // The thresholds go out with the data so the client's legend always
    // matches the server that produced the cells, rather than hardcoding a
    // ramp that silently disagrees once someone edits companion.ini.
    std::string th = "[";
    for (size_t i = 0; i < thresholds.size(); ++i) {
        if (i) th += ",";
        th += std::to_string(thresholds[i]);
    }
    th += "]";

    LOG_DIAG("[Heatmap] Request from %ls: %zu cell(s) at or above the floor.",
        sess->steamId64.c_str(), cells.size());

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
        "\",\"ok\":true,\"data\":{\"cellSize\":" + std::to_string(cfg.mapHeatmapCellSize) +
        ",\"thresholds\":" + th + ",\"cells\":" + arr + "}}");
}



// [Store and load] One operation: put the dino you are on into storage AND
// come back as a stored one. Works with storage full, because the load
// frees the slot the store then fills.
//
// Neither naive ordering works:
//   store then load — the store is refused with STORAGE_FULL before the
//                     load can free anything.
//   load then store — LoadStoredDino displaces whatever is active and marks
//                     it DEAD above the growth threshold, so the dino being
//                     saved would be killed on the way. It also clears
//                     s_active, so by the time the store ran it would
//                     capture the wrong dino.
//
// The tempstore state resolves both: the active dino moves out of the way
// first, occupying no slot and leaving nothing for the load to displace.
void CompanionTcpServer::handleStoreAndLoadDino(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const std::string& baseNameA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    if (baseNameA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());

    auto rec = ETUM::g_presence.findBySteamId(sess->steamId64);
    if (!rec.has_value() || !rec->controllerAddr) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PLAYER_OFFLINE\"}");
        return;
    }
    uintptr_t controllerAddr = rec->controllerAddr;
    uintptr_t pawnAddr = 0;
    mem::safeRead(controllerAddr + ETUM::g_cfg.offsets.ctrl_Pawn, pawnAddr);
    if (!pawnAddr) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NO_ACTIVE_DINO\"}");
        return;
    }

    // Read BOTH sides before changing anything on disk. A missing or
    // corrupt target must fail while the player still has their dino, not
    // after it has been moved out of the way.
    std::string liveJson = ETUM::dino_folders::ReadLiveDinoJson(sess->steamId64);
    if (liveJson.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NO_ACTIVE_DINO\"}");
        return;
    }

    std::string snapshotJson = ETUM::dino_folders::ReadStoredDinoSummaryJson(sess->steamId64, baseNameW);
    if (snapshotJson.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"DINO_NOT_FOUND\"}");
        return;
    }

    ETUM::dino_restore::DinoFullSnapshot snap;
    if (!ETUM::dino_restore::ParseJsonToSnapshot(snapshotJson, snap)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_CORRUPT\"}");
        return;
    }
    snap.steamId = std::string(sess->steamId64.begin(), sess->steamId64.end());
    if (snap.classPath.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_MISSING_CLASS\"}");
        return;
    }

    // ── 1. Move the current dino aside. No slot consumed, and s_active is
    //       cleared so the load below has nothing to displace or kill.
    if (!ETUM::dino_folders::MarkCurrentDinoTempStored(sess->steamId64, liveJson)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NO_ACTIVE_DINO\"}");
        return;
    }

    // ── 2. Apply the stored dino to the live pawn.
    std::string applyErr;
    if (!ETUM::dino_apply::RestoreDinoFromSnapshot(sess->steamId64, controllerAddr, pawnAddr, snap, applyErr)) {
        // Put it back. The player keeps the dino they were on and nothing
        // has been consumed — this is the whole reason tempstore is
        // reversible rather than a one-way move.
        ETUM::dino_folders::RollbackTempStore(sess->steamId64);
        LOG_WARN("[DinoApply] StoreAndLoad for %ls/%s failed to apply (%s) — rolled back.",
            sess->steamId64.c_str(), baseNameA.c_str(), applyErr.c_str());
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" +
            json::JsonEscape(applyErr) + "\"}");
        return;
    }

    // ── 3. Folder bookkeeping for the load, which frees its slot.
    if (!ETUM::dino_folders::LoadStoredDino(sess->steamId64, baseNameW)) {
        // The live apply already succeeded, so the player IS the loaded
        // dino now — rolling back would be a lie. Promote anyway so the
        // stored one is not lost; the player may be one over their cap
        // until they load something, which is the recoverable side of this
        // trade.
        ETUM::dino_folders::PromoteTempStore(sess->steamId64);
        LOG_WARN("[DinoApply] StoreAndLoad for %ls/%s: apply succeeded but folder bookkeeping "
            "failed. Temp store promoted; player may be one over their slot cap.",
            sess->steamId64.c_str(), baseNameA.c_str());
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"LOAD_BOOKKEEPING_FAILED\"}");
        return;
    }

    // ── 4. The slot is free — the stored dino now takes it.
    ETUM::dino_folders::PromoteTempStore(sess->steamId64);

    LOG_BASIC("[DinoApply] %ls stored their active dino and loaded %s in one operation.",
        sess->steamId64.c_str(), baseNameA.c_str());

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"loaded\":\"" +
        json::JsonEscape(baseNameA) + "\"}}");
}



// ── [Self-hosting] Skin screenshot images ───────────────────────────────────────────────────────
//
// Upload (admin): the client sends the image as base64 chunks (ADMIN_UPLOAD_SKIN_IMAGE_CHUNK: uploadId, index,
// total, data). Chunks must arrive in order; the final one completes the upload. The server decides what the file
// is from its magic bytes (png/jpg/gif/webp), names it after the SHA-256 of its content, stores it under
// skins\Screenshots\, and returns the reference "etum:<sha256>.<ext>" that a preset's screenshot field then holds.
// Re-uploading the same image gives the same reference and writes nothing twice.
//
// Download (any signed-in player): GET_SKIN_IMAGE {ref, offset} returns up to 36 KB per call plus the total size,
// until "done". The reference is validated down to [0-9a-f]{64}.<known ext> before it ever touches a path.
void CompanionTcpServer::handleAdminUploadSkinImageChunk(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const json::FlatObject& obj)
{
    auto fail = [&](const char* err) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + err + "\"}");
    };
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) { fail("NOT_ADMIN"); return; }

    std::string raw;
    if (!ETUM::companion::skinimg::Base64Decode(json::GetString(obj, "data"), raw)) { fail("BAD_REQUEST"); return; }

    std::string fileBytes;
    using R = ETUM::companion::skinimg::UploadAssembler::Result;
    const std::string steamA(sess->steamId64.begin(), sess->steamId64.end());
    const R r = ETUM::companion::skinimg::Assembler().Add(steamA, json::GetString(obj, "uploadId"),
        (int)json::GetNumber(obj, "index", -1.0), (int)json::GetNumber(obj, "total", 0.0), raw, fileBytes);
    switch (r) {
        case R::BadRequest:     fail("BAD_REQUEST"); return;
        case R::TooLarge:       fail("IMAGE_TOO_LARGE"); return;
        case R::OutOfOrder:     fail("UPLOAD_OUT_OF_ORDER"); return;
        case R::TooManyUploads: fail("TOO_MANY_UPLOADS"); return;
        case R::Ok:
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"received\":" +
                std::to_string((int)json::GetNumber(obj, "index", 0.0) + 1) + "}}");
            return;
        case R::Complete: break;
    }

    const std::string ext = ETUM::companion::skinimg::DetectImageExt(fileBytes);
    if (ext.empty()) { fail("BAD_IMAGE"); return; }          // not png/jpg/gif/webp, whatever the file was called
    const std::string hash = ETUM::companion::skinimg::Sha256Hex(fileBytes);
    const std::string ref = "etum:" + hash + "." + ext;

    const std::wstring dir = ETUM::companion::g_skinPresets.ScreenshotsDir();
    const std::wstring skinsDir = dir.substr(0, dir.find_last_of(L'\\'));
    CreateDirectoryW(skinsDir.c_str(), nullptr);   // skins\ itself (no-op when it exists)
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring path = dir + L"\\" + std::wstring(hash.begin(), hash.end()) + L"." + std::wstring(ext.begin(), ext.end());
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f) { fail("WRITE_FAILED"); return; }
        f.write(fileBytes.data(), (std::streamsize)fileBytes.size());
        f.flush();
        if (!f) { fail("WRITE_FAILED"); return; }
        LOG_BASIC("[Companion][SkinImages] %ls stored a %zu-byte %hs screenshot (%hs).",
            sess->steamId64.c_str(), fileBytes.size(), ext.c_str(), ref.c_str());
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"ref\":\"" +
        json::JsonEscape(ref) + "\",\"bytes\":" + std::to_string(fileBytes.size()) + "}}");
}

void CompanionTcpServer::handleGetSkinImage(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const json::FlatObject& obj)
{
    auto fail = [&](const char* err) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + err + "\"}");
    };
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    std::string hash, ext;
    if (!ETUM::companion::skinimg::ParseRef(json::GetString(obj, "ref"), hash, ext)) { fail("BAD_REQUEST"); return; }
    const double offD = json::GetNumber(obj, "offset", 0.0);
    if (offD < 0.0 || offD > (double)ETUM::companion::skinimg::kMaxImageBytes) { fail("BAD_REQUEST"); return; }
    const size_t offset = (size_t)offD;

    const std::wstring path = ETUM::companion::g_skinPresets.ScreenshotsDir() + L"\\" +
        std::wstring(hash.begin(), hash.end()) + L"." + std::wstring(ext.begin(), ext.end());
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) { fail("IMAGE_NOT_FOUND"); return; }
    const size_t size = (size_t)f.tellg();
    if (size == 0 || size > ETUM::companion::skinimg::kMaxImageBytes || offset >= size) { fail("BAD_REQUEST"); return; }

    const size_t n = std::min(ETUM::companion::skinimg::kMaxChunkRawBytes, size - offset);
    std::string chunk(n, '\0');
    f.seekg((std::streamoff)offset);
    f.read(&chunk[0], (std::streamsize)n);
    if ((size_t)f.gcount() != n) { fail("IMAGE_NOT_FOUND"); return; }

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"ext\":\"" + ext +
        "\",\"size\":" + std::to_string(size) + ",\"offset\":" + std::to_string(offset) +
        ",\"done\":" + ((offset + n >= size) ? "true" : "false") +
        ",\"data\":\"" + ETUM::companion::skinimg::Base64Encode(chunk) + "\"}}");
}

// ── Shop Editor (admin skin-preset CRUD) ────────────────────────────────
//
// SkinPresetRegistry::AdminCreate/AdminUpdate/AdminDelete already do the
// work. These three commands are just the way to call them — the registry
// already owns file naming,
// sanitisation and disk writes, so re-implementing any of it here would just
// be a second place for it to be wrong.

void CompanionTcpServer::handleAdminCreateSkinPreset(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    const std::string fileName = json::GetString(obj, "fileName");
    if (fileName.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }

    ETUM::companion::SkinPresetRecord rec;
    rec.name   = json::GetString(obj, "name");
    rec.price  = (int64_t)json::GetNumber(obj, "price", 0.0);
    rec.status = json::GetString(obj, "status");

    // Optional image URL; "" = none. Rejected, not silently dropped, when unusable.
    if (json::Has(obj, "screenshot") && !ETUM::companion::NormalizeScreenshotUrl(json::GetString(obj, "screenshot"), rec.screenshotUrl)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_SCREENSHOT_URL\"}");
        return;
    }

    // "example" is reserved for the seeded template — it is what filters a
    // preset out of the player-facing shop AND out of the protection check.
    // Letting an admin type it in would silently create a preset nobody can
    // buy and that protects nothing.
    if (rec.status == "example") {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"STATUS_RESERVED\"}");
        return;
    }

    if (json::Has(obj, "colorsJson")) {
        ETUM::companion::SkinColors colors;
        if (!ETUM::companion::ParseSkinColorsJson(json::GetString(obj, "colorsJson"), colors)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
            return;
        }
        rec.colors = colors;
    }

    // Optional. Carried as a JSON string field (this protocol's lines are flat), same as
    // colorsJson. Admin-authored presets are not held to the player colour limit.
    if (json::Has(obj, "animationJson") && !json::GetString(obj, "animationJson").empty()) {
        std::string animErr;
        if (!ETUM::companion::ParseSkinAnimationJson(json::GetString(obj, "animationJson"),
                ETUM::companion::kAdminMaxColors, rec.animation, animErr)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + animErr + "\"}");
            return;
        }
    }

    if (!ETUM::companion::g_skinPresets.AdminCreate(fileName, rec)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CREATE_FAILED\"}");
        return;
    }

    LOG_BASIC("[Companion][ShopEditor] %ls created skin preset '%hs' (%hs).",
        sess->steamId64.c_str(), rec.name.c_str(), fileName.c_str());
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true}");
    PushSkinCatalogChanged("preset_created");
}

void CompanionTcpServer::handleAdminUpdateSkinPreset(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    const std::string fileName = json::GetString(obj, "fileName");
    auto existing = ETUM::companion::g_skinPresets.FindByFileName(fileName);
    if (!existing.has_value()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PRESET_NOT_FOUND\"}");
        return;
    }

    // Start from what is on disk and overlay only what was sent. A partial
    // edit that omits colorsJson must not reset the palette to black — the
    // same trap called out for affiliates, and the one that made every
    // unconfigured record protect the colour black.
    ETUM::companion::SkinPresetRecord rec = *existing;
    if (json::Has(obj, "name"))   rec.name   = json::GetString(obj, "name");
    if (json::Has(obj, "price"))  rec.price  = (int64_t)json::GetNumber(obj, "price", (double)rec.price);
    // Only touched when sent (same rule as colorsJson); "" removes it.
    if (json::Has(obj, "screenshot")) {
        std::string shot;
        if (!ETUM::companion::NormalizeScreenshotUrl(json::GetString(obj, "screenshot"), shot)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_SCREENSHOT_URL\"}");
            return;
        }
        rec.screenshotUrl = shot;
    }
    if (json::Has(obj, "status")) {
        const std::string status = json::GetString(obj, "status");
        if (status == "example") {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"STATUS_RESERVED\"}");
            return;
        }
        rec.status = status;
    }
    if (json::Has(obj, "colorsJson")) {
        ETUM::companion::SkinColors colors;
        if (!ETUM::companion::ParseSkinColorsJson(json::GetString(obj, "colorsJson"), colors)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
            return;
        }
        rec.colors = colors;
    }

    // Only touched when sent, same rule as colorsJson above - a partial edit that omits it
    // must not wipe the animation. Sending "" removes it.
    if (json::Has(obj, "animationJson")) {
        const std::string animText = json::GetString(obj, "animationJson");
        if (animText.empty()) {
            rec.animation = ETUM::companion::SkinAnimation{};
        } else {
            std::string animErr;
            if (!ETUM::companion::ParseSkinAnimationJson(animText, ETUM::companion::kAdminMaxColors, rec.animation, animErr)) {
                enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + animErr + "\"}");
                return;
            }
        }
    }

    if (!ETUM::companion::g_skinPresets.AdminUpdate(fileName, rec)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"UPDATE_FAILED\"}");
        return;
    }

    LOG_BASIC("[Companion][ShopEditor] %ls updated skin preset '%hs'.",
        sess->steamId64.c_str(), fileName.c_str());
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true}");
    PushSkinCatalogChanged("preset_updated");
}

void CompanionTcpServer::handleAdminDeleteSkinPreset(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    const std::string fileName = json::GetString(obj, "fileName");

    // This used to call AdminDelete, which unlinked the .ini.
    // Ownership is recorded as a FILE NAME in ownedPresetFileNames, so with
    // the file gone the entry resolved to nothing and the preset vanished
    // for players who had bought it — the exact opposite of the "they keep
    // it" this handler claimed.
    //
    // Retiring moves it to legacy\ instead: out of the shop, still on disk,
    // still resolvable for its owners.
    const bool restore = json::GetBool(obj, "restore", false);
    const bool ok = restore
        ? ETUM::companion::g_skinPresets.AdminRestore(fileName)
        : ETUM::companion::g_skinPresets.AdminRetire(fileName);

    if (!ok) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PRESET_NOT_FOUND\"}");
        return;
    }

    LOG_BASIC("[Companion][ShopEditor] %ls %hs skin preset '%hs'.",
        sess->steamId64.c_str(), restore ? "restored" : "retired", fileName.c_str());
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true}");

    // Retiring is the case the queue item was actually about: the
    // registry reloads, but every already-open Point Shop and Shop Editor
    // kept showing the old catalog until its client reconnected.
    PushSkinCatalogChanged(restore ? "preset_restored" : "preset_retired");
}


// ── Admin Overrides — free grants ────────────────
//
// These skip SpendPoints entirely rather than charging zero. That is the
// point of a grant: the player is being GIVEN the thing, not sold it at a
// waived price. PlayerSkinsCache's own comments already say the caller owns
// the charging decision (AddOwnedPreset / UnlockCustomSkins / BuyExtraSlot
// each document that the handler charges BEFORE calling), so not charging
// is a supported use of them, not a bypass of one.
//
// Every grant is logged with both steam IDs. A free grant is exactly the
// kind of thing that needs to be attributable afterwards.
//
// Factored out of handleAdminGrant so
// handleAdminMassGrantCommit can call the exact same logic per target
// rather than re-implementing it — a bulk operation diverging from the
// single-target one over time was the real risk here, not the extra
// function. Session/JSON-response concerns stay in the two callers; this
// is pure "does the grant, tells you if it worked." A CompanionTcpServer
// member rather than a free function specifically because it calls
// PushMySkinsChanged, a member function that only resolves unqualified
// from inside the class — a free function here failed to compile
// (C3861) for exactly that reason on the first pass.
//
// Feature-gated here rather than in dispatchLine's
// command table — ADMIN_GRANT's target feature depends on the runtime
// `what` value, not the command name, which is exactly why it was left
// out of that table. Both callers (single and mass) get this for free.
bool CompanionTcpServer::ApplyAdminGrant(const std::wstring& adminSteamId64, const std::wstring& target,
    const std::string& what, bool revoke, const std::string& presetId, std::string& outError)
{
    const char* verb = revoke ? "revoked" : "granted";

    if (what == "storageSlot") {
        if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::DinoStorage)) {
            outError = "FEATURE_DISABLED"; return false;
        }
        // DinoStorageSlotsCache::ApplyDelta already does both directions,
        // and returns the new count.
        //
        // Refusing to go below zero here rather than in the cache: the
        // purchased count is ADDED to companion.ini's configured base, so a
        // negative would quietly eat into slots the player never bought and
        // was always entitled to.
        const int current = ETUM::dino_folders::g_dinoStorageSlots.GetOrLoad(target);
        if (revoke && current <= 0) { outError = "NOTHING_TO_REVOKE"; return false; }

        const int now = ETUM::dino_folders::g_dinoStorageSlots.ApplyDelta(target, revoke ? -1 : 1);
        LOG_BASIC("[Companion][AdminOverrides] %ls %hs a dino storage slot %hs %ls (now %d purchased).",
            adminSteamId64.c_str(), verb, revoke ? "from" : "to", target.c_str(), now);
    }
    else if (what == "preset") {
        if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::Skins)) {
            outError = "FEATURE_DISABLED"; return false;
        }
        // Resolved through FindByFileName, which searches legacy too — an
        // admin granting a retired preset is a reasonable thing to want
        // (that is half of why retiring keeps the file), and the shop's
        // own no-buying-retired rule is about PURCHASE, not about what an
        // admin may hand out.
        // Only checked when granting. Revoking a preset whose file has
        // since been deleted must still work — otherwise an admin could be
        // stuck unable to take back something that no longer exists.
        if (!revoke && !ETUM::companion::g_skinPresets.FindByFileName(presetId).has_value()) {
            outError = "PRESET_NOT_FOUND"; return false;
        }

        if (revoke) {
            if (!ETUM::companion::g_playerSkins.RemoveOwnedPreset(target, presetId)) {
                outError = "NOTHING_TO_REVOKE"; return false;
            }
        } else {
            ETUM::companion::g_playerSkins.AddOwnedPreset(target, presetId);
        }

        LOG_BASIC("[Companion][AdminOverrides] %ls %hs preset '%hs' %hs %ls.",
            adminSteamId64.c_str(), verb, presetId.c_str(), revoke ? "from" : "to", target.c_str());
        // Their open app had no idea this happened — a grant or
        // revoke only appeared after they restarted.
        PushMySkinsChanged(target, revoke ? "preset_revoked" : "preset_granted");
    }
    else if (what == "customUnlock") {
        if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::Skins)) {
            outError = "FEATURE_DISABLED"; return false;
        }
        if (revoke) ETUM::companion::g_playerSkins.LockCustomSkins(target);
        else        ETUM::companion::g_playerSkins.UnlockCustomSkins(target);

        LOG_BASIC("[Companion][AdminOverrides] %ls %hs the custom-skin unlock %hs %ls%hs",
            adminSteamId64.c_str(), verb, revoke ? "from" : "to", target.c_str(),
            revoke ? " (their saved skins are kept, just unreachable)." : ".");
        PushMySkinsChanged(target, revoke ? "custom_unlock_revoked" : "custom_unlock_granted");
    }
    else if (what == "customSlot") {
        if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::Skins)) {
            outError = "FEATURE_DISABLED"; return false;
        }
        if (revoke) {
            if (!ETUM::companion::g_playerSkins.RemoveExtraSlot(target)) {
                outError = "NOTHING_TO_REVOKE"; return false;
            }
        } else {
            ETUM::companion::g_playerSkins.BuyExtraSlot(target);
        }

        LOG_BASIC("[Companion][AdminOverrides] %ls %hs an extra custom-skin slot %hs %ls.",
            adminSteamId64.c_str(), verb, revoke ? "from" : "to", target.c_str());
    }
    else {
        outError = "BAD_GRANT";
        return false;
    }

    return true;
}

void CompanionTcpServer::handleAdminGrant(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // Re-verified fresh, never the cached flag — same reasoning as
    // handleAdminAdjustPoints.
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    const std::wstring target = NarrowSteamToWide(json::GetString(obj, "targetSteamId"));
    if (!mem::isValidSteamId(target)) {
        g_companionValidation.ValidateShape(sess->steamId64, sess->peerIp, "ADMIN_GRANT.targetSteamId", false);
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_TARGET\"}");
        return;
    }

    // One handler for both directions. Grant and revoke share every line
    // except the cache call — auth, target validation, the logging shape —
    // and splitting them would mean two places to keep those in step.
    const bool revoke = json::GetBool(obj, "revoke", false);
    const std::string what = json::GetString(obj, "grant");
    const std::string presetId = json::GetString(obj, "presetId");

    std::string err;
    if (!ApplyAdminGrant(sess->steamId64, target, what, revoke, presetId, err)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + err + "\"}");
        return;
    }

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true}");
}

// ── Mass grant / revoke ─────────────────────────────
//
// Two-step by design: PREVIEW resolves the selector into an exact list of
// steamIds and returns it WITHOUT touching anything; COMMIT then takes
// that exact list back rather than the selector again. That is what makes
// a wrong selection recoverable — if COMMIT re-resolved "online" fresh, an
// admin could preview 12 people, someone else connects in the meantime,
// and the commit silently touches 13. The preview the admin actually
// looked at is the operation that runs, nothing resolved a second time.
void CompanionTcpServer::handleAdminMassGrantPreview(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    const std::string selector = json::GetString(obj, "selector"); // "all" | "online" | "filtered"

    // { steamId, displayName } pairs — displayName is best-effort (empty
    // for "filtered", since a pasted steamId carries no name) so the panel
    // can show something more useful than a bare id list where it has it.
    struct Row { std::wstring steamId; std::string displayName; };
    std::vector<Row> rows;

    if (selector == "all") {
        for (const auto& p : ETUM::g_playerStore.ListAllKnownPlayers())
            rows.push_back({ p.steamId64, p.displayName });
    }
    else if (selector == "online") {
        for (const auto& id : ETUM::g_presence.allSteamIds())
            rows.push_back({ id, std::string() });
    }
    else if (selector == "filtered") {
        // The admin's own explicit list (: "the panel
        // offers the selector rather than the design picking one") —
        // still validated one by one, same as any other target steamId,
        // so a malformed paste doesn't silently become a no-op filter
        // that matches everyone.
        for (const auto& v : json::GetStringArray(obj, "steamIdsJson")) {
            std::wstring id = NarrowSteamToWide(v);
            if (mem::isValidSteamId(id)) rows.push_back({ id, std::string() });
        }
    }
    else {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_SELECTOR\"}");
        return;
    }

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"count\":" +
        std::to_string(rows.size()) + ",\"players\":[";
    bool first = true;
    for (const auto& r : rows) {
        if (!first) resp += ",";
        first = false;
        // Inline narrow-from-wide, same idiom used throughout this file
        // (e.g. handleGetMySkins' own snap.steamId) — steamIds are always
        // plain ASCII digits, so the simple range-constructor is safe.
        std::string idNarrow(r.steamId.begin(), r.steamId.end());
        resp += "{\"steamId\":\"" + idNarrow + "\",\"displayName\":\"" +
            json::JsonEscape(r.displayName) + "\"}";
    }
    resp += "]}}";
    enqueueResponse(sess, resp);

    LOG_BASIC("[Companion][MassGrant] %ls previewed selector='%hs' -> %zu player(s).",
        sess->steamId64.c_str(), selector.c_str(), rows.size());
}

void CompanionTcpServer::handleAdminMassGrantCommit(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    const auto ids = json::GetStringArray(obj, "steamIdsJson");
    if (ids.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NO_TARGETS\"}");
        return;
    }

    // "points" is its own branch — AdminAdjustPoints, not ApplyAdminGrant,
    // same split handleAdminAdjustPoints/handleAdminGrant already have as
    // separate commands for a single target. A mass operation reusing two
    // functions here is the same reuse principle as this whole feature,
    // just two functions instead of one.
    const std::string what = json::GetString(obj, "what"); // "points" | "storageSlot" | "preset" | "customUnlock" | "customSlot"
    const bool revoke = json::GetBool(obj, "revoke", false); // ignored for "points" — sign is in delta
    const std::string presetId = json::GetString(obj, "presetId");
    const int64_t delta = (int64_t)json::GetNumber(obj, "delta", 0);
    const std::string reason = json::GetString(obj, "reason", "mass grant");

    if (what == "points" && !ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::Points)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"FEATURE_DISABLED\"}");
        return;
    }

    size_t succeeded = 0;
    std::vector<std::string> failedIds;
    for (const auto& v : ids) {
        std::wstring target = NarrowSteamToWide(v);
        if (!mem::isValidSteamId(target)) { failedIds.push_back(v); continue; }

        if (what == "points") {
            // AdminAdjustPoints has no failure return — it always applies
            // and clamps (see its own doc comment) — so this branch always
            // counts as succeeded, matching the single-target
            // ADMIN_ADJUST_POINTS command's own contract.
            AdminAdjustPoints(sess->steamId64, target, delta, reason);
            ++succeeded;
        } else {
            std::string err;
            if (ApplyAdminGrant(sess->steamId64, target, what, revoke, presetId, err)) {
                ++succeeded;
            } else {
                failedIds.push_back(v);
            }
        }
    }

    LOG_BASIC("[Companion][MassGrant] %ls committed what='%hs' revoke=%d across %zu target(s) — %zu succeeded, %zu failed.",
        sess->steamId64.c_str(), what.c_str(), (int)revoke, ids.size(), succeeded, failedIds.size());

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"succeeded\":" + std::to_string(succeeded) + ",\"failed\":" + std::to_string(failedIds.size()) + ",\"failedIds\":[";
    bool first = true;
    for (const auto& id : failedIds) {
        if (!first) resp += ",";
        first = false;
        resp += "\"" + json::JsonEscape(id) + "\"";
    }
    resp += "]}}";
    enqueueResponse(sess, resp);
}



// ── Dino Creation ────────────────────────────────
//
// Builds on the EXISTING restore/apply pipeline rather than a new spawn
// mechanism: the admin composes a DinoFullSnapshot — the same shape restore
// already round-trips — and picks where it goes.
//
//   apply  — straight through RestoreDinoFromSnapshot, identical to any
//            restore, just admin-authored instead of captured.
//   assign — written into stored\ as an ADMIN GIFT: it does not count
//            against the player's slot cap, and they load it like any other
//            stored dino. Loading consumes it, same as anything else, which
//            is why LOAD_STORED_DINO needs no knowledge of the tag.
void CompanionTcpServer::handleAdminCreateDino(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    const std::wstring target = NarrowSteamToWide(json::GetString(obj, "targetSteamId"));
    if (!mem::isValidSteamId(target)) {
        g_companionValidation.ValidateShape(sess->steamId64, sess->peerIp, "ADMIN_CREATE_DINO.targetSteamId", false);
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_TARGET\"}");
        return;
    }

    const std::string snapshotJson = json::GetString(obj, "snapshotJson");
    ETUM::dino_restore::DinoFullSnapshot snap;
    if (snapshotJson.empty() || !ETUM::dino_restore::ParseJsonToSnapshot(snapshotJson, snap)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_CORRUPT\"}");
        return;
    }

    // The snapshot is authored, so its steamId field is whatever the admin's
    // editor happened to put there. Overwrite it: the recipient is decided
    // by targetSteamId, not by a field in a payload the admin controls.
    snap.steamId = std::string(target.begin(), target.end());

    if (snap.classPath.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_MISSING_CLASS\"}");
        return;
    }

    const std::string destination = json::GetString(obj, "destination", "assign");

    if (destination == "apply") {
        auto rec = ETUM::g_presence.findBySteamId(target);
        if (!rec.has_value() || !rec->controllerAddr) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PLAYER_OFFLINE\"}");
            return;
        }
        uintptr_t pawnAddr = 0;
        mem::safeRead(rec->controllerAddr + ETUM::g_cfg.offsets.ctrl_Pawn, pawnAddr);

        std::string applyErr;
        if (!ETUM::dino_apply::RestoreDinoFromSnapshot(target, rec->controllerAddr, pawnAddr, snap, applyErr)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" +
                json::JsonEscape(applyErr) + "\"}");
            return;
        }

        LOG_BASIC("[Companion][DinoCreation] %ls applied an authored %hs directly to %ls.",
            sess->steamId64.c_str(), snap.classPath.c_str(), target.c_str());
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"applied\":true}}");
        return;
    }

    if (destination != "assign") {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_DESTINATION\"}");
        return;
    }

    // The "assign" destination writes into the
    // player's stored-dino folder (CreateStoredDinoFromSnapshot below) —
    // that's DinoStorage functionality, not just DinoRestore, even though
    // this whole command is gated on DinoRestore in kCommandFeatures.
    // "apply" above doesn't touch storage at all and correctly isn't
    // gated by this. Found by the project owner after the client's first pass
    // only hid this panel by DinoRestore as a whole, missing that this
    // one specific button/destination needs DinoStorage too.
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::DinoStorage)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"FEATURE_DISABLED\"}");
        return;
    }

    // Assign. Deliberately NO slot-cap check: a gift that a full player
    // can't receive would defeat the point of it not counting against the
    // cap in the first place.
    // The snapshot's own capturedAtMs, not a fresh clock read: it is what
    // the stored list sorts and displays by, so an authored dino should be
    // dated by what the admin composed rather than by when the request
    // happened to land. Falls back to now only if the payload omitted it.
    const uint64_t stampMs = snap.capturedAtMs != 0
        ? snap.capturedAtMs
        : (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch()).count();

    const std::wstring baseName = ETUM::dino_folders::CreateStoredDinoFromSnapshot(
        target, snapshotJson, snap.classPath, stampMs);
    if (baseName.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CREATE_FAILED\"}");
        return;
    }

    if (!ETUM::dino_folders::MarkStoredDinoAsAdminGift(target, baseName)) {
        // The dino exists but is untagged, so it WOULD count against their
        // cap. Say so rather than reporting a clean success — an admin can
        // delete it, but only if they know.
        LOG_WARN("[Companion][DinoCreation] Created %ls for %ls but failed to tag it as a gift — it "
            "will count against their storage cap.", baseName.c_str(), target.c_str());
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"TAG_FAILED\"}");
        return;
    }

    std::string baseNameA(baseName.begin(), baseName.end());
    LOG_BASIC("[Companion][DinoCreation] %ls assigned an authored %hs to %ls as '%hs' (admin gift, "
        "does not use a storage slot).",
        sess->steamId64.c_str(), snap.classPath.c_str(), target.c_str(), baseNameA.c_str());

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"baseName\":\"" +
        json::JsonEscape(baseNameA) + "\"}}");
}

void CompanionTcpServer::handleGetMyCreatorStats(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // Direct disk reads, NOT through CreatorWatchTimeCache/PointTotalsCache's
    // in-memory maps — those only expose single-(player,creator)/single-
    // source GetOrLoad, not a bulk "everything for this player" accessor,
    // and adding one just for this read-occasionally command isn't worth
    // the extra API surface. The trade-off: if this player is ACTIVELY
    // watching a creator right now, this can lag the true in-memory total
    // by however long the async write queue takes to flush (normally
    // near-instant) — acceptable for a stats display, same staleness
    // tolerance this whole project already applies everywhere else (see
    // AdminRegistry's own reload-interval note, for one).
    auto watch = ETUM::g_playerStore.PeekAllCreatorWatchTimes(sess->steamId64);
    auto totals = ETUM::g_playerStore.PeekAllPointTotals(sess->steamId64);

    // Needed to compute skinUnlocked below — a linear scan here, same
    // pattern the CRUD handlers already use (no by-fileName index exists
    // on AffiliateRegistry, and the roster is small).
    auto affiliates = g_companionAffiliates.ListAll();

    // skinUnlocked used to be watch-time-only, which
    // meant a player who already owns the resolved preset some OTHER way
    // (bought it in the Point Shop before it was ever tied to a creator,
    // or got it via an admin grant) still saw "Locked" on the Content
    // Creator Skins page forever, regardless of actual ownership — the
    // page was answering "did you earn this via THIS creator specifically"
    // rather than "can you actually apply this skin". Now it's OR'd with
    // real Point Shop ownership of whatever preset a.skin resolves to.
    auto ownedPresets = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64).ownedPresetFileNames;
    auto eqNoCase = [](const std::string& x, const std::string& y) {
        if (x.size() != y.size()) return false;
        for (size_t i = 0; i < x.size(); ++i)
            if (std::tolower((unsigned char)x[i]) != std::tolower((unsigned char)y[i])) return false;
        return true;
    };
    auto ownsResolvedSkin = [&](const ETUM::companion::AffiliateRecord& a) {
        if (a.skin.empty()) return false;
        for (const auto& owned : ownedPresets) {
            if (eqNoCase(owned, a.skin)) return true;
            auto p = ETUM::companion::g_skinPresets.FindByFileName(owned);
            if (p.has_value() && eqNoCase(p->name, a.skin)) return true;
        }
        return false;
    };

    // Union of every creatorId with a watch-time entry, a points-total
    // entry, OR outright ownership of the resolved skin — not assumed to
    // always be in lockstep (e.g. a heartbeat could accrue raw watch-time
    // with milestoneSec misconfigured to 0, tracking time but never
    // granting/recording a point total for that creator; a player can also
    // own the resolved preset having never watched this creator at all —
    // see the ownership-fallback comment above).
    std::vector<std::string> creatorIds;
    for (auto& kv : watch) creatorIds.push_back(kv.first);
    for (auto& kv : totals) {
        const std::string prefix = "watchtime:";
        if (kv.first.size() > prefix.size() && kv.first.compare(0, prefix.size(), prefix) == 0) {
            std::string cid = kv.first.substr(prefix.size());
            if (watch.find(cid) == watch.end()) creatorIds.push_back(cid);
        }
    }
    for (const auto& a : affiliates) {
        if (a.status == "example") continue;
        if (!ownsResolvedSkin(a)) continue;
        const std::string& cid = a.fileName; // watch/totals are keyed by whichever
        // string WATCH_HEARTBEAT sent — checking both fileName and name
        // against what's already in the list avoids adding a duplicate
        // entry under the "other" identifier for a creator already present.
        bool already = false;
        for (const auto& existing : creatorIds)
            if (existing == a.fileName || existing == a.name) { already = true; break; }
        if (!already) creatorIds.push_back(cid);
    }


    std::string arr = "[";
    bool first = true;
    for (const auto& cid : creatorIds) {
        double watchHours = 0.0;
        auto wit = watch.find(cid);
        if (wit != watch.end()) watchHours = (double)wit->second.first / 3600.0;

        int64_t pointsEarned = 0;
        auto tit = totals.find("watchtime:" + cid);
        if (tit != totals.end()) pointsEarned = tit->second;

        // The unlock CHECK, computed server-side (single source
        // of truth for a value that shouldn't be left to client-side
        // comparison) — still doesn't GRANT anything (no Point Shop
        // consumer exists yet), purely informational so far.
        // Matches either identifier — creatorId is now typically the
        // creator's Name (Content_Creator_Name), not FileName, per a
        // since-made decision (see ContentCreatorViewerViewModel's own
        // WATCH_HEARTBEAT call site), but this stays tolerant of both so
        // it keeps working for any already-persisted FileName-keyed data
        // from before that change — same dual-match convention
        // handleWatchHeartbeat's own creatorKnown check already uses.
        bool skinUnlocked = false;
        for (const auto& a : affiliates) {
            if (a.fileName == cid || a.name == cid) {
                skinUnlocked = (a.skinUnlockWatchHours > 0.0 && !a.skin.empty() &&
                    watchHours >= a.skinUnlockWatchHours) || ownsResolvedSkin(a);
                break;
            }
        }

        if (!first) arr += ",";
        first = false;
        arr += "{\"creatorId\":\"" + json::JsonEscape(cid) + "\","
            "\"watchHours\":" + std::to_string(watchHours) + ","
            "\"pointsEarned\":" + std::to_string(pointsEarned) + ","
            "\"skinUnlocked\":" + (skinUnlocked ? "true" : "false") + "}";
    }
    arr += "]";

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"creators\":" + arr + "}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminListAffiliates(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    auto all = g_companionAffiliates.ListAll();
    std::string arr = "[";
    bool first = true;
    for (const auto& a : all) {
        // Unlike handleListAffiliates, the "example" seeded template row is
        // deliberately INCLUDED here — an admin editing the roster needs to
        // be able to see/edit/delete it too (see mod_companion_affiliates.h),
        // rather than have it silently invisible.
        if (!first) arr += ",";
        first = false;

        // Full admin/economy fields included — the whole point of this
        // command over the player-facing LIST_AFFILIATES.
        arr += "{\"fileName\":\"" + json::JsonEscape(a.fileName) + "\","
            "\"name\":\"" + json::JsonEscape(a.name) + "\","
            "\"link\":\"" + json::JsonEscape(a.link) + "\","
            "\"platform\":\"" + json::JsonEscape(a.platform) + "\","
            "\"contentType\":\"" + json::JsonEscape(a.contentType) + "\","
            "\"skin\":\"" + json::JsonEscape(a.skin) + "\",";
        // same "colors only when there's a skin
        // name to attach them to" convention handleListAffiliates already
        // uses, so the admin edit form can populate its color pickers from
        // an existing record instead of always starting from black.
        if (!a.skin.empty()) {
            arr += "\"colors\":" + BuildSkinColorsJson(a.skinColors) + ",";
            // the creator's own animation, for the admin editor ({} = a still skin)
            arr += "\"animation\":" + ETUM::companion::BuildSkinAnimationJson(a.skinAnimation) + ",";
        }
        if (!a.skinScreenshot.empty()) arr += "\"screenshot\":\"" + json::JsonEscape(a.skinScreenshot) + "\",";
        arr += "\"steamId\":\"" + json::JsonEscape(a.steamId64) + "\","
            "\"status\":\"" + json::JsonEscape(a.status) + "\","
            "\"pointsPerHour\":" + std::to_string(a.pointsPerHour) + ","
            "\"pointsMultiplier\":" + std::to_string(a.pointsMultiplier) + ","
            "\"skinUnlockWatchHours\":" + std::to_string(a.skinUnlockWatchHours) + "}";
    }
    arr += "]";

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"affiliates\":" + arr + "}}";
    enqueueResponse(sess, resp);
}

// ── ───────────────

void CompanionTcpServer::handleAdminListDataGroups(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    std::string arr = "[";
    bool first = true;
    for (const auto& g : ETUM::transfer::Groups()) {
        ETUM::transfer::Counts c;
        if (g.count) g.count(c);
        if (!first) arr += ",";
        first = false;
        arr += "{\"id\":\"" + json::JsonEscape(g.id) + "\","
               "\"label\":\"" + json::JsonEscape(g.label) + "\","
               "\"description\":\"" + json::JsonEscape(g.description) + "\","
               "\"fileCount\":" + std::to_string((long long)c.file) + ","
               "\"mysqlCount\":" + std::to_string((long long)c.mysql) + "}";
    }
    arr += "]";
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"groups\":" + arr + "}}");
}

void CompanionTcpServer::handleAdminTransferDataGroup(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    const ETUM::transfer::DataGroup* g = ETUM::transfer::FindGroup(json::GetString(obj, "group"));
    ETUM::transfer::Direction dir;
    if (!g || !ETUM::transfer::ParseDirection(json::GetString(obj, "direction"), dir)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }

    ETUM::transfer::TransferResult r = ETUM::transfer::RunTransfer(*g, dir, WideToUtf8(sess->steamId64));
    if (r.outcome.fatal) {
        // The message rides inside "data": the companion app's response parser only surfaces "error" and "data".
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"TRANSFER_FAILED\","
            "\"data\":{\"message\":\"" + json::JsonEscape(r.outcome.error) + "\"}}");
        return;
    }
    const auto& o = r.outcome;
    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"moved\":" + std::to_string(o.moved) + ","
        "\"merged\":" + std::to_string(o.merged) + ","
        "\"identical\":" + std::to_string(o.identical) + ","
        "\"skipped\":" + std::to_string(o.skipped) + ","
        "\"failed\":" + std::to_string(o.failed) + ","
        "\"deletePending\":" + (r.deletePending ? "true" : "false") + ","
        "\"deletableCount\":" + std::to_string(o.transferredKeys.size()) + ","
        // Exactly one skipped/failed item gets no report file (mod_data_transfer.h: report only when
        // there is MORE than one), so its one-line description rides here instead of being lost.
        "\"singleDetail\":\"" + json::JsonEscape(
            (o.skipped + o.failed == 1 && !o.detail.empty()) ? o.detail.front() : std::string()) + "\","
        "\"reportPath\":\"" + json::JsonEscape(r.reportPath) + "\"}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminConfirmDeleteSource(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    size_t deleted = 0, pending = 0;
    bool had = ETUM::transfer::ConfirmDeleteSource(json::GetString(obj, "group"),
        json::GetBool(obj, "confirm", false), deleted, pending);
    if (!had) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOTHING_PENDING\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"deleted\":" + std::to_string(deleted) + ",\"pending\":" + std::to_string(pending) + "}}");
}


void CompanionTcpServer::handleAdminCreateAffiliate(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    AffiliateRecord rec;
    std::string fileName    = json::GetString(obj, "fileName");
    rec.name                = json::GetString(obj, "name");
    rec.link                = json::GetString(obj, "link");
    rec.platform             = json::GetString(obj, "platform");
    rec.contentType           = json::GetString(obj, "contentType");
    rec.skin                  = json::GetString(obj, "skin");
    rec.steamId64             = json::GetString(obj, "steamId");
    rec.status                = json::GetString(obj, "status", "affiliate");
    rec.pointsPerHour         = json::GetNumber(obj, "pointsPerHour", 0.0);
    rec.pointsMultiplier      = json::GetNumber(obj, "pointsMultiplier", 1.0);
    rec.skinUnlockWatchHours  = json::GetNumber(obj, "skinUnlockWatchHours", 0.0);

    // same "nested JSON smuggled through one flat
    // string field" convention every other skin-colors payload in this
    // project already uses (see SAVE_CUSTOM_SKIN's own colorsJson field).
    // Malformed/absent JSON just leaves rec.skinColors at its default
    // (black) rather than failing the whole create — colors are optional,
    // a blank skin name already means "nothing to preview" regardless.
    if (json::Has(obj, "colorsJson")) {
        ETUM::companion::SkinColors colors;
        if (ETUM::companion::ParseSkinColorsJson(json::GetString(obj, "colorsJson"), colors))
            rec.skinColors = colors;
    }
    // Optional; "" / absent = none.
    if (json::Has(obj, "skinScreenshot")) {
        std::string shot;
        if (!ETUM::companion::NormalizeScreenshotUrl(json::GetString(obj, "skinScreenshot"), shot)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_SCREENSHOT_URL\"}");
            return;
        }
        rec.skinScreenshot = shot;
    }
    // Optional per-field animation for this creator's skin (admin-authored: no player colour
    // limit, only the safety bound). Same string-in-a-flat-field convention as colorsJson.
    if (json::Has(obj, "animationJson") && !json::GetString(obj, "animationJson").empty()) {
        std::string animErr;
        if (!ETUM::companion::ParseSkinAnimationJson(json::GetString(obj, "animationJson"), ETUM::companion::kAdminMaxColors, rec.skinAnimation, animErr)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + animErr + "\"}");
            return;
        }
    }

    bool ok = !fileName.empty() && g_companionAffiliates.AdminCreate(fileName, rec);
    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":" + (ok ? "true" : "false") +
        (ok ? "" : ",\"error\":\"CREATE_FAILED\"") + "}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminUpdateAffiliate(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    std::string fileName = json::GetString(obj, "fileName");
    if (fileName.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"MISSING_FILENAME\"}");
        return;
    }

    // Load the existing record first so a partial update (only some fields
    // sent) doesn't blank out the rest — same "empty = leave unchanged"
    // convention used elsewhere, applied here per-field against whatever
    // is already on disk for this fileName.
    AffiliateRecord rec;
    for (const auto& a : g_companionAffiliates.ListAll()) {
        if (a.fileName == fileName || a.fileName == fileName + ".ini") { rec = a; break; }
    }

    if (json::Has(obj, "name"))          rec.name = json::GetString(obj, "name");
    if (json::Has(obj, "link"))          rec.link = json::GetString(obj, "link");
    if (json::Has(obj, "platform"))      rec.platform = json::GetString(obj, "platform");
    if (json::Has(obj, "contentType"))   rec.contentType = json::GetString(obj, "contentType");
    if (json::Has(obj, "skin"))          rec.skin = json::GetString(obj, "skin");
    if (json::Has(obj, "steamId"))       rec.steamId64 = json::GetString(obj, "steamId");
    if (json::Has(obj, "status"))        rec.status = json::GetString(obj, "status");
    if (json::Has(obj, "pointsPerHour")) rec.pointsPerHour = json::GetNumber(obj, "pointsPerHour", rec.pointsPerHour);
    if (json::Has(obj, "pointsMultiplier")) rec.pointsMultiplier = json::GetNumber(obj, "pointsMultiplier", rec.pointsMultiplier);
    if (json::Has(obj, "skinUnlockWatchHours")) rec.skinUnlockWatchHours = json::GetNumber(obj, "skinUnlockWatchHours", rec.skinUnlockWatchHours);
    // same "load existing record, only overwrite
    // fields actually sent" pattern as everything else in this handler;
    // an edit that doesn't touch colors leaves the existing ones alone
    // rather than resetting to black.
    if (json::Has(obj, "colorsJson")) {
        ETUM::companion::SkinColors colors;
        if (ETUM::companion::ParseSkinColorsJson(json::GetString(obj, "colorsJson"), colors))
            rec.skinColors = colors;
    }
    // Only touched when sent; "" removes it. Rejected (not silently dropped) when unusable.
    if (json::Has(obj, "skinScreenshot")) {
        std::string shot;
        if (!ETUM::companion::NormalizeScreenshotUrl(json::GetString(obj, "skinScreenshot"), shot)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_SCREENSHOT_URL\"}");
            return;
        }
        rec.skinScreenshot = shot;
    }
    // Only touched when sent; "" removes the creator's animation.
    const bool animationSent = json::Has(obj, "animationJson");
    if (animationSent) {
        const std::string animText = json::GetString(obj, "animationJson");
        if (animText.empty()) {
            rec.skinAnimation = ETUM::companion::SkinAnimation{};
        } else {
            std::string animErr;
            if (!ETUM::companion::ParseSkinAnimationJson(animText, ETUM::companion::kAdminMaxColors, rec.skinAnimation, animErr)) {
                enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + animErr + "\"}");
                return;
            }
        }
    }

    bool ok = g_companionAffiliates.AdminUpdate(fileName, rec);

    // If this affiliate's palette was ever minted into
    // skins\Content_Creators\ (handleAdminGrantCreatorSkin's Source 2 —
    // see its own comment), that minted .ini is a SNAPSHOT taken at grant
    // time, not a live view. Editing the affiliate's colors here used to
    // leave it stale forever — not just until the next apply (expected:
    // colors only apply to a live dino, as specified), but
    // permanently, surviving restarts, because nothing ever re-wrote the
    // file. The Content Creator Skins page looked right regardless,
    // because it reads LIST_AFFILIATES' live colors directly rather than
    // through a minted preset — only the Skins/Skin Shop path, which
    // resolves through the preset file, was stuck on the old palette.
    if (ok && (json::Has(obj, "colorsJson") || animationSent || json::Has(obj, "skinScreenshot"))) {
        const bool mintedAsIni    = ETUM::companion::g_skinPresets.IsContentCreator(fileName);
        const bool mintedNoExt    = ETUM::companion::g_skinPresets.IsContentCreator(fileName + ".ini");
        if (mintedAsIni || mintedNoExt) {
            ETUM::companion::SkinPresetRecord preset;
            preset.name   = rec.skin.empty() ? rec.name : rec.skin;
            preset.price  = 0;
            preset.status = "";
            preset.colors = rec.skinColors;
            preset.animation = rec.skinAnimation;   // the snapshot carries the animation too
            preset.screenshotUrl = rec.skinScreenshot;
            // AdminCreateContentCreator overwrites unconditionally (no
            // "already exists" guard, unlike AdminCreate) — same file
            // name it was originally minted with, so this re-syncs in
            // place rather than creating a duplicate.
            if (ETUM::companion::g_skinPresets.AdminCreateContentCreator(mintedAsIni ? fileName : fileName + ".ini", preset)) {
                LOG_BASIC("[Companion][AdminOverrides] Re-synced content-creator skin preset '%hs' after affiliate edit.",
                    fileName.c_str());
                PushSkinCatalogChanged("creator_skin_updated");
            } else {
                LOG_WARN("[Companion][AdminOverrides] Failed to re-sync content-creator skin preset '%hs' after affiliate edit.",
                    fileName.c_str());
            }
        }
    }

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":" + (ok ? "true" : "false") +
        (ok ? "" : ",\"error\":\"UPDATE_FAILED\"") + "}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminDeleteAffiliate(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& fileName, bool preserveSkin)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    // Copy the palette out BEFORE deleting, if asked. Removing an affiliate
    // for policy reasons shouldn't have to mean destroying the colours
    // somebody made — this writes them straight into skins\Legacy\,
    // where they are off the shop but still resolvable and still protected
    // from being copied.
    //
    // Done first, and a failure here aborts: deleting the record and then
    // failing to save the skin would lose it with no way back.
    bool skinPreserved = false;
    if (preserveSkin && !fileName.empty()) {
        // Minting the legacy preset below is genuinely Skins
        // functionality, even though this whole command is gated on
        // ContentCreators — same class of gap as Admin Restore's "Save as
        // Gift" (DinoRestore/DinoStorage). Deletion itself doesn't need
        // Skins, only the preserve-as-legacy-preset part does, so this is
        // scoped to just that branch rather than gating the whole command.
        if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::Skins)) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"FEATURE_DISABLED\"}");
            return;
        }
        // AffiliateRegistry has no by-file-name lookup — only ListAll and
        // FindBySteamId — so scan. Five-ish records; not worth adding API
        // surface for one caller.
        const ETUM::companion::AffiliateRecord* found = nullptr;
        auto all = g_companionAffiliates.ListAll();
        for (const auto& a : all) {
            if (a.fileName == fileName) { found = &a; break; }
        }

        if (found && ETUM::companion::IsPaletteConfigured(found->skinColors)) {
            ETUM::companion::SkinPresetRecord preset;
            preset.name   = found->skin.empty() ? found->name : found->skin;
            preset.price  = 0;   // not for sale; it lives in legacy
            preset.status = "";
            preset.colors = found->skinColors;
            preset.animation = found->skinAnimation;   // granted/preserved copy keeps the animation
            preset.screenshotUrl = found->skinScreenshot;

            const std::string presetFile = "legacy_" + fileName;
            if (!ETUM::companion::g_skinPresets.AdminCreateLegacy(presetFile, preset)) {
                enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
                    "\",\"ok\":false,\"error\":\"SKIN_PRESERVE_FAILED\"}");
                return;
            }
            skinPreserved = true;
            LOG_BASIC("[Companion][Affiliates] Preserved '%hs' skin as legacy preset '%hs' before "
                "deleting the affiliate.", found->name.c_str(), presetFile.c_str());
            // A new legacy preset just appeared. Same reload-but-no-
            // refetch gap as retiring one.
            PushSkinCatalogChanged("affiliate_skin_preserved");
        }
    }

    bool ok = !fileName.empty() && g_companionAffiliates.AdminDelete(fileName);
    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":" + (ok ? "true" : "false") +
        (ok ? ",\"data\":{\"skinPreserved\":" + std::string(skinPreserved ? "true" : "false") + "}"
            : ",\"error\":\"DELETE_FAILED\"") + "}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleGetMyAffiliate(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // Same gate as handleUpdateMyAffiliate below — the ONLY authorization
    // check, re-verified fresh every call rather than cached anywhere.
    auto rec = g_companionAffiliates.FindBySteamId(sess->steamId64);
    if (!rec.has_value()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_A_CREATOR\"}");
        return;
    }

    // Self-service-editable fields (link/platform/contentType) alongside
    // read-only context (name/skin/status) so the panel can show "you're
    // signed up as <name>, tier <status>" without a second round trip —
    // but deliberately NOT steamId/pointsPerHour/pointsMultiplier/
    // skinUnlockWatchHours, same admin/economy-internal exclusion
    // handleListAffiliates already applies for the player-facing roster.
    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"name\":\"" + json::JsonEscape(rec->name) + "\","
        "\"link\":\"" + json::JsonEscape(rec->link) + "\","
        "\"platform\":\"" + json::JsonEscape(rec->platform) + "\","
        "\"contentType\":\"" + json::JsonEscape(rec->contentType) + "\","
        "\"skin\":\"" + json::JsonEscape(rec->skin) + "\","
        "\"status\":\"" + json::JsonEscape(rec->status) + "\"}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleUpdateMyAffiliate(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const json::FlatObject& obj)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // gate — the ONLY authorization check for this command: the
    // calling session's own SteamID must already match an existing
    // affiliate record. Re-checked here server-side regardless of whether
    // the client-side panel that sent this even should have been visible.
    if (!g_companionAffiliates.FindBySteamId(sess->steamId64).has_value()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_A_CREATOR\"}");
        return;
    }

    bool ok = g_companionAffiliates.SelfServiceUpdate(sess->steamId64,
        json::GetString(obj, "link"), json::GetString(obj, "platform"), json::GetString(obj, "contentType"));

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":" + (ok ? "true" : "false") + "}";
    enqueueResponse(sess, resp);
}

// ── RCON admin panel ─────────────────────────────────────────
// Every handler below re-verifies sess->isAdmin fresh against AdminRegistry
// (never trusts the value cached at AUTH time), same pattern as every other
// admin-gated handler in this file. RconPassword itself never leaves
// version.dll — these handlers call ETUM::rcon::g_rconClient and relay
// only the parsed/raw response text back over the companion protocol.

void CompanionTcpServer::handleAdminRconGetPlayerList(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    std::vector<ETUM::rcon::RconPlayer> players;
    std::string err;
    if (!ETUM::rcon::g_rconClient.GetPlayerList(players, err)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + json::JsonEscape(err) + "\"}");
        return;
    }

    // Cross-reference against BanRegistry so the list can show "banned"
    // inline — saves the admin panel a second round-trip against
    // ADMIN_RCON_LIST_BANS just to badge already-listed players.
    std::string arr = "[";
    bool first = true;
    for (const auto& p : players) {
        std::wstring steamIdW(p.steamId.begin(), p.steamId.end());
        std::string banReason;
        bool banned = g_companionBans.IsBanned(steamIdW, banReason);

        if (!first) arr += ",";
        first = false;
        arr += "{\"steamId\":\"" + json::JsonEscape(p.steamId) + "\","
            "\"displayName\":\"" + json::JsonEscape(p.displayName) + "\","
            "\"banned\":" + (banned ? "true" : "false") + "}";
    }
    arr += "]";

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"players\":" + arr + "}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminRconKickPlayer(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& targetSteamIdA, const std::string& reason)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }
    if (targetSteamIdA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }

    std::string err;
    bool ok = ETUM::rcon::g_rconClient.KickPlayer(targetSteamIdA, reason, err);
    LOG_BASIC("[RCON] Admin %ls kicked %s (reason='%s') ok=%d",
        sess->steamId64.c_str(), targetSteamIdA.c_str(), reason.c_str(), (int)ok);

    if (!ok) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + json::JsonEscape(err) + "\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

void CompanionTcpServer::handleAdminRconBanPlayer(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& targetSteamIdA, const std::string& reason, double durationMinutesRaw)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }
    if (targetSteamIdA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }

    std::wstring targetSteamId(targetSteamIdA.begin(), targetSteamIdA.end());
    // Negative/garbage durations collapse to permanent (0) rather than
    // silently producing an already-expired ban — a fat-fingered negative
    // value should never look like it "worked" while doing nothing.
    uint64_t durationMinutes = (durationMinutesRaw > 0.0) ? (uint64_t)durationMinutesRaw : 0;

    std::wstring displayName; // best-effort — GET_ACCOUNT_INFO-style name resolution isn't needed here, sess->steamId64 is enough provenance
    bool persisted = g_companionBans.AddBan(targetSteamId, reason, durationMinutes,
        displayName, sess->steamId64);

    // Kick immediately — this is the "simple ban/kick" outcome; the
    // connect-time check in mod_hooks.cpp is only the backstop for a
    // banned player trying to reconnect later, not the primary path here.
    std::string kickErr;
    bool kicked = ETUM::rcon::g_rconClient.KickPlayer(targetSteamIdA, reason, kickErr);

    LOG_BASIC("[RCON] Admin %ls banned %s (durationMin=%llu reason='%s') persisted=%d kicked=%d",
        sess->steamId64.c_str(), targetSteamIdA.c_str(), (unsigned long long)durationMinutes,
        reason.c_str(), (int)persisted, (int)kicked);

    if (!persisted) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAN_SAVE_FAILED\"}");
        return;
    }
    // A ban that saved but couldn't kick the (possibly already-offline)
    // target right now is still a SUCCESS overall — the ban itself took
    // effect and will be enforced on next connect regardless. `kicked`
    // is surfaced in data so the UI can show a soft warning, not an error.
    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"kicked\":" +
        (kicked ? "true" : "false") + "}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminRconUnbanPlayer(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& targetSteamIdA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    std::wstring targetSteamId(targetSteamIdA.begin(), targetSteamIdA.end());
    bool ok = g_companionBans.RemoveBan(targetSteamId);
    LOG_BASIC("[RCON] Admin %ls unbanned %s ok=%d", sess->steamId64.c_str(), targetSteamIdA.c_str(), (int)ok);

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":" + (ok ? "true" : "false") + "}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminRconListBans(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    auto bans = g_companionBans.ListBans();
    std::string arr = "[";
    bool first = true;
    for (const auto& b : bans) {
        if (!first) arr += ",";
        first = false;
        arr += "{\"steamId\":\"" + json::JsonEscape(b.steamId64) + "\","
            "\"reason\":\"" + json::JsonEscape(b.reason) + "\","
            "\"bannedAtMs\":" + std::to_string(b.bannedAtMs) + ","
            "\"expiresAtMs\":" + std::to_string(b.expiresAtMs) + ","
            "\"bannedBySteamId\":\"" + json::JsonEscape(b.bannedBySteamId) + "\"}";
    }
    arr += "]";

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"bans\":" + arr + "}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleAdminRconAnnounce(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& message)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }
    if (message.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }

    std::string err;
    bool ok = ETUM::rcon::g_rconClient.Announce(message, err);
    if (!ok) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + json::JsonEscape(err) + "\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

void CompanionTcpServer::handleAdminRconDirectMessage(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& targetSteamIdA, const std::string& message)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }
    if (targetSteamIdA.empty() || message.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }

    std::string err;
    bool ok = ETUM::rcon::g_rconClient.DirectMessage(targetSteamIdA, message, err);
    if (!ok) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + json::JsonEscape(err) + "\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

void CompanionTcpServer::handleAdminRconExec(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    double opcodeRaw, const std::string& args)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }
    if (opcodeRaw < 0.0 || opcodeRaw > 255.0) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_OPCODE\"}");
        return;
    }
    // 0x60 Pause is confirmed broken/stub,
    // so reject it here rather than let the raw passthrough hang the
    // admin's session waiting on a response that never comes.
    if ((uint8_t)opcodeRaw == 0x60) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"OPCODE_BLOCKED\"}");
        return;
    }

    // 0x40 GetPlayerList is the one opcode with double-newline termination
    // — everything else (including opcodes this project doesn't have a
    // named wrapper for yet) uses SingleNewlineOrNone. See mod_rcon_client.h
    // .
    auto mode = ((uint8_t)opcodeRaw == 0x40)
        ? ETUM::rcon::RconClient::TerminationMode::DoubleNewline
        : ETUM::rcon::RconClient::TerminationMode::SingleNewlineOrNone;

    std::string raw, err;
    bool ok = ETUM::rcon::g_rconClient.ExecRaw((uint8_t)opcodeRaw, args, raw, err, mode);
    LOG_DIAG("[RCON] Admin %ls raw exec opcode=0x%02X ok=%d", sess->steamId64.c_str(), (unsigned)(uint8_t)opcodeRaw, (int)ok);

    if (!ok) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + json::JsonEscape(err) + "\"}");
        return;
    }
    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"raw\":\"" +
        json::JsonEscape(raw) + "\"}}";
    enqueueResponse(sess, resp);
}

// ── Admin Dino Restore ──────────────────────────────────────────
// Both handlers re-verify sess->isAdmin fresh, same pattern as every other
// admin-gated handler above.

void CompanionTcpServer::handleAdminListRestorableDinos(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const std::string& targetSteamIdA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }
    if (targetSteamIdA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring targetSteamIdW(targetSteamIdA.begin(), targetSteamIdA.end());

    // Combined list — "category" tag lets the panel show one picker with
    // dead, stored, AND (see below) the player's currently-alive dino, all
    // in one screen rather than separate ones.
    auto dead = ETUM::dino_folders::ListDeadDinos(targetSteamIdW);
    auto stored = ETUM::dino_folders::ListStoredDinos(targetSteamIdW);

    auto appendEntries = [](std::string& arr, bool& first,
        const std::vector<ETUM::dino_folders::DinoFolderSummary>& list, const char* category)
    {
        for (const auto& f : list) {
            std::string baseNameA(f.baseName.begin(), f.baseName.end());
            if (!first) arr += ",";
            first = false;
            arr += "{\"baseName\":\"" + json::JsonEscape(baseNameA) + "\","
                "\"category\":\"" + category + "\","
                "\"snapshotCount\":" + std::to_string(f.snapshotCount) + ","
                "\"newestSnapshotEpochMs\":" + std::to_string(f.newestSnapshotEpochMs) + "}";
        }
    };

    std::string arr = "[";
    bool first = true;
    appendEntries(arr, first, dead, "dead");
    appendEntries(arr, first, stored, "stored");

    // The player's CURRENTLY alive dino's
    // own periodic snapshot folder (dino_snapshots\<base>_active\,
    // e.g. "Pteranodon_2026-08-16_12-27-58_active") — same
    // timestamped-history mechanism as dead/stored, NOT the single
    // always-overwritten live_dino.json file (mod_dino_folders.h's
    // ListSnapshotTimestamps/ReadSnapshotJson already accept category
    // "active" — this just surfaces it through the same listing/get/restore
    // pipes dead/stored already use, rather than special-casing a
    // different file). Lets an admin restore a currently-alive dino back to
    // an earlier point in ITS OWN life (or drill into its snapshot history
    // via ADMIN_LIST_DINO_SNAPSHOTS the same way dead/stored already work)
    // without it needing to have died or been stored first. Only added if
    // GetActiveDino() has something for this player this session — a
    // player with no active dino (never spawned, or died before any
    // snapshot fired) simply gets no "active" entry, same as no
    // "dead"/"stored" entries with none on record.
    if (auto activeDino = ETUM::dino_folders::GetActiveDino(targetSteamIdW)) {
        std::vector<ETUM::dino_folders::DinoFolderSummary> activeList{*activeDino};
        appendEntries(arr, first, activeList, "active");
    }

    arr += "]";

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"dinos\":" + arr + "}}";
    enqueueResponse(sess, resp);
}

// Lists every individual timestamped snapshot
// within ONE dino-life folder (issue: restores were always defaulting to
// the death/store-moment snapshot via the summary file — the whole point
// of the periodic timer/login snapshots is to let an admin pick an
// EARLIER point in that dino's life instead, not just the last moment).
// Accepts "active" too — dino_snapshots\<base>_active\ (a currently-alive
// dino's own periodic history) uses the exact same timestamped-folder
// mechanism as dead/stored (ListSnapshotTimestamps/ReadSnapshotJson below
// already accepted category "active" all along; this validation was just
// narrower than what those functions actually support).
void CompanionTcpServer::handleAdminListDinoSnapshots(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const std::string& targetSteamIdA, const std::string& category,
    const std::string& baseNameA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }
    if (targetSteamIdA.empty() || baseNameA.empty() ||
        (category != "dead" && category != "stored" && category != "active")) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring targetSteamIdW(targetSteamIdA.begin(), targetSteamIdA.end());
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());
    std::wstring categoryW(category.begin(), category.end());

    auto timestamps = ETUM::dino_folders::ListSnapshotTimestamps(targetSteamIdW, categoryW, baseNameW);
    std::string arr = "[";
    for (size_t i = 0; i < timestamps.size(); ++i) {
        if (i) arr += ",";
        arr += std::to_string(timestamps[i]);
    }
    arr += "]";

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"timestampsMs\":" + arr + "}}");
}

// Returns one snapshot as a raw JSON value
// embedded directly under data.snapshot — not string-escaped, since the
// file's content was already validated JSON at write time
// (SerializeToJson), so re-parsing+re-escaping it here would be pure
// overhead. The client parses this to populate the editable-fields form.
// timestampMsA: pass a specific snapshot's timestamp (from
// ADMIN_LIST_DINO_SNAPSHOTS) to fetch exactly that one; pass "" / "0" to
// get the newest snapshot in the folder — this reads from the actual
// per-snapshot folder either way (dino_snapshots\<base>_<category>\),
// never the dead_dinos/stored_dinos summary file, per the project's own
// "restores should pull from the snapshots, not the player reference
// folders" note — the summary file's content should equal the newest
// snapshot in the well-behaved case, but the snapshot folder is the
// single source of truth this reads from now.
void CompanionTcpServer::handleAdminGetDinoSnapshot(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const std::string& targetSteamIdA, const std::string& category,
    const std::string& baseNameA, const std::string& timestampMsA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }
    if (targetSteamIdA.empty() || baseNameA.empty() ||
        (category != "dead" && category != "stored" && category != "active")) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring targetSteamIdW(targetSteamIdA.begin(), targetSteamIdA.end());
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());
    std::wstring categoryW(category.begin(), category.end());

    // "active" (a currently-alive dino's own periodic snapshot folder)
    // needs no special-casing here — ListSnapshotTimestamps/ReadSnapshotJson
    // below already accept it exactly like dead/stored, same folder/
    // timestamp mechanism throughout.
    uint64_t timestampMs = 0;
    try { if (!timestampMsA.empty()) timestampMs = std::stoull(timestampMsA); } catch (...) { timestampMs = 0; }

    if (timestampMs == 0) {
        auto timestamps = ETUM::dino_folders::ListSnapshotTimestamps(targetSteamIdW, categoryW, baseNameW);
        if (timestamps.empty()) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_NOT_FOUND\"}");
            return;
        }
        timestampMs = timestamps.back(); // newest — ListSnapshotTimestamps is oldest-first
    }

    std::string snapshotJson = ETUM::dino_folders::ReadSnapshotJson(targetSteamIdW, categoryW, baseNameW, timestampMs);
    if (snapshotJson.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_NOT_FOUND\"}");
        return;
    }

    // Sanity-parse before handing it back — if the file is corrupt, better
    // to fail the fetch cleanly than hand the client unparseable "JSON"
    // it'll only fail on later anyway.
    ETUM::dino_restore::DinoFullSnapshot sanityCheck;
    if (!ETUM::dino_restore::ParseJsonToSnapshot(snapshotJson, sanityCheck)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_CORRUPT\"}");
        return;
    }

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"snapshot\":" + snapshotJson + "}}");
}

// Backs the mutation-slot dropdowns. The client
// now primarily uses a hardcoded reference list (see AdminDinoRestoreViewModel
// on the C# side) so the dropdowns are never empty on a freshly-started
// server — this command remains as a supplementary "what's actually been
// seen (and is therefore guaranteed writable) this session" signal, not
// the sole source of dropdown options anymore.
void CompanionTcpServer::handleAdminListKnownMutationNames(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }

    auto names = ETUM::dino_restore::ListCachedFNames();
    std::string arr = "[";
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) arr += ",";
        arr += "\"" + json::JsonEscape(names[i]) + "\"";
    }
    arr += "]";

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"names\":" + arr + "}}");
}

void CompanionTcpServer::handleAdminRestoreDino(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const std::string& targetSteamIdA, const std::string& category,
    const std::string& baseNameA, const std::string& timestampMsA, const std::string& snapshotJsonOverride)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }
    if (targetSteamIdA.empty() || baseNameA.empty() ||
        (category != "dead" && category != "stored" && category != "active")) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring targetSteamIdW(targetSteamIdA.begin(), targetSteamIdA.end());
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());
    std::wstring categoryW(category.begin(), category.end());

    // Target must be CONNECTED to the server (a live Controller to respawn
    // through) — restoring an offline player isn't something AddSpawnRequest
    // can do; there's no controller for it to act on. This deliberately
    // does NOT require the player to currently be at species-select — if
    // they have a live dino right now, we mark it dead below and
    // RestoreDinoFromSnapshot kills it.
    auto rec = ETUM::g_presence.findBySteamId(targetSteamIdW);
    if (!rec.has_value() || !rec->controllerAddr) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PLAYER_OFFLINE\"}");
        return;
    }
    uintptr_t controllerAddr = rec->controllerAddr;
    uintptr_t pawnAddr = 0;
    mem::safeRead(controllerAddr + ETUM::g_cfg.offsets.ctrl_Pawn, pawnAddr); // best-effort; 0 is a valid "no live pawn right now" result

    // Seed the FCustomizerDataBase vtable cache on demand
    // if this is a cold session (no dino captured yet) — rather than make
    // the admin wait for a natural login/timer/death capture to happen
    // first. Reuses the exact same proven capture path (MaybeCaptureFromHeartbeat
    // -> GetCharacterData -> readCustomizer) that populates this cache
    // during normal operation; see mod_dino_restore.cpp's
    // s_customizerVtable comment for why this is needed at all. Tries the
    // restore target's own live pawn first, then falls back to any other
    // currently-online player's live pawn if the target has none.
    {
        uintptr_t dummyVtbl;
        if (!ETUM::dino_restore::GetCachedCustomizerVtable(dummyVtbl)) {
            if (pawnAddr) {
                ETUM::dino_restore::ForceCaptureNow(targetSteamIdW, pawnAddr);
            }
            if (!ETUM::dino_restore::GetCachedCustomizerVtable(dummyVtbl)) {
                for (const auto& sid : ETUM::g_presence.allSteamIds()) {
                    if (sid == targetSteamIdW) continue; // already tried above
                    auto otherRec = ETUM::g_presence.findBySteamId(sid);
                    if (!otherRec.has_value() || !otherRec->controllerAddr) continue;
                    uintptr_t otherPawn = 0;
                    if (!mem::safeRead(otherRec->controllerAddr + ETUM::g_cfg.offsets.ctrl_Pawn, otherPawn) || !otherPawn) continue;
                    ETUM::dino_restore::ForceCaptureNow(sid, otherPawn);
                    if (ETUM::dino_restore::GetCachedCustomizerVtable(dummyVtbl)) break;
                }
            }
        }
    }

    // snapshotJsonOverride, when non-empty, is
    // whatever the admin panel's edit form built (ADMIN_GET_DINO_SNAPSHOT's
    // response, with the admin's field edits applied client-side, then
    // re-serialized) — sent as a plain JSON-string VALUE (not a nested
    // object) specifically so it fits through the wire protocol's flat
    // ParseFlatObject unchanged, see mod_companion_json.h. When it's
    // empty, read straight from the snapshot folder instead (timestampMsA
    // picks a specific one, "" / "0" gets the newest) — this NEVER falls
    // back to the dead_dinos/stored_dinos summary file, per the project's
    // "restores should pull from the snapshots" note. Works identically for
    // category "active" — dino_snapshots\<base>_active\ is the same kind of
    // timestamped folder as dead/stored, no special-casing needed.
    std::string snapshotJson = snapshotJsonOverride;
    if (snapshotJson.empty()) {
        uint64_t timestampMs = 0;
        try { if (!timestampMsA.empty()) timestampMs = std::stoull(timestampMsA); } catch (...) { timestampMs = 0; }
        if (timestampMs == 0) {
            auto timestamps = ETUM::dino_folders::ListSnapshotTimestamps(targetSteamIdW, categoryW, baseNameW);
            if (!timestamps.empty()) timestampMs = timestamps.back();
        }
        if (timestampMs != 0) {
            snapshotJson = ETUM::dino_folders::ReadSnapshotJson(targetSteamIdW, categoryW, baseNameW, timestampMs);
        }
    }
    if (snapshotJson.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_NOT_FOUND\"}");
        return;
    }

    ETUM::dino_restore::DinoFullSnapshot snap;
    if (!ETUM::dino_restore::ParseJsonToSnapshot(snapshotJson, snap)) {
        LOG_WARN("[DinoApply] Admin %ls restore of %s/%s for %s: snapshot JSON failed to parse — corrupt file "
            "or malformed edit payload?",
            sess->steamId64.c_str(), category.c_str(), baseNameA.c_str(), targetSteamIdA.c_str());
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_CORRUPT\"}");
        return;
    }
    // steamId is NOT an admin-editable field (see the client-side field
    // allow-list) but ParseJsonToSnapshot has no way to know the payload
    // came from an edit form rather than the original file — enforce it
    // here instead: always use the ORIGINAL target identity, never
    // whatever the (possibly-tampered-with) override claims. This means a
    // malformed/malicious override can never redirect a restore at a
    // different steamId than the one already authorized above.
    snap.steamId = targetSteamIdA;

    if (snap.classPath.empty()) {
        LOG_WARN("[DinoApply] Admin %ls restore of %s/%s for %s: classPath is empty in the snapshot — "
            "refusing rather than risk AddSpawnRequest crashing on an invalid species class.",
            sess->steamId64.c_str(), category.c_str(), baseNameA.c_str(), targetSteamIdA.c_str());
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_MISSING_CLASS\"}");
        return;
    }

    // Unconditionally mark the player's CURRENT active
    // dino as dead BEFORE killing it, if they have one — do NOT rely on
    // the heartbeat's own health<=0 death-edge detection to catch this
    // afterward. RestoreDinoFromSnapshot's kill step calls DestroyCorpse
    // immediately after SetHealth(0), which is very likely to invalidate
    // the pawn before the next heartbeat poll ever runs — that poll then
    // silently finds nothing to read, and the death is never recorded.
    // Explicitly recording it here, unconditionally (not threshold-gated
    // like LoadStoredDino/RestoreDeadDino's own internal displacement
    // logic — this is a REAL kill we are causing, not a policy choice
    // about whether an admin's load should count as one), closes that gap.
    if (auto activeDino = ETUM::dino_folders::GetActiveDino(targetSteamIdW); activeDino.has_value()) {
        auto activeTimestamps = ETUM::dino_folders::ListSnapshotTimestamps(targetSteamIdW, L"active", activeDino->baseName);
        std::string activeJson = activeTimestamps.empty()
            ? std::string()
            : ETUM::dino_folders::ReadSnapshotJson(targetSteamIdW, L"active", activeDino->baseName, activeTimestamps.back());
        ETUM::dino_folders::MarkCurrentDinoDead(targetSteamIdW, activeJson);
        LOG_BASIC("[DinoApply] Admin %ls restore for %s: marked previously-active dino %ls dead first.",
            sess->steamId64.c_str(), targetSteamIdA.c_str(), activeDino->baseName.c_str());
    }

    std::string applyErr;
    bool applyOk = ETUM::dino_apply::RestoreDinoFromSnapshot(targetSteamIdW, controllerAddr, pawnAddr, snap, applyErr);
    LOG_BASIC("[DinoApply] Admin %ls restoring %s/%s onto %s: apply=%d (%s)",
        sess->steamId64.c_str(), category.c_str(), baseNameA.c_str(), targetSteamIdA.c_str(),
        (int)applyOk, applyOk ? "ok" : applyErr.c_str());

    if (!applyOk) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + json::JsonEscape(applyErr) + "\"}");
        return;
    }

    // Folder bookkeeping AFTER a successful live-apply call — the request
    // was safely queued (see mod_dino_apply.h on why "issued" isn't
    // the same as "confirmed"), so this reflects the admin's action even
    // though the actual in-game appearance may land a tick or two later.
    // No characterPtr passed — see mod_dino_folders.h's own note on
    // LoadStoredDino/RestoreDeadDino for why (the real new pawn pointer
    // isn't known yet; GetOrCreateActiveDinoFolder picks it up on the
    // first real poll instead, via the pending-restore marker).
    //
    // category == "active" has NO special bookkeeping here — unlike
    // dead/stored, there's no "_dead"/"_stored" folder to reactivate; this
    // is the player's OWN currently-alive dino, rolled back to an earlier
    // point in its own life (a snapshot from its own "_active" folder).
    // The OLD (about-to-be-superseded) life was already marked dead above
    // (the unconditional GetActiveDino/MarkCurrentDinoDead block, which
    // runs for every restore regardless of category), same as any real
    // kill — the NEW life simply starts fresh via the normal
    // GetOrCreateActiveDinoFolder path on the next heartbeat poll, exactly
    // like any ordinary respawn/AddSpawnRequest. Nothing extra to
    // reactivate.
    bool bookkeepOk = true;
    if (category == "dead") {
        bookkeepOk = ETUM::dino_folders::RestoreDeadDino(targetSteamIdW, baseNameW);
    } else if (category == "stored") {
        bookkeepOk = ETUM::dino_folders::LoadStoredDino(targetSteamIdW, baseNameW);
    }
    if (!bookkeepOk) {
        LOG_WARN("[DinoApply] Restore for %s succeeded in-game but folder bookkeeping "
            "(%s/%s) failed — the dino should be live, but its stored/dead folder state "
            "on disk may now be inconsistent. Not treated as a hard failure.",
            targetSteamIdA.c_str(), category.c_str(), baseNameA.c_str());
    }

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

// ── Dead Dinos (player-facing, self-only) ────────────────────────────────

// ── Kill feed admin lookup ──────────────────────────────────────────────────
// Re-verifies sess->isAdmin fresh, same pattern as every other admin-gated
// handler in this file.
//
// This is the ONLY read path for the kill log, and it is admin-gated on
// purpose: a player-facing "who killed me" answer already exists as
// howDied on their own dead dino, which tells them about their OWN deaths
// and nothing about anyone else's. Opening the whole log to players would
// turn it into a server-wide surveillance feed, which is not what was
// asked for.
void CompanionTcpServer::handleAdminQueryKillfeed(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const std::string& targetSteamIdA, const std::string& role,
    int32_t limit)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    sess->isAdmin = g_companionAdmins.IsAdmin(sess->steamId64);
    if (!sess->isAdmin) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_ADMIN\"}");
        return;
    }
    if (!g_companionCfg.killfeedEnabled) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"DISABLED\"}");
        return;
    }

    // Clamped server-side regardless of what the client asked for — same
    // "never trust the client about anything that costs the server work"
    // posture as the rate limits. A non-positive limit means the client
    // sent nothing useful, so fall back to a sensible page rather than
    // erroring on it.
    int32_t rows = limit;
    if (rows <= 0) rows = 100;
    if ((uint32_t)rows > g_companionCfg.killfeedQueryMaxRows)
        rows = (int32_t)g_companionCfg.killfeedQueryMaxRows;

    ETUM::killfeed::QueryRole qrole = ETUM::killfeed::QueryRole::Any;
    if (role == "killer")      qrole = ETUM::killfeed::QueryRole::Killer;
    else if (role == "victim") qrole = ETUM::killfeed::QueryRole::Victim;
    // Anything else stays Any — see the header comment on why a typo
    // widens the search instead of failing it.

    std::wstring targetW(targetSteamIdA.begin(), targetSteamIdA.end());
    auto deaths = ETUM::killfeed::QueryDeaths(targetW, qrole, (size_t)rows);

    auto narrow = [](const std::wstring& w) { return std::string(w.begin(), w.end()); };

    std::string arr = "[";
    for (size_t i = 0; i < deaths.size(); ++i) {
        const auto& d = deaths[i];
        if (i) arr += ",";
        arr += "{\"atEpochMs\":" + std::to_string(d.atEpochMs) + ","
            "\"victimSteamId\":\"" + json::JsonEscape(narrow(d.victimSteamId64)) + "\","
            "\"victimName\":\"" + json::JsonEscape(narrow(d.victimName)) + "\","
            "\"victimSpecies\":\"" + json::JsonEscape(narrow(d.victimSpecies)) + "\","
            "\"victimBaseName\":\"" + json::JsonEscape(narrow(d.victimBaseName)) + "\","
            "\"attributed\":" + (d.attributed ? "true" : "false") + ","
            "\"killerSteamId\":\"" + json::JsonEscape(narrow(d.killer.steamId64)) + "\","
            "\"killerName\":\"" + json::JsonEscape(narrow(d.killer.name)) + "\","
            "\"killerSpecies\":\"" + json::JsonEscape(narrow(d.killer.species)) + "\","
            "\"killerIsPlayer\":" + (d.killer.isPlayer ? "true" : "false") + ","
            "\"howDied\":\"" + json::JsonEscape(d.howDied) + "\"}";
    }
    arr += "]";

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) +
        "\",\"ok\":true,\"data\":{\"kills\":" + arr + "}}");
}

void CompanionTcpServer::handleListMyDeadDinos(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    auto dinos = ETUM::dino_folders::ListMyDeadDinos(sess->steamId64);
    std::string arr = "[";
    for (size_t i = 0; i < dinos.size(); ++i) {
        const auto& d = dinos[i];
        std::string baseNameA(d.baseName.begin(), d.baseName.end());
        std::string speciesA(d.species.begin(), d.species.end());
        std::string customNameA(d.customName.begin(), d.customName.end());
        if (i) arr += ",";
        arr += "{\"baseName\":\"" + json::JsonEscape(baseNameA) + "\","
            "\"species\":\"" + json::JsonEscape(speciesA) + "\","
            "\"customName\":\"" + json::JsonEscape(customNameA) + "\","
            "\"favorited\":" + (d.favorited ? "true" : "false") + ","
            "\"diedAtEpochMs\":" + std::to_string(d.diedAtEpochMs) + ","
            // Already parsed out of the same summary file this
            // row comes from — no extra read. Empty string for dinos that
            // died before the feature existed, which the client renders
            // identically to an unattributed death.
            "\"howDied\":\"" + json::JsonEscape(d.howDied) + "\"}";
    }
    arr += "]";

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"dinos\":" + arr + "}}");
}

void CompanionTcpServer::handleRenameDeadDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& baseNameA, const std::string& customNameA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (baseNameA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    // customNameA MAY be empty — that's how a player clears a custom name
    // back to "just show the real baseName", not rejected as bad input.
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());
    std::wstring customNameW(customNameA.begin(), customNameA.end());

    auto result = ETUM::dino_folders::SetDeadDinoCustomName(sess->steamId64, baseNameW, customNameW);
    if (result == ETUM::dino_folders::DinoMetaResult::NotFound) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"DINO_NOT_FOUND\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

void CompanionTcpServer::handleSetDeadDinoFavorite(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& baseNameA, bool favorited)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (baseNameA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());

    auto result = ETUM::dino_folders::SetDeadDinoFavorite(sess->steamId64, baseNameW, favorited);
    if (result == ETUM::dino_folders::DinoMetaResult::NotFound) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"DINO_NOT_FOUND\"}");
        return;
    }
    if (result == ETUM::dino_folders::DinoMetaResult::FavoriteCapReached) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"FAVORITE_CAP_REACHED\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

// ── Dino detail view (player-facing, self-only) ──────────────────────────

void CompanionTcpServer::handleGetMyDeadDinoDetail(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const std::string& baseNameA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (baseNameA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());

    // Self-only by construction — always sess->steamId64, never a
    // targetSteamId the caller could pass in, unlike ADMIN_GET_DINO_SNAPSHOT.
    std::string snapshotJson = ETUM::dino_folders::ReadDeadDinoSummaryJson(sess->steamId64, baseNameW);
    if (snapshotJson.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"DINO_NOT_FOUND\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"snapshot\":" + snapshotJson + "}}");
}

void CompanionTcpServer::handleGetMyLiveDinoDetail(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    std::string snapshotJson = ETUM::dino_folders::ReadLiveDinoJson(sess->steamId64);
    if (snapshotJson.empty()) {
        // Not an error — a player with no dino currently alive (at
        // species-select, or has never spawned this server's lifetime)
        // legitimately has nothing here yet. Account Info's own view
        // treats this the same as "no active dino to show", not a fault.
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NO_ACTIVE_DINO\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"snapshot\":" + snapshotJson + "}}");
}

void CompanionTcpServer::handleListKnownMutationNamesSelf(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    auto names = ETUM::dino_restore::ListCachedFNames();
    std::string arr = "[";
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) arr += ",";
        arr += "\"" + json::JsonEscape(names[i]) + "\"";
    }
    arr += "]";

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"names\":" + arr + "}}");
}

// ── Dino Storage (player-facing, self-only) ──────────────────────────────

void CompanionTcpServer::handleListMyStoredDinos(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // Resolve anything a crash left mid store-and-load before listing.
    // Here rather than at login because a stranded tempstore is invisible
    // to the player — no slot, no list entry — so the moment they open the
    // storage panel is exactly when it needs to have become real. Cheap:
    // it is a directory scan that finds nothing in the normal case.
    ETUM::dino_folders::RecoverOrphanTempStores(sess->steamId64);

    auto dinos = ETUM::dino_folders::ListMyStoredDinos(sess->steamId64);
    std::string arr = "[";
    for (size_t i = 0; i < dinos.size(); ++i) {
        const auto& d = dinos[i];
        std::string baseNameA(d.baseName.begin(), d.baseName.end());
        std::string speciesA(d.species.begin(), d.species.end());
        if (i) arr += ",";
        std::string customNameA(d.customName.begin(), d.customName.end());
        arr += "{\"baseName\":\"" + json::JsonEscape(baseNameA) + "\","
            "\"species\":\"" + json::JsonEscape(speciesA) + "\","
            "\"customName\":\"" + json::JsonEscape(customNameA) + "\","
            // The client shows a gift differently, and it must not be
            // counted against the cap it displays.
            "\"adminGift\":" + std::string(d.isAdminGift ? "true" : "false") + ","
            "\"storedAtEpochMs\":" + std::to_string(d.storedAtEpochMs) + "}";
    }
    arr += "]";

    int totalSlots = ETUM::dino_folders::GetTotalStorageSlots(sess->steamId64);
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"dinos\":" + arr + ","
        // Same count the STORE_DINO cap check uses, not dinos.size(). A
        // player holding one gift and two of their own should read "2 of N"
        // and be able to store an N-th — showing 3 would tell them they are
        // fuller than they are.
        "\"usedSlots\":" + std::to_string(ETUM::dino_folders::CountStoredAgainstCap(sess->steamId64)) + ","
        "\"totalSlots\":" + std::to_string(totalSlots) + "}}");
}

void CompanionTcpServer::handleStoreDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    // [Point 3 — explicit precondition] Self-only — always sess->steamId64.
    // Requires the player to be BOTH online in-game AND currently on a
    // live dino — two distinct, separately-reported conditions, not
    // collapsed into one generic error, so the client can tell "you're not
    // even connected" apart from "you're connected but at species-select."
    auto rec = ETUM::g_presence.findBySteamId(sess->steamId64);
    if (!rec.has_value() || !rec->controllerAddr) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PLAYER_OFFLINE\"}");
        return;
    }
    uintptr_t controllerAddr = rec->controllerAddr;
    uintptr_t pawnAddr = 0;
    mem::safeRead(controllerAddr + ETUM::g_cfg.offsets.ctrl_Pawn, pawnAddr);
    if (!pawnAddr) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NO_ACTIVE_DINO\"}");
        return;
    }

    // Was ListMyStoredDinos().size(). Admin gifts live in the same
    // stored_dinos\ folder as everything else, so counting the raw list
    // would make a gift eat one of the player's own slots — the opposite of
    // what a gift is. CountStoredAgainstCap excludes them.
    int usedSlots = ETUM::dino_folders::CountStoredAgainstCap(sess->steamId64);
    int totalSlots = ETUM::dino_folders::GetTotalStorageSlots(sess->steamId64);
    if (usedSlots >= totalSlots) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"STORAGE_FULL\"}");
        return;
    }

    // "Save state" — the project's own spec — uses live_dino.json (the
    // always-current, most-frequently-updated capture), NOT the periodic
    // active-folder snapshot history (which could be up to a full
    // dinoLiveUpdateIntervalMs stale by comparison). This is the same
    // freshest-available source GET_MY_LIVE_DINO already uses for Account
    // Info's active-dino display.
    std::string liveJson = ETUM::dino_folders::ReadLiveDinoJson(sess->steamId64);
    if (liveJson.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NO_ACTIVE_DINO\"}");
        return;
    }

    // Bookkeeping BEFORE the kill, not after — same race-avoidance
    // reasoning as ADMIN_RESTORE_DINO's own unconditional
    // MarkCurrentDinoDead-before-kill: KillCurrentDinoForStorage's
    // DestroyCorpse call is very likely to invalidate the pawn before the
    // next heartbeat poll runs, so relying on the heartbeat's own
    // death-edge detection to record this afterward would very likely
    // silently lose it.
    ETUM::dino_folders::MarkCurrentDinoStored(sess->steamId64, liveJson);

    // [Point 1 fix] Now also pops the respawn/species-select screen
    // (TryToRespawn) after the kill — without it, the player was left with
    // no UI at all (a soft lock), confirmed by real testing. Only returns
    // false if the KILL itself failed; a TryToRespawn-specific problem is
    // reported via killErr but doesn't fail the whole store (the dino is
    // already safely stored on disk by that point either way).
    std::string killErr;
    bool killOk = ETUM::dino_apply::KillCurrentDinoForStorage(controllerAddr, pawnAddr, sess->steamId64, killErr);
    if (!killOk) {
        // The dino is already safely recorded in stored_dinos\ at this
        // point — NOT treated as a hard failure, same "bookkeeping
        // succeeded, live-apply is best-effort" posture
        // ADMIN_RESTORE_DINO's own bookkeeping-after-apply uses (just
        // inverted order here, since bookkeeping came first). Rare edge
        // case if it does happen: the old pawn keeps living in-game with
        // active-tracking cleared, so the next heartbeat poll would start
        // a NEW active folder for the same physical dino — a real but
        // unlikely (SEH-fault-only) inconsistency, logged clearly rather
        // than silently accepted.
        LOG_WARN("[DinoApply] StoreDino for %ls: folder bookkeeping succeeded but the kill call failed (%s) — "
            "the dino is safely stored on disk, but its old live pawn may still be alive in-game.",
            sess->steamId64.c_str(), killErr.c_str());
    } else if (!killErr.empty()) {
        // Kill succeeded but TryToRespawn didn't (killErr set without
        // killOk==false — see KillCurrentDinoForStorage's own contract) —
        // the dino IS safely stored and dead; the player may just need to
        // reconnect to see the respawn screen.
        LOG_WARN("[DinoApply] StoreDino for %ls: %s", sess->steamId64.c_str(), killErr.c_str());
    }

    usedSlots += 1;
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"usedSlots\":" + std::to_string(usedSlots) + ","
        "\"totalSlots\":" + std::to_string(totalSlots) + "}}");
}

void CompanionTcpServer::handleLoadStoredDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& baseNameA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (baseNameA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());

    auto rec = ETUM::g_presence.findBySteamId(sess->steamId64);
    if (!rec.has_value() || !rec->controllerAddr) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PLAYER_OFFLINE\"}");
        return;
    }
    uintptr_t controllerAddr = rec->controllerAddr;
    uintptr_t pawnAddr = 0;
    mem::safeRead(controllerAddr + ETUM::g_cfg.offsets.ctrl_Pawn, pawnAddr);

    // Explicit precondition: requires the player to CURRENTLY have a living dino, rather than
    // blocking when they do. Matches the project's own instruction that
    // both Store and Load require the player online with an active dino,
    // and makes this pipeline a genuine match for ADMIN_RESTORE_DINO's own
    // (which always operates against a real, currently-active dino context
    // in ordinary use) rather than a different, more permissive shape.
    if (!pawnAddr) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NO_ACTIVE_DINO\"}");
        return;
    }

    // Same "one canonical snapshot, not snapshot-browsing" simplicity as
    // ListMyStoredDinos above — reads the flat stored_dinos\<base>.json
    // directly, not dino_snapshots\<base>_stored\'s own per-life history.
    std::string snapshotJson = ETUM::dino_folders::ReadStoredDinoSummaryJson(sess->steamId64, baseNameW);
    if (snapshotJson.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"DINO_NOT_FOUND\"}");
        return;
    }

    ETUM::dino_restore::DinoFullSnapshot snap;
    if (!ETUM::dino_restore::ParseJsonToSnapshot(snapshotJson, snap)) {
        LOG_WARN("[DinoApply] LoadStoredDino for %ls/%s: snapshot JSON failed to parse — corrupt file?",
            sess->steamId64.c_str(), baseNameA.c_str());
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_CORRUPT\"}");
        return;
    }
    snap.steamId = std::string(sess->steamId64.begin(), sess->steamId64.end()); // always the caller's own identity, never trust the file's own field

    if (snap.classPath.empty()) {
        LOG_WARN("[DinoApply] LoadStoredDino for %ls/%s: classPath is empty in the snapshot — refusing "
            "rather than risk AddSpawnRequest crashing on an invalid species class.",
            sess->steamId64.c_str(), baseNameA.c_str());
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SNAPSHOT_MISSING_CLASS\"}");
        return;
    }

    // [Point 2 — "exact same pipeline as admin restore"] Unconditionally
    // mark the player's CURRENT active dino as dead BEFORE killing it —
    // identical reasoning and identical code shape to
    // ADMIN_RESTORE_DINO's own pre-restore block: RestoreDinoFromSnapshot's
    // kill step calls DestroyCorpse immediately after SetHealth(0), which
    // is very likely to invalidate the pawn before the next heartbeat poll
    // ever runs — that poll then silently finds nothing to read, and the
    // death is never recorded, if we don't record it here first. Given the
    // NO_ACTIVE_DINO check above, activeDino should in practice always be
    // present here — GetActiveDino is still checked defensively rather
    // than assumed, same as the admin flow does, since its own tracking is
    // session-local and could theoretically lag the live pawn's real state.
    if (auto activeDino = ETUM::dino_folders::GetActiveDino(sess->steamId64); activeDino.has_value()) {
        auto activeTimestamps = ETUM::dino_folders::ListSnapshotTimestamps(sess->steamId64, L"active", activeDino->baseName);
        std::string activeJson = activeTimestamps.empty()
            ? std::string()
            : ETUM::dino_folders::ReadSnapshotJson(sess->steamId64, L"active", activeDino->baseName, activeTimestamps.back());
        ETUM::dino_folders::MarkCurrentDinoDead(sess->steamId64, activeJson);
        LOG_BASIC("[DinoApply] %ls loading stored dino %s: marked previously-active dino %ls dead first.",
            sess->steamId64.c_str(), baseNameA.c_str(), activeDino->baseName.c_str());
    }

    std::string applyErr;
    bool applyOk = ETUM::dino_apply::RestoreDinoFromSnapshot(sess->steamId64, controllerAddr, pawnAddr, snap, applyErr);
    LOG_BASIC("[DinoApply] %ls loading stored dino %s: apply=%d (%s)",
        sess->steamId64.c_str(), baseNameA.c_str(), (int)applyOk, applyOk ? "ok" : applyErr.c_str());
    if (!applyOk) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + json::JsonEscape(applyErr) + "\"}");
        return;
    }

    // Folder bookkeeping AFTER the successful live-apply — moves
    // dino_snapshots\<base>_stored\ back to \<base>_active\ and deletes
    // stored_dinos\<base>.json, same as ADMIN_RESTORE_DINO's own
    // category=="stored" bookkeeping.
    if (!ETUM::dino_folders::LoadStoredDino(sess->steamId64, baseNameW)) {
        LOG_WARN("[DinoApply] LoadStoredDino for %ls/%s succeeded in-game but folder bookkeeping failed — "
            "the dino should be live, but its stored folder state on disk may now be inconsistent. "
            "Not treated as a hard failure.",
            sess->steamId64.c_str(), baseNameA.c_str());
    }

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

void CompanionTcpServer::handleRenameStoredDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& baseNameA, const std::string& customNameA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (baseNameA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    // customNameA MAY be empty — clears a custom name back to "just show
    // the real baseName", same convention as RENAME_DEAD_DINO.
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());
    std::wstring customNameW(customNameA.begin(), customNameA.end());

    auto result = ETUM::dino_folders::SetStoredDinoCustomName(sess->steamId64, baseNameW, customNameW);
    if (result == ETUM::dino_folders::DinoMetaResult::NotFound) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"DINO_NOT_FOUND\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

void CompanionTcpServer::handleGetMyStoredDinoDetail(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, const std::string& baseNameA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (baseNameA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());

    // Self-only by construction, same as GET_MY_DEAD_DINO_DETAIL.
    std::string snapshotJson = ETUM::dino_folders::ReadStoredDinoSummaryJson(sess->steamId64, baseNameW);
    if (snapshotJson.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"DINO_NOT_FOUND\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"snapshot\":" + snapshotJson + "}}");
}

void CompanionTcpServer::handleDeleteStoredDino(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& baseNameA)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }
    if (baseNameA.empty()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }
    std::wstring baseNameW(baseNameA.begin(), baseNameA.end());

    // Confirmation is a client-side concern (the project's own spec: "with
    // a confirm you want to delete") — this handler does the deletion
    // unconditionally once called, same as every other self-only handler
    // in this file trusting the client already gated the action correctly.
    if (!ETUM::dino_folders::DeleteStoredDino(sess->steamId64, baseNameW)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"DINO_NOT_FOUND\"}");
        return;
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

// ── Point Shop ────────────────────────────────────────────────────────────

void CompanionTcpServer::handleBuyStorageSlot(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    const auto& cfg = ETUM::companion::g_companionCfg;

    // Ceiling check BEFORE spending anything — a purchase that would only
    // get refused after already deducting points would mean either a
    // refund path (more state to get wrong) or a silently-lost purchase;
    // simplest and safest is to never take the points in the first place.
    int purchasedBefore = ETUM::dino_folders::g_dinoStorageSlots.GetOrLoad(sess->steamId64);
    int totalBefore = static_cast<int>(cfg.dinoStorageDefaultSlots) + purchasedBefore;
    if (totalBefore >= static_cast<int>(cfg.dinoStorageMaxSlots)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"MAX_SLOTS_REACHED\"}");
        return;
    }

    int64_t newBalance = 0;
    if (!SpendPoints(sess->steamId64, cfg.dinoStoragePointsPerSlot, "dino_storage_slot", newBalance)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"INSUFFICIENT_POINTS\",\"data\":{"
            "\"points\":" + std::to_string(newBalance) + ","
            "\"cost\":" + std::to_string(cfg.dinoStoragePointsPerSlot) + "}}");
        return;
    }

    int purchasedAfter = ETUM::dino_folders::g_dinoStorageSlots.ApplyDelta(sess->steamId64, 1);
    ETUM::g_playerStore.onDinoStorageStateChange(sess->steamId64, static_cast<int32_t>(purchasedAfter));
    int totalAfter = ETUM::dino_folders::GetTotalStorageSlots(sess->steamId64);

    LOG_BASIC("[Companion][PointShop] %ls bought a dino storage slot for %lld points -> balance %lld, slots %d/%d",
        sess->steamId64.c_str(), (long long)cfg.dinoStoragePointsPerSlot, (long long)newBalance,
        totalAfter, static_cast<int>(cfg.dinoStorageMaxSlots));

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"points\":" + std::to_string(newBalance) + ","
        "\"totalSlots\":" + std::to_string(totalAfter) + "}}");
}

// ── Point Shop Skins ──────────────────────────────────────────────────────
// See mod_dino_skins.h's own header comment for the full design. All
// handlers below are self-only (always sess->steamId64, never an
// admin-supplied target). The admin-facing preset commands (the Shop Editor)
// are separate; see handleAdminCreateSkinPreset.
//
// LIST_SKIN_PRESETS is deliberately the SAME response shape for both the
// Point Shop's buy-only Skin Shop page and the Skins page's owned-only
// filtering — this handler doesn't know or care which page is asking; the
// client filters to owned==true for the Skins page and shows every
// non-example row (with an "owned" flag to grey out Buy) on the Shop page.
// Keeping one command for both, rather than two nearly-identical ones,
// since the only difference is client-side presentation.

void CompanionTcpServer::handleListSkinPresets(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    auto owned = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64).ownedPresetFileNames;

    // Shop-visible presets, plus any RETIRED or CONTENT-CREATOR-GRANTED
    // one this player already owns. A retired preset is off the shelf,
    // not confiscated — leaving it out entirely is what made deleting a
    // preset look like taking it away. Content-creator presets are never
    // shop-visible at all (that's the whole point of Content_Creators\ —
    // see SkinPresetRegistry's header comment), so they only ever reach
    // this list via the owned branch here, same as legacy.
    auto presets = ETUM::companion::g_skinPresets.ListAll();
    for (const auto& extra : ETUM::companion::g_skinPresets.ListAllIncludingLegacy()) {
        const bool isLegacy = ETUM::companion::g_skinPresets.IsLegacy(extra.fileName);
        const bool isCC     = ETUM::companion::g_skinPresets.IsContentCreator(extra.fileName);
        if (!isLegacy && !isCC) continue;   // already in `presets` via ListAll()
        if (std::find(owned.begin(), owned.end(), extra.fileName) == owned.end()) continue;
        presets.push_back(extra);
    }

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{\"presets\":[";
    bool first = true;
    for (const auto& p : presets) {
        // "example" is the seeded template's own status — never shown to
        // players, same convention/reasoning as handleListAffiliates'
        // identical check. It still
        // exists on disk and in ListAll()'s full result for a future admin
        // CRUD command to see/edit/delete, just excluded here.
        if (p.status == "example") continue;

        bool isOwned = std::find(owned.begin(), owned.end(), p.fileName) != owned.end();
        if (!first) resp += ",";
        first = false;
        resp += "{\"id\":\"" + json::JsonEscape(p.fileName) + "\","
            "\"name\":\"" + json::JsonEscape(p.name) + "\","
            "\"price\":" + std::to_string(p.price) + ","
            "\"owned\":" + (isOwned ? "true" : "false") + ","
            // Retired presets reach the client only when owned, and are
            // flagged so the shop can show them as "no longer available"
            // rather than as something buyable.
            "\"legacy\":" + std::string(ETUM::companion::g_skinPresets.IsLegacy(p.fileName) ? "true" : "false") + ","
            // Content-creator presets reach the client only when owned too
            // (granted, never bought) — flagged the same way so the client
            // can label it rather than show a $0 "Buy" button.
            "\"isContentCreator\":" + std::string(ETUM::companion::g_skinPresets.IsContentCreator(p.fileName) ? "true" : "false") + ","
            "\"colors\":" + ETUM::companion::BuildSkinColorsJson(p.colors) +
            ",\"animation\":" + ETUM::companion::BuildSkinAnimationJson(p.animation) +
            (p.screenshotUrl.empty() ? std::string() : ",\"screenshot\":\"" + json::JsonEscape(p.screenshotUrl) + "\"") + "}";   // {} = static preset; beside it, only when set
    }
    resp += "],\"animationTypes\":" + ETUM::companion::BuildAnimationTypesJson() + "}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleGetMySkins(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    const auto& cfg = ETUM::companion::g_companionCfg;
    auto state = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64);

    std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"customSkinsEnabled\":" + (cfg.customSkinsEnabled ? "true" : "false") + ","
        "\"customSkinsUnlocked\":" + (state.customSkinsUnlocked ? "true" : "false") + ","
        "\"customSkinUnlockPointsCost\":" + std::to_string(cfg.customSkinUnlockPointsCost) + ","
        "\"customSkinExtraSlotPointsCost\":" + std::to_string(cfg.customSkinExtraSlotPointsCost) + ","
        "\"customSkinSlotCount\":" + std::to_string(cfg.customSkinSlotCount) + ","
        "\"maxCustomSlots\":" + std::to_string(cfg.customSkinMaxSlots) + ","
        "\"totalCustomSlots\":" + std::to_string(state.customSlots.size()) + ","
        "\"reapplyOnLogin\":" + (state.reapplyOnLogin ? "true" : "false") + ","
        "\"reapplyOnRespawn\":" + (state.reapplyOnRespawn ? "true" : "false") + ","
        //
        "\"animatedSkinsAvailable\":" + (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::AnimatedSkins) ? "true" : "false") + ","
        "\"animatedSkinsUnlocked\":" + (ETUM::companion::HasAnimatedSkinsAccess(sess->steamId64, state) ? "true" : "false") + ","
        "\"animationEnabled\":" + (state.animationEnabled ? "true" : "false") + ","
        "\"animatedSkinsUnlockPointsCost\":" + std::to_string(cfg.animatedSkinsUnlockPointsCost) + ","
        "\"animatedSkinMaxColors\":" + std::to_string(ETUM::companion::MaxAnimationColorsFor(sess->steamId64)) + ","
        "\"customSlots\":[";
    for (size_t i = 0; i < state.customSlots.size(); ++i) {
        const auto& slot = state.customSlots[i];
        if (i) resp += ",";
        resp += "{\"index\":" + std::to_string(i) + ",\"saved\":" + (slot.saved ? "true" : "false");
        if (slot.saved) {
            resp += ",\"colors\":" + ETUM::companion::BuildSkinColorsJson(slot.colors);
            resp += ",\"shareCode\":\"" + slot.shareCode + "\"";
            if (!slot.animation.Empty())
                resp += ",\"animation\":" + ETUM::companion::BuildSkinAnimationJson(slot.animation);
        }
        resp += "}";
    }
    resp += "]}}";
    enqueueResponse(sess, resp);
}

void CompanionTcpServer::handleBuySkinPreset(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& presetId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    auto preset = ETUM::companion::g_skinPresets.FindByFileName(presetId);
    if (!preset.has_value()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PRESET_NOT_FOUND\"}");
        return;
    }

    // FindByFileName searches Legacy\ and Content_Creators\ too, because
    // APPLYING an owned preset has to resolve either. BUYING must not: a
    // retired preset is off the shelf, and a content-creator preset was
    // never for sale at all (price is always 0 — see
    // handleAdminGrantCreatorSkin's mint path) — either way, a stale
    // client, or a crafted request, should not be able to purchase
    // something the shop no longer lists or never listed.
    if (ETUM::companion::g_skinPresets.IsLegacy(presetId)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PRESET_RETIRED\"}");
        return;
    }
    if (ETUM::companion::g_skinPresets.IsContentCreator(presetId)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PRESET_NOT_FOR_SALE\"}");
        return;
    }

    auto state = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64);
    if (std::find(state.ownedPresetFileNames.begin(), state.ownedPresetFileNames.end(), presetId)
        != state.ownedPresetFileNames.end()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"ALREADY_OWNED\"}");
        return;
    }

    int64_t newBalance = 0;
    if (!SpendPoints(sess->steamId64, preset->price, "skin_preset:" + presetId, newBalance)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"INSUFFICIENT_POINTS\",\"data\":{"
            "\"points\":" + std::to_string(newBalance) + ","
            "\"cost\":" + std::to_string(preset->price) + "}}");
        return;
    }

    ETUM::companion::g_playerSkins.AddOwnedPreset(sess->steamId64, presetId);

    LOG_BASIC("[Companion][PointShop] %ls bought skin preset \"%s\" for %lld points -> balance %lld",
        sess->steamId64.c_str(), presetId.c_str(), (long long)preset->price, (long long)newBalance);

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"points\":" + std::to_string(newBalance) + "}}");
}

void CompanionTcpServer::handleUnlockCustomSkins(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    const auto& cfg = ETUM::companion::g_companionCfg;
    if (!cfg.customSkinsEnabled) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CUSTOM_SKINS_DISABLED\"}");
        return;
    }

    auto state = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64);
    if (state.customSkinsUnlocked) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"ALREADY_UNLOCKED\"}");
        return;
    }

    int64_t newBalance = 0;
    if (!SpendPoints(sess->steamId64, cfg.customSkinUnlockPointsCost, "custom_skin_unlock", newBalance)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"INSUFFICIENT_POINTS\",\"data\":{"
            "\"points\":" + std::to_string(newBalance) + ","
            "\"cost\":" + std::to_string(cfg.customSkinUnlockPointsCost) + "}}");
        return;
    }

    ETUM::companion::g_playerSkins.UnlockCustomSkins(sess->steamId64);
    size_t slotCount = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64).customSlots.size();

    LOG_BASIC("[Companion][PointShop] %ls unlocked custom skins for %lld points -> balance %lld, %zu slot(s)",
        sess->steamId64.c_str(), (long long)cfg.customSkinUnlockPointsCost, (long long)newBalance, slotCount);

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"points\":" + std::to_string(newBalance) + ","
        "\"customSkinSlotCount\":" + std::to_string(slotCount) + "}}");
}

// One-time, separate from the custom-skin unlock (the project's spec). Without it an
// animated preset still applies - it just stays at its static colours.
void CompanionTcpServer::handleUnlockAnimatedSkins(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    const auto& cfg = ETUM::companion::g_companionCfg;
    auto state = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64);
    if (ETUM::companion::HasAnimatedSkinsAccess(sess->steamId64, state)) {   // also true for admins - nothing to buy
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"ALREADY_UNLOCKED\"}");
        return;
    }

    int64_t newBalance = 0;
    if (!SpendPoints(sess->steamId64, cfg.animatedSkinsUnlockPointsCost, "animated_skin_unlock", newBalance)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"INSUFFICIENT_POINTS\",\"data\":{"
            "\"points\":" + std::to_string(newBalance) + ","
            "\"cost\":" + std::to_string(cfg.animatedSkinsUnlockPointsCost) + "}}");
        return;
    }

    ETUM::companion::g_playerSkins.UnlockAnimatedSkins(sess->steamId64);
    LOG_BASIC("[Companion][PointShop] %ls unlocked animated skins for %lld points -> balance %lld",
        sess->steamId64.c_str(), (long long)cfg.animatedSkinsUnlockPointsCost, (long long)newBalance);

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"points\":" + std::to_string(newBalance) + "}}");
}

// The player's own switch. Turning it OFF puts the static colours back immediately, rather than leaving
// the dino frozen on whatever frame the animator last wrote.
void CompanionTcpServer::handleSetAnimationEnabled(std::shared_ptr<CompanionSession> sess, const std::string& reqId, bool enabled)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    auto state = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64);
    if (!ETUM::companion::HasAnimatedSkinsAccess(sess->steamId64, state)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"ANIMATED_SKINS_NOT_UNLOCKED\"}");
        return;
    }
    ETUM::companion::g_playerSkins.SetAnimationEnabled(sess->steamId64, enabled);

    if (!enabled && state.activeSkin.hasActive) {
        // The still colours of whichever animated skin is active - a preset's, or the custom slot's.
        const ETUM::companion::SkinColors* still = nullptr;
        std::optional<ETUM::companion::SkinPresetRecord> preset;
        if (state.activeSkin.type == "preset") {
            preset = ETUM::companion::g_skinPresets.FindByFileName(state.activeSkin.presetId);
            if (preset.has_value() && !preset->animation.Empty()) still = &preset->colors;
        } else if (state.activeSkin.type == "custom") {
            const int32_t idx = state.activeSkin.slotIndex;
            if (idx >= 0 && (size_t)idx < state.customSlots.size() && state.customSlots[idx].saved && !state.customSlots[idx].animation.Empty())
                still = &state.customSlots[idx].colors;
        }
        const auto rec = ETUM::g_presence.findBySteamId(sess->steamId64);
        if (still && rec.has_value() && rec->controllerAddr) {
            uintptr_t pawnAddr = 0;
            mem::safeRead(rec->controllerAddr + ETUM::g_cfg.offsets.ctrl_Pawn, pawnAddr);
            std::string applyError;
            if (pawnAddr && ETUM::companion::ApplyColorsToLivePawn(pawnAddr, *still, applyError))
                ETUM::companion::SkinAnimatorNoteApplied(sess->steamId64, pawnAddr);
        }
    }
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

void CompanionTcpServer::handleBuyCustomSkinSlot(std::shared_ptr<CompanionSession> sess, const std::string& reqId)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    const auto& cfg = ETUM::companion::g_companionCfg;
    if (!cfg.customSkinsEnabled) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CUSTOM_SKINS_DISABLED\"}");
        return;
    }

    auto state = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64);
    if (!state.customSkinsUnlocked) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CUSTOM_SKINS_NOT_UNLOCKED\"}");
        return;
    }

    // Ceiling check BEFORE spending — same "never take the points if the
    // purchase would be refused anyway" reasoning as handleBuyStorageSlot.
    if (state.customSlots.size() >= cfg.customSkinMaxSlots) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"MAX_SLOTS_REACHED\"}");
        return;
    }

    int64_t newBalance = 0;
    if (!SpendPoints(sess->steamId64, cfg.customSkinExtraSlotPointsCost, "custom_skin_extra_slot", newBalance)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"INSUFFICIENT_POINTS\",\"data\":{"
            "\"points\":" + std::to_string(newBalance) + ","
            "\"cost\":" + std::to_string(cfg.customSkinExtraSlotPointsCost) + "}}");
        return;
    }

    ETUM::companion::g_playerSkins.BuyExtraSlot(sess->steamId64);
    size_t totalAfter = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64).customSlots.size();

    LOG_BASIC("[Companion][PointShop] %ls bought an extra custom skin slot for %lld points -> balance %lld, %zu slot(s) total",
        sess->steamId64.c_str(), (long long)cfg.customSkinExtraSlotPointsCost, (long long)newBalance, totalAfter);

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"points\":" + std::to_string(newBalance) + ","
        "\"totalCustomSlots\":" + std::to_string(totalAfter) + "}}");
}

void CompanionTcpServer::handleClearCustomSkin(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    int32_t slotIndex)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    auto state = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64);
    if (slotIndex < 0 || (size_t)slotIndex >= state.customSlots.size()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SLOT_OUT_OF_RANGE\"}");
        return;
    }

    ETUM::companion::g_playerSkins.ClearCustomSlot(sess->steamId64, slotIndex);

    // Deliberately NOT clearing PlayerSkinsState::activeSkin here even if
    // it currently points at this exact slot — a cleared slot just has
    // nothing left to re-apply (CheckAutoReapplyForPlayer's own "found"
    // check already handles that silently), and leaving the reference in
    // place means saving something new into this same slot later
    // immediately becomes re-appliable again without the player having to
    // hit Apply manually first. Simpler than tracking "was this the
    // active slot" here just to unset one flag that self-heals anyway.
    LOG_BASIC("[Companion][PointShop] %ls cleared custom skin slot %d", sess->steamId64.c_str(), slotIndex);

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

void CompanionTcpServer::handleSetSkinReapplyPrefs(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    bool onLogin, bool onRespawn)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    ETUM::companion::g_playerSkins.SetReapplyPrefs(sess->steamId64, onLogin, onRespawn);
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

// A single toggle handler (wants=true for JOIN_GROUP_CHANNEL, false for
// LEAVE_GROUP_CHANNEL) rather than two near-identical functions — both
// commands dispatch here with a different literal, see the command
// switch below.
void CompanionTcpServer::handleSetWantsGroupChannel(std::shared_ptr<CompanionSession> sess,
    const std::string& reqId, bool wants)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    ETUM::group_channel_prefs::SetWantsGroupChannel(sess->steamId64, wants);
    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}

void CompanionTcpServer::handleSaveCustomSkin(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    int32_t slotIndex, const std::string& colorsJson, bool hasAnimation, const std::string& animationJson)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    const auto& cfg = ETUM::companion::g_companionCfg;
    if (!cfg.customSkinsEnabled) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CUSTOM_SKINS_DISABLED\"}");
        return;
    }

    auto state = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64);
    if (!state.customSkinsUnlocked) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CUSTOM_SKINS_NOT_UNLOCKED\"}");
        return;
    }
    if (slotIndex < 0 || (size_t)slotIndex >= state.customSlots.size()) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"SLOT_OUT_OF_RANGE\"}");
        return;
    }

    ETUM::companion::SkinColors colors;
    if (!ETUM::companion::ParseSkinColorsJson(colorsJson, colors)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }

    // Optional per-field animation for this slot, sent as a JSON string field (flat protocol).
    // Absent = leave the slot's animation as it is; "" or "{}" = remove it; otherwise it needs the animated
    // unlock (admins are exempt) and is held to this player's colour limit (default 5 each, admins unlimited).
    ETUM::companion::SkinAnimation animation;
    const ETUM::companion::SkinAnimation* animPtr = nullptr;
    if (hasAnimation) {
        if (animationJson.empty() || animationJson == "{}") {
            animPtr = &animation;   // empty -> clears
        } else {
            if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::AnimatedSkins)) {
                enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"ANIMATED_SKINS_DISABLED\"}");
                return;
            }
            if (!ETUM::companion::HasAnimatedSkinsAccess(sess->steamId64, state)) {
                enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"ANIMATED_SKINS_NOT_UNLOCKED\"}");
                return;
            }
            std::string animErr;
            if (!ETUM::companion::ParseSkinAnimationJson(animationJson, ETUM::companion::MaxAnimationColorsFor(sess->steamId64), animation, animErr)) {
                enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + animErr + "\"}");
                return;
            }
            animPtr = &animation;
        }
    }

    // The still colours of an animated field are its animation's FIRST colour, so the share
    // code (which carries the still colours) must be made from those, not from what the editor happened to send.
    {
        const ETUM::companion::SkinAnimation* effective = animPtr;
        if (!effective && slotIndex >= 0 && (size_t)slotIndex < state.customSlots.size())
            effective = &state.customSlots[slotIndex].animation;
        if (effective) ETUM::companion::ApplyAnimationStillColors(colors, *effective);
    }

    std::string shareCode = ETUM::companion::GenerateShareCode(colors);
    ETUM::companion::g_playerSkins.SaveCustomSlot(sess->steamId64, slotIndex, colors, shareCode, animPtr);

    LOG_BASIC("[Companion][PointShop] %ls saved custom skin slot %d",
        sess->steamId64.c_str(), slotIndex);

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{"
        "\"shareCode\":\"" + shareCode + "\"}}");
}

void CompanionTcpServer::handleApplySkin(std::shared_ptr<CompanionSession> sess, const std::string& reqId,
    const std::string& skinType, const std::string& presetId, int32_t slotIndex)
{
    if (!sess->authenticated) { rejectUnauthenticated(sess, reqId); return; }

    const auto& cfg = ETUM::companion::g_companionCfg;

    // Same PLAYER_OFFLINE / NO_ACTIVE_DINO precondition split as
    // handleStoreDino — see that handler's own comment on why these are
    // reported separately rather than one generic "can't do that" error.
    auto rec = ETUM::g_presence.findBySteamId(sess->steamId64);
    if (!rec.has_value() || !rec->controllerAddr) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PLAYER_OFFLINE\"}");
        return;
    }
    uintptr_t controllerAddr = rec->controllerAddr;
    uintptr_t pawnAddr = 0;
    mem::safeRead(controllerAddr + ETUM::g_cfg.offsets.ctrl_Pawn, pawnAddr);
    if (!pawnAddr) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NO_ACTIVE_DINO\"}");
        return;
    }

    ETUM::companion::SkinColors colors;

    if (skinType == "custom") {
        if (!cfg.customSkinsEnabled) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CUSTOM_SKINS_DISABLED\"}");
            return;
        }
        auto state = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64);
        if (!state.customSkinsUnlocked) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"CUSTOM_SKINS_NOT_UNLOCKED\"}");
            return;
        }
        if (slotIndex < 0 || (size_t)slotIndex >= state.customSlots.size() || !state.customSlots[slotIndex].saved) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_OWNED\"}");
            return;
        }
        colors = state.customSlots[slotIndex].colors;
    } else if (skinType == "preset") {
        auto preset = ETUM::companion::g_skinPresets.FindByFileName(presetId);
        if (!preset.has_value()) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"PRESET_NOT_FOUND\"}");
            return;
        }
        auto state = ETUM::companion::g_playerSkins.GetOrLoad(sess->steamId64);
        if (std::find(state.ownedPresetFileNames.begin(), state.ownedPresetFileNames.end(), presetId)
            == state.ownedPresetFileNames.end()) {
            enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"NOT_OWNED\"}");
            return;
        }
        colors = preset->colors;
    } else {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"BAD_REQUEST\"}");
        return;
    }

    std::string applyError;
    if (!ETUM::companion::ApplyColorsToLivePawn(pawnAddr, colors, applyError)) {
        enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"" + applyError + "\"}");
        return;
    }

    LOG_BASIC("[Companion][PointShop] %ls applied a %s skin to their live dino",
        sess->steamId64.c_str(), skinType.c_str());

    // track this as the player's "active skin" for
    // CheckAutoReapplyForPlayer, unconditionally (independent of whether
    // either reapply toggle is currently on — see PlayerSkinsState::
    // activeSkin's own comment).
    ETUM::companion::ActiveSkinRef activeRef;
    activeRef.hasActive = true;
    activeRef.type = skinType;
    if (skinType == "preset") activeRef.presetId = presetId;
    else activeRef.slotIndex = slotIndex;
    ETUM::companion::g_playerSkins.SetActiveSkin(sess->steamId64, activeRef);
    ETUM::companion::SkinAnimatorNoteApplied(sess->steamId64, pawnAddr);   // this pawn carries it now

    enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":true,\"data\":{}}");
}


// ── Dispatch ────────────────────────────────────────────────────────────────

void CompanionTcpServer::dispatchLine(std::shared_ptr<CompanionSession> sess, const std::string& line)
{
    sess->lastActivityMs = GetTickCount64();
    if (line.empty()) return;

    json::FlatObject obj;
    if (!json::ParseFlatObject(line, obj)) {
        // Length and a short prefix, so a recurring malformed line can
        // actually be identified rather than only counted. Capped at 60
        // characters deliberately: every command puts "cmd" near the front,
        // so that is enough to name the culprit, while AUTH's credential
        // hashes sit far enough in to stay out of the log.
        //
        // Worth knowing when reading these: json::ParseFlatObject cannot
        // descend into nested objects or arrays, so a command that gains a
        // nested payload will start showing up here rather than failing
        // with a clear error.
        LOG_DIAG("[Companion][%s] malformed NDJSON line — dropping (len=%zu, starts: %.60s)",
            sess->peerIp.c_str(), line.size(), line.c_str());
        return; // Malformed — no response, matches "nothing happens client-side"
    }

    std::string cmd   = json::GetString(obj, "cmd");
    std::string reqId = json::GetString(obj, "reqId");

    if (cmd.empty()) return;

    // ── rate limiting — applies to EVERY command, pre- and post-auth ──
    std::string sessKey = sessionKeyFor(*sess);
    bool exemptAdmin = sess->authenticated && sess->isAdmin;
    if (!g_companionRateLimiter.AllowRequest(sessKey, exemptAdmin,
            g_companionCfg.nonAdminMaxRequestsPerSec, g_companionCfg.nonAdminMaxInFlightRequests)) {
        LOG_DIAG("[Companion][%s] request rate-limited (cmd=%s) — dropping", sess->peerIp.c_str(), cmd.c_str());
        return; // silently dropped, no distinguishing response
    }

    g_companionRateLimiter.BeginInFlight(sessKey);

    // Feature-gate commands whose subsystem has an
    // entry in the registry but nowhere that actually checks IsEnabled()
    // for it — one lookup here covers every command for a feature, rather
    // than repeating the check inside each of that feature's (sometimes
    // many) individual handlers, so a future new command for an
    // already-gated feature is covered automatically just by being added
    // to this table.
    //
    // Most commands list ONE feature — for those, mod_features.cpp's
    // dependency cascade already means checking that one feature reflects
    // its roots too (e.g. ContentCreators already requires Points as a
    // dependency edge, so a ContentCreators-only command doesn't also need
    // an explicit Points check here). A command lists MORE than one only
    // where two features that do NOT have a dependency edge between them
    // (per DependencyTable(), mod_features.cpp) both genuinely have to be
    // on — e.g. BUY_STORAGE_SLOT needs PointShop (spending) AND
    // DinoStorage (what's being bought), and neither is a dependency of
    // the other. As specified: either listed feature being
    // off blocks the command.
    {
        using namespace ETUM::features;
        static const std::unordered_map<std::string, std::vector<FeatureId>> kCommandFeatures = {
            { "LIST_MY_STORED_DINOS",      { FeatureId::DinoStorage } },
            { "STORE_DINO",                { FeatureId::DinoStorage } },
            { "STORE_AND_LOAD_DINO",       { FeatureId::DinoStorage } },
            { "LOAD_STORED_DINO",          { FeatureId::DinoStorage } },
            { "RENAME_STORED_DINO",        { FeatureId::DinoStorage } },
            { "GET_MY_STORED_DINO_DETAIL", { FeatureId::DinoStorage } },
            { "DELETE_STORED_DINO",        { FeatureId::DinoStorage } },
            // PointShopStorageSlot, not the generic PointShop —
            // the project's own request for a sub-toggle per purchasable
            // thing. PointShopStorageSlot already requires PointShop via
            // its own dependency edge (mod_features.cpp), so listing both
            // here would be redundant.
            { "BUY_STORAGE_SLOT",          { FeatureId::DinoStorage, FeatureId::PointShopStorageSlot } },

            { "ADMIN_RESTORE_DINO",           { FeatureId::DinoRestore } },
            { "ADMIN_LIST_RESTORABLE_DINOS",  { FeatureId::DinoRestore } },
            { "ADMIN_LIST_DINO_SNAPSHOTS",    { FeatureId::DinoRestore } },
            { "ADMIN_GET_DINO_SNAPSHOT",      { FeatureId::DinoRestore } },
            // As specified: dino creation
            // is gated exactly like dino restore, no toggle of its own.
            { "ADMIN_CREATE_DINO",            { FeatureId::DinoRestore } },

            // [Correction] Dino snapshots are the root of restores and
            // every other dino-data feature — these all read data that
            // only exists because SnapshotCapture produced it (dead-dino
            // records, the live-dino view, mutation names), so they're
            // gated on SnapshotCapture, not DinoRestore/DinoStorage.
            { "LIST_MY_DEAD_DINOS",             { FeatureId::SnapshotCapture } },
            { "RENAME_DEAD_DINO",               { FeatureId::SnapshotCapture } },
            { "SET_DEAD_DINO_FAVORITE",         { FeatureId::SnapshotCapture } },
            { "GET_MY_DEAD_DINO_DETAIL",        { FeatureId::SnapshotCapture } },
            { "GET_MY_LIVE_DINO",               { FeatureId::SnapshotCapture } },
            { "LIST_KNOWN_MUTATION_NAMES",      { FeatureId::SnapshotCapture } },
            { "ADMIN_LIST_KNOWN_MUTATION_NAMES", { FeatureId::SnapshotCapture } },

            // Points ledger itself — viewing/admin-adjusting, not spending
            // (spending is PointShop, below), so PointShop being off
            // shouldn't block these.
            { "GET_MY_POINTS_HISTORY", { FeatureId::Points } },
            { "ADMIN_ADJUST_POINTS",   { FeatureId::Points } },

            // ContentCreators already requires Points via its own
            // dependency edge (mod_features.cpp) — no separate Points
            // check needed for any of these.
            { "LIST_AFFILIATES",        { FeatureId::ContentCreators } },
            { "GET_MY_CREATOR_STATS",   { FeatureId::ContentCreators } },
            { "ADMIN_LIST_AFFILIATES",  { FeatureId::ContentCreators } },
            // Meaningless without a MySQL side to move to/from.
            { "ADMIN_LIST_DATA_GROUPS",       { FeatureId::MySQLMirroring } },
            { "ADMIN_TRANSFER_DATA_GROUP",    { FeatureId::MySQLMirroring } },
            { "ADMIN_CONFIRM_DELETE_SOURCE",  { FeatureId::MySQLMirroring } },
            { "ADMIN_CREATE_AFFILIATE", { FeatureId::ContentCreators } },
            { "ADMIN_UPDATE_AFFILIATE", { FeatureId::ContentCreators } },
            { "ADMIN_DELETE_AFFILIATE", { FeatureId::ContentCreators } },
            { "GET_MY_AFFILIATE",       { FeatureId::ContentCreators } },
            { "UPDATE_MY_AFFILIATE",    { FeatureId::ContentCreators } },
            // Watch-time tracking is fundamentally a ContentCreators
            // mechanic (the "roster and watch-time accrual" ContentCreators'
            // own enum comment describes), even though it also feeds Points
            // accrual — again covered by ContentCreators' own dependency on
            // Points.
            { "WATCH_HEARTBEAT", { FeatureId::ContentCreators } },

            // Grants a CREATOR's skin — ContentCreators and Skins are
            // separate branches with no edge between them, so this
            // genuinely needs both.
            { "ADMIN_GRANT_CREATOR_SKIN", { FeatureId::ContentCreators, FeatureId::Skins } },

            // Skins: viewing/applying/managing presets, not purchasing —
            // PointShop isn't involved.
            { "LIST_SKIN_PRESETS",       { FeatureId::Skins } },
            { "GET_MY_SKINS",            { FeatureId::Skins } },
            { "CLEAR_CUSTOM_SKIN",       { FeatureId::Skins } },
            { "SET_SKIN_REAPPLY_PREFS",  { FeatureId::Skins } },
            // the unlock is a purchase (PointShop spends), the toggle is not.
            { "UNLOCK_ANIMATED_SKINS",   { FeatureId::AnimatedSkins, FeatureId::PointShop } },
            { "SET_ANIMATION_ENABLED",   { FeatureId::AnimatedSkins } },
            { "SAVE_CUSTOM_SKIN",        { FeatureId::Skins } },
            { "APPLY_SKIN",              { FeatureId::Skins } },
            { "ADMIN_CREATE_SKIN_PRESET", { FeatureId::Skins } },
            { "ADMIN_UPDATE_SKIN_PRESET", { FeatureId::Skins } },
            { "ADMIN_DELETE_SKIN_PRESET", { FeatureId::Skins } },
            { "ADMIN_LIST_SKIN_PRESETS",  { FeatureId::Skins } },
            { "ADMIN_UPLOAD_SKIN_IMAGE_CHUNK", { FeatureId::Skins } },   // [Self-hosting]
            { "GET_SKIN_IMAGE",           { FeatureId::Skins } },        // [Self-hosting]

            // Skins purchases — Skins (what's being bought/unlocked) and
            // PointShop (spending) are separate branches, so both.
            // Skins purchases — split to the project's own
            // named sub-toggles: UNLOCK_CUSTOM_SKINS and BUY_CUSTOM_SKIN_SLOT
            // are both "custom skins" purchases in the project's own
            // 3-item list (storage slots / custom skins / skin presets),
            // so both map to PointShopCustomSkinSlot. Each sub-toggle
            // already requires PointShop via its own dependency edge.
            { "BUY_SKIN_PRESET",      { FeatureId::Skins, FeatureId::PointShopSkinPreset } },
            { "UNLOCK_CUSTOM_SKINS",  { FeatureId::Skins, FeatureId::PointShopCustomSkinSlot } },
            { "BUY_CUSTOM_SKIN_SLOT", { FeatureId::Skins, FeatureId::PointShopCustomSkinSlot } },

            // ── Previously-unwired features ──────────────
            { "ADMIN_SET_CUSTOM_ZONES", { FeatureId::CustomPrimeCondition } },
            { "GET_MAP_ZONES",    { FeatureId::MapZones } },
            { "GET_MAP_HEATMAP",  { FeatureId::MapHeatmap } },
            { "SET_PARTY_CODE",   { FeatureId::MapParty } },
            { "CLEAR_PARTY_CODE", { FeatureId::MapParty } },
            { "ADD_WAYPOINT",         { FeatureId::Waypoints } },
            { "SET_WAYPOINT_SHARED",  { FeatureId::Waypoints } },
            { "DELETE_WAYPOINT",      { FeatureId::Waypoints } },
            { "GET_WAYPOINTS",        { FeatureId::Waypoints } },
            // As specified: KillFeed only gates the
            // admin query/leaderboard side — death RECORDING (mod_hooks.cpp,
            // mod_dino_restore.cpp, mod_heartbeat.cpp) is deliberately left
            // untouched regardless of this toggle.
            { "ADMIN_QUERY_KILLFEED", { FeatureId::KillFeed } },
            // As specified: RCON only gates the
            // companion app's own RCON section — the 8 commands below.
            // mod_main.cpp's g_rconClient.Reload() calls were checked and
            // deliberately left ungated: Reload() only re-reads Game.ini's
            // RCON port/password into memory, no network connection or
            // command is sent until one of these commands (or the ban
            // system's own kick-on-ban, which per the project's own
            // instruction stays gated only by ITS OWN feature) actually
            // runs — so there's nothing to gate there. Anything else that
            // happens to use the RCON client internally as an
            // implementation detail (e.g. that same kick-on-ban) stays
            // controlled by its own feature only, and simply fails
            // gracefully if RCON isn't actually usable.
            { "ADMIN_RCON_GET_PLAYERLIST", { FeatureId::RCON } },
            { "ADMIN_RCON_KICK_PLAYER",    { FeatureId::RCON } },
            { "ADMIN_RCON_BAN_PLAYER",     { FeatureId::RCON } },
            { "ADMIN_RCON_UNBAN_PLAYER",   { FeatureId::RCON } },
            { "ADMIN_RCON_LIST_BANS",      { FeatureId::RCON } },
            { "ADMIN_RCON_ANNOUNCE",       { FeatureId::RCON } },
            { "ADMIN_RCON_DM",             { FeatureId::RCON } },
            { "ADMIN_RCON_EXEC",           { FeatureId::RCON } },
        };
        auto it = kCommandFeatures.find(cmd);
        if (it != kCommandFeatures.end()) {
            for (FeatureId feat : it->second) {
                if (g_features.IsEnabled(feat)) continue;
                LOG_DIAG("[Companion][%s] cmd=%s rejected — %s feature disabled",
                    sess->peerIp.c_str(), cmd.c_str(), FeatureName(feat));
                enqueueResponse(sess, "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"FEATURE_DISABLED\"}");
                return;
            }
        }
    }

    if (cmd == "AUTH") {
        handleAuth(sess, reqId,
            json::GetString(obj, "steamId"),
            json::GetString(obj, "mumbleHash"),
            json::GetString(obj, "machineHash"));
    }
    else if (cmd == "GET_MY_HASH") {
        handleGetMyHash(sess, reqId, json::GetString(obj, "machineHash"));
    }
    else if (cmd == "HEARTBEAT") {
        handleHeartbeat(sess, reqId);
    }
    else if (cmd == "GET_SESSION_INFO") {
        handleGetSessionInfo(sess, reqId);
    }
    // ── Points and content-creator commands ────────────────────
    else if (cmd == "GET_MY_POINTS_HISTORY") {
        handleGetMyPointsHistory(sess, reqId, (int32_t)json::GetNumber(obj, "limit", 100.0));
    }
    else if (cmd == "GET_ACCOUNT_INFO") {
        handleGetAccountInfo(sess, reqId);
    }
    else if (cmd == "ADMIN_ADJUST_POINTS") {
        handleAdminAdjustPoints(sess, reqId,
            json::GetString(obj, "targetSteamId"),
            json::GetNumber(obj, "delta", 0.0),
            json::GetString(obj, "reason"));
    }
    else if (cmd == "WATCH_HEARTBEAT") {
        handleWatchHeartbeat(sess, reqId, json::GetString(obj, "creatorId"));
    }
    else if (cmd == "LIST_AFFILIATES") {
        handleListAffiliates(sess, reqId);
    }
    else if (cmd == "GET_LIVE_MAP_POSITIONS") {
        handleGetLiveMapPositions(sess, reqId, json::GetString(obj, "mode"));
    }
    else if (cmd == "SET_PARTY_CODE") {
        handleSetPartyCode(sess, reqId, json::GetString(obj, "code"));
    }
    else if (cmd == "CLEAR_PARTY_CODE") {
        handleClearPartyCode(sess, reqId);
    }
    else if (cmd == "ADD_WAYPOINT") {
        handleAddWaypoint(sess, reqId,
            json::GetString(obj, "label"),
            json::GetNumber(obj, "worldX", 0.0),
            json::GetNumber(obj, "worldY", 0.0),
            json::GetBool(obj, "shared", false));
    }
    else if (cmd == "SET_WAYPOINT_SHARED") {
        handleSetWaypointShared(sess, reqId,
            (uint64_t)json::GetNumber(obj, "id", 0.0),
            json::GetBool(obj, "shared", false));
    }
    else if (cmd == "DELETE_WAYPOINT") {
        handleDeleteWaypoint(sess, reqId, (uint64_t)json::GetNumber(obj, "id", 0.0));
    }
    else if (cmd == "GET_WAYPOINTS") {
        handleGetWaypoints(sess, reqId);
    }
    else if (cmd == "GET_MAP_ZONES") {
        handleGetMapZones(sess, reqId);
    }
    else if (cmd == "ADMIN_SET_CUSTOM_ZONES") {
        handleAdminSetCustomZones(sess, reqId, json::GetString(obj, "zones"), (int)json::GetNumber(obj, "required", 0.0));
    }
    else if (cmd == "GET_MAP_HEATMAP") {
        handleGetMapHeatmap(sess, reqId);
    }
    else if (cmd == "SET_MAP_CALIBRATION") {
        handleSetMapCalibration(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_LIST_PLAYERS") {
        handleAdminListPlayers(sess, reqId);
    }
    else if (cmd == "GET_MY_CREATOR_STATS") {
        handleGetMyCreatorStats(sess, reqId);
    }
    else if (cmd == "ADMIN_LIST_AFFILIATES") {
        handleAdminListAffiliates(sess, reqId);
    }
    else if (cmd == "ADMIN_LIST_DATA_GROUPS") {
        handleAdminListDataGroups(sess, reqId);
    }
    else if (cmd == "ADMIN_TRANSFER_DATA_GROUP") {
        handleAdminTransferDataGroup(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_CONFIRM_DELETE_SOURCE") {
        handleAdminConfirmDeleteSource(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_CREATE_AFFILIATE") {
        handleAdminCreateAffiliate(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_CREATE_DINO") {
        handleAdminCreateDino(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_GRANT") {
        handleAdminGrant(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_MASS_GRANT_PREVIEW") {
        handleAdminMassGrantPreview(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_MASS_GRANT_COMMIT") {
        handleAdminMassGrantCommit(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_UPLOAD_SKIN_IMAGE_CHUNK") {
        handleAdminUploadSkinImageChunk(sess, reqId, obj);
    }
    else if (cmd == "GET_SKIN_IMAGE") {
        handleGetSkinImage(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_CREATE_SKIN_PRESET") {
        handleAdminCreateSkinPreset(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_UPDATE_SKIN_PRESET") {
        handleAdminUpdateSkinPreset(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_DELETE_SKIN_PRESET") {
        handleAdminDeleteSkinPreset(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_UPDATE_AFFILIATE") {
        handleAdminUpdateAffiliate(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_DELETE_AFFILIATE") {
        handleAdminDeleteAffiliate(sess, reqId, json::GetString(obj, "fileName"),
            json::GetBool(obj, "preserveSkin", false));
    }
    else if (cmd == "GET_MY_AFFILIATE") {
        handleGetMyAffiliate(sess, reqId);
    }
    else if (cmd == "UPDATE_MY_AFFILIATE") {
        handleUpdateMyAffiliate(sess, reqId, obj);
    }
    // ── RCON admin panel ───────────────────────────────────
    else if (cmd == "ADMIN_RCON_GET_PLAYERLIST") {
        handleAdminRconGetPlayerList(sess, reqId);
    }
    else if (cmd == "ADMIN_RCON_KICK_PLAYER") {
        handleAdminRconKickPlayer(sess, reqId,
            json::GetString(obj, "targetSteamId"),
            json::GetString(obj, "reason"));
    }
    else if (cmd == "ADMIN_RCON_BAN_PLAYER") {
        handleAdminRconBanPlayer(sess, reqId,
            json::GetString(obj, "targetSteamId"),
            json::GetString(obj, "reason"),
            json::GetNumber(obj, "durationMinutes", 0.0));
    }
    else if (cmd == "ADMIN_RCON_UNBAN_PLAYER") {
        handleAdminRconUnbanPlayer(sess, reqId, json::GetString(obj, "targetSteamId"));
    }
    else if (cmd == "ADMIN_RCON_LIST_BANS") {
        handleAdminRconListBans(sess, reqId);
    }
    else if (cmd == "ADMIN_RCON_ANNOUNCE") {
        handleAdminRconAnnounce(sess, reqId, json::GetString(obj, "message"));
    }
    else if (cmd == "ADMIN_RCON_DM") {
        handleAdminRconDirectMessage(sess, reqId,
            json::GetString(obj, "targetSteamId"),
            json::GetString(obj, "message"));
    }
    else if (cmd == "ADMIN_RCON_EXEC") {
        handleAdminRconExec(sess, reqId,
            json::GetNumber(obj, "opcode", -1.0),
            json::GetString(obj, "args"));
    }
    else if (cmd == "ADMIN_LIST_RESTORABLE_DINOS") {
        handleAdminListRestorableDinos(sess, reqId, json::GetString(obj, "targetSteamId"));
    }
    else if (cmd == "ADMIN_LIST_DINO_SNAPSHOTS") {
        handleAdminListDinoSnapshots(sess, reqId,
            json::GetString(obj, "targetSteamId"),
            json::GetString(obj, "category"),
            json::GetString(obj, "baseName"));
    }
    else if (cmd == "ADMIN_GET_DINO_SNAPSHOT") {
        handleAdminGetDinoSnapshot(sess, reqId,
            json::GetString(obj, "targetSteamId"),
            json::GetString(obj, "category"),
            json::GetString(obj, "baseName"),
            json::GetString(obj, "timestampMs"));
    }
    else if (cmd == "ADMIN_LIST_KNOWN_MUTATION_NAMES") {
        handleAdminListKnownMutationNames(sess, reqId);
    }
    else if (cmd == "ADMIN_RESTORE_DINO") {
        handleAdminRestoreDino(sess, reqId,
            json::GetString(obj, "targetSteamId"),
            json::GetString(obj, "category"),
            json::GetString(obj, "baseName"),
            json::GetString(obj, "timestampMs"),
            json::GetString(obj, "snapshotJson"));
    }
    else if (cmd == "ADMIN_GRANT_CREATOR_SKIN") {
        handleAdminGrantCreatorSkin(sess, reqId, obj);
    }
    else if (cmd == "ADMIN_LIST_SKIN_PRESETS") {
        handleAdminListSkinPresets(sess, reqId);
    }
    else if (cmd == "ADMIN_QUERY_KILLFEED") {
        handleAdminQueryKillfeed(sess, reqId,
            json::GetString(obj, "targetSteamId"),
            json::GetString(obj, "role"),
            (int32_t)json::GetNumber(obj, "limit", 100.0));
    }
    else if (cmd == "LIST_MY_DEAD_DINOS") {
        handleListMyDeadDinos(sess, reqId);
    }
    else if (cmd == "RENAME_DEAD_DINO") {
        handleRenameDeadDino(sess, reqId,
            json::GetString(obj, "baseName"),
            json::GetString(obj, "customName"));
    }
    else if (cmd == "SET_DEAD_DINO_FAVORITE") {
        handleSetDeadDinoFavorite(sess, reqId,
            json::GetString(obj, "baseName"),
            json::GetBool(obj, "favorited", false));
    }
    else if (cmd == "GET_MY_DEAD_DINO_DETAIL") {
        handleGetMyDeadDinoDetail(sess, reqId, json::GetString(obj, "baseName"));
    }
    else if (cmd == "GET_MY_LIVE_DINO") {
        handleGetMyLiveDinoDetail(sess, reqId);
    }
    else if (cmd == "LIST_KNOWN_MUTATION_NAMES") {
        handleListKnownMutationNamesSelf(sess, reqId);
    }
    else if (cmd == "LIST_MY_STORED_DINOS") {
        handleListMyStoredDinos(sess, reqId);
    }
    else if (cmd == "STORE_DINO") {
        handleStoreDino(sess, reqId);
    }
    else if (cmd == "STORE_AND_LOAD_DINO") {
        handleStoreAndLoadDino(sess, reqId, json::GetString(obj, "baseName"));
    }
    else if (cmd == "LOAD_STORED_DINO") {
        handleLoadStoredDino(sess, reqId, json::GetString(obj, "baseName"));
    }
    else if (cmd == "RENAME_STORED_DINO") {
        handleRenameStoredDino(sess, reqId,
            json::GetString(obj, "baseName"),
            json::GetString(obj, "customName"));
    }
    else if (cmd == "GET_MY_STORED_DINO_DETAIL") {
        handleGetMyStoredDinoDetail(sess, reqId, json::GetString(obj, "baseName"));
    }
    else if (cmd == "DELETE_STORED_DINO") {
        handleDeleteStoredDino(sess, reqId, json::GetString(obj, "baseName"));
    }
    // ── Point Shop ───────────────────────────────────────────────────────
    else if (cmd == "BUY_STORAGE_SLOT") {
        handleBuyStorageSlot(sess, reqId);
    }
    // ── Point Shop Skins ─────────────────────────────────────────────────
    else if (cmd == "LIST_SKIN_PRESETS") {
        handleListSkinPresets(sess, reqId);
    }
    else if (cmd == "GET_MY_SKINS") {
        handleGetMySkins(sess, reqId);
    }
    else if (cmd == "BUY_SKIN_PRESET") {
        handleBuySkinPreset(sess, reqId, json::GetString(obj, "presetId"));
    }
    else if (cmd == "UNLOCK_CUSTOM_SKINS") {
        handleUnlockCustomSkins(sess, reqId);
    }
    else if (cmd == "BUY_CUSTOM_SKIN_SLOT") {
        handleBuyCustomSkinSlot(sess, reqId);
    }
    else if (cmd == "UNLOCK_ANIMATED_SKINS") {
        handleUnlockAnimatedSkins(sess, reqId);
    }
    else if (cmd == "SET_ANIMATION_ENABLED") {
        handleSetAnimationEnabled(sess, reqId, json::GetBool(obj, "enabled", true));
    }
    else if (cmd == "CLEAR_CUSTOM_SKIN") {
        handleClearCustomSkin(sess, reqId, (int32_t)json::GetNumber(obj, "slotIndex", -1));
    }
    else if (cmd == "SET_SKIN_REAPPLY_PREFS") {
        handleSetSkinReapplyPrefs(sess, reqId, json::GetBool(obj, "reapplyOnLogin", false),
            json::GetBool(obj, "reapplyOnRespawn", false));
    }
    else if (cmd == "JOIN_GROUP_CHANNEL") {
        handleSetWantsGroupChannel(sess, reqId, true);
    }
    else if (cmd == "LEAVE_GROUP_CHANNEL") {
        handleSetWantsGroupChannel(sess, reqId, false);
    }
    else if (cmd == "SAVE_CUSTOM_SKIN") {
        handleSaveCustomSkin(sess, reqId, (int32_t)json::GetNumber(obj, "slotIndex", -1), json::GetString(obj, "colorsJson"),
            json::Has(obj, "animationJson"), json::GetString(obj, "animationJson"));
    }
    else if (cmd == "APPLY_SKIN") {
        handleApplySkin(sess, reqId, json::GetString(obj, "skinType"), json::GetString(obj, "presetId"),
            (int32_t)json::GetNumber(obj, "slotIndex", -1));
    }
    else {
        LOG_DIAG("[Companion][%s] unknown cmd '%s'", sess->peerIp.c_str(), cmd.c_str());
        if (sess->authenticated) {
            std::string resp = "{\"reqId\":\"" + json::JsonEscape(reqId) + "\",\"ok\":false,\"error\":\"UNKNOWN_CMD\"}";
            enqueueResponse(sess, resp);
        }
        else {
            rejectUnauthenticated(sess, reqId);
        }
    }

    g_companionRateLimiter.EndInFlight(sessKey);
}

// ── Recv thread ─────────────────────────────────────────────────────────────

void CompanionTcpServer::recvThread(std::shared_ptr<CompanionSession> sess)
{
    std::vector<char> rawBuf(8192);
    while (m_running.load(std::memory_order_relaxed))
    {
        int rc = ::recv(sess->sock, rawBuf.data(), (int)rawBuf.size() - 1, 0);
        if (rc <= 0) {
            if (rc == 0)
                LOG_DIAG("[Companion][%s] connection closed by client", sess->peerIp.c_str());
            else
                LOG_DIAG("[Companion][%s] recv() error %d", sess->peerIp.c_str(), WSAGetLastError());
            break;
        }
        rawBuf[rc] = '\0';
        sess->recvBuf.append(rawBuf.data(), (size_t)rc);

        if ((int)sess->recvBuf.size() > g_companionCfg.maxLineBytes * 4) {
            LOG_WARN("[Companion][%s] recv buffer grossly oversized — discarding", sess->peerIp.c_str());
            sess->recvBuf.clear();
            continue;
        }

        size_t pos;
        while ((pos = sess->recvBuf.find('\n')) != std::string::npos)
        {
            std::string line = sess->recvBuf.substr(0, pos);
            sess->recvBuf.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();

            if ((int)line.size() > g_companionCfg.maxLineBytes) {
                LOG_WARN("[Companion][%s] single line exceeded max_line_bytes=%d — dropping",
                    sess->peerIp.c_str(), g_companionCfg.maxLineBytes);
                continue;
            }
            dispatchLine(sess, line);
        }
    }

    sess->sendRunning.store(false, std::memory_order_release);
    sess->sendCv.notify_all();
    if (sess->sendThread.joinable()) sess->sendThread.join();

    std::string key = sessionKeyFor(*sess);
    g_companionRateLimiter.RemoveSession(key);
    closeSession(key, "recv thread exiting");
}

void CompanionTcpServer::closeSession(const std::string& key, const char* reason)
{
    std::shared_ptr<CompanionSession> sess;
    {
        std::unique_lock<std::shared_mutex> wl(m_sessionsMtx);
        auto it = m_sessions.find(key);
        if (it == m_sessions.end()) return;
        sess = it->second;
        m_sessions.erase(it);
    }
    ::closesocket(sess->sock);
    sess->sock = INVALID_SOCKET;
    LOG_DIAG("[Companion][%s] session closed: %s", sess->peerIp.c_str(), reason);
}

// ── Accept thread ───────────────────────────────────────────────────────────

void CompanionTcpServer::acceptThread()
{
    LOG_DIAG("[Companion] Listening (max %d connections)", m_maxConns);

    while (m_running.load(std::memory_order_relaxed))
    {
        sockaddr_in clientAddr{};
        int addrLen = (int)sizeof(clientAddr);
        SOCKET clientSock = ::accept(m_listenSock, reinterpret_cast<sockaddr*>(&clientAddr), &addrLen);
        if (clientSock == INVALID_SOCKET) {
            if (m_running.load()) {
                int err = WSAGetLastError();
                if (err != WSAEINTR) LOG_WARN("[Companion] accept() error %d", err);
            }
            continue;
        }

        char ipBuf[INET_ADDRSTRLEN] = "unknown";
        inet_ntop(AF_INET, &clientAddr.sin_addr, ipBuf, sizeof(ipBuf));
        std::string peerIp = ipBuf;

        {
            std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
            if ((int)m_sessions.size() >= m_maxConns) {
                LOG_WARN("[Companion] Max connections (%d) reached — rejecting %s", m_maxConns, peerIp.c_str());
                ::closesocket(clientSock);
                continue;
            }
        }

        auto sess            = std::make_shared<CompanionSession>();
        sess->sock           = clientSock;
        sess->peerIp         = peerIp;
        sess->lastActivityMs = GetTickCount64();

        std::string key = MakeSessionKey(peerIp, clientSock);

        sess->sendRunning.store(true, std::memory_order_release);
        sess->sendThread = std::thread(&CompanionTcpServer::sendThreadFunc, this, sess);

        {
            std::unique_lock<std::shared_mutex> wl(m_sessionsMtx);
            m_sessions[key] = sess;
        }

        std::thread recvT(&CompanionTcpServer::recvThread, this, sess);
        recvT.detach();

        LOG_DIAG("[Companion] Client connected: %s (total: %zu)", peerIp.c_str(), m_sessions.size());
    }
}

void CompanionTcpServer::sweepThread()
{
    while (m_running.load(std::memory_order_relaxed))
    {
        std::this_thread::sleep_for(std::chrono::seconds(10));

        uint64_t now   = GetTickCount64();
        uint64_t limit = (uint64_t)m_timeoutSec * 1000ULL;

        std::vector<std::string> toClose;
        {
            std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
            for (const auto& kv : m_sessions)
                if (now - kv.second->lastActivityMs > limit)
                    toClose.push_back(kv.first);
        }
        for (const auto& key : toClose) {
            LOG_DIAG("[Companion] Idle timeout: closing %s", key.c_str());
            closeSession(key, "idle timeout");
        }
    }
}

// ── Public: start / stop ─────────────────────────────────────────────────────

bool CompanionTcpServer::start(const std::string& bindAddr, uint16_t port, int maxConns, int timeoutSec)
{
    m_maxConns   = maxConns;
    m_timeoutSec = timeoutSec;

    m_listenSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listenSock == INVALID_SOCKET) {
        LOG_ERR("[Companion] socket() failed: %d", WSAGetLastError());
        return false;
    }

    int optval = 1;
    ::setsockopt(m_listenSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&optval), sizeof(optval));

    sockaddr_in srvAddr{};
    srvAddr.sin_family = AF_INET;
    srvAddr.sin_port   = htons(port);
    if (inet_pton(AF_INET, bindAddr.c_str(), &srvAddr.sin_addr) != 1)
        srvAddr.sin_addr.s_addr = INADDR_ANY;

    if (::bind(m_listenSock, reinterpret_cast<sockaddr*>(&srvAddr), (int)sizeof(srvAddr)) == SOCKET_ERROR) {
        LOG_ERR("[Companion] bind() failed on port %u: %d", port, WSAGetLastError());
        ::closesocket(m_listenSock);
        m_listenSock = INVALID_SOCKET;
        return false;
    }

    if (::listen(m_listenSock, SOMAXCONN) == SOCKET_ERROR) {
        LOG_ERR("[Companion] listen() failed: %d", WSAGetLastError());
        ::closesocket(m_listenSock);
        m_listenSock = INVALID_SOCKET;
        return false;
    }

    m_running.store(true, std::memory_order_release);
    m_acceptThread = std::thread(&CompanionTcpServer::acceptThread, this);
    m_sweepThread  = std::thread(&CompanionTcpServer::sweepThread, this);

    // Heatmap tuning comes from companion.ini. Configure rejects a first
    // threshold below 2 rather than accepting it, so no edit to that file
    // can make a lone player visible through this layer.
    ETUM::companion::g_heatmap.Configure(
        g_companionCfg.mapHeatmapThresholds,
        g_companionCfg.mapHeatmapCellSize,
        g_companionCfg.mapHeatmapStampRadius);

    // Zone state is pushed, not polled. See MapZoneTracker::StartWatch for
    // why these two kinds of data are treated differently.
    g_mapZones.StartWatch(
        [this](const std::vector<MapZone>& changed) { PushMapZoneUpdate(changed); },
        1000);

    LOG_BASIC("Companion server started on %s:%u", bindAddr.c_str(), port);
    return true;
}

void CompanionTcpServer::stop()
{
    if (!m_running.exchange(false)) return;

    if (m_listenSock != INVALID_SOCKET) {
        ::closesocket(m_listenSock);
        m_listenSock = INVALID_SOCKET;
    }

    // Stopped before the sessions are torn down: the watcher's callback
    // walks the session map, so it must not be running while that empties.
    g_mapZones.StopWatch();

    if (m_acceptThread.joinable()) m_acceptThread.join();
    if (m_sweepThread.joinable())  m_sweepThread.join();

    std::vector<std::string> keys;
    {
        std::shared_lock<std::shared_mutex> rl(m_sessionsMtx);
        for (const auto& kv : m_sessions) keys.push_back(kv.first);
    }
    for (const auto& k : keys) closeSession(k, "server shutdown");

    LOG_BASIC("Companion server stopped");
}

} // namespace ETUM::companion
