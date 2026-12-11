// ============================================================
// PURPOSE:'s group-channel automation. Creation clones the
//          admin's own Alive channel (IceClient::createChannelFromTemplate
//          — ACL + the ONE shared group-channel password, not a bare
//          addChannel) and parents under Alive's own parent, using
//          mod_ice_channel_bootstrap.h's result instead of root/no ACL.
//          Removal (IceClient::removeChannel, gated on
//          IceClient::isChannelEmpty) is unchanged. See
//          mod_ice_group_channels.h.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <mutex>

#include "mod_ice_group_channels.h"
#include "mod_ice_client.h"
#include "mod_ice_channel_bootstrap.h"
#include "mod_config.h"
#include "mod_logger.h"

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::ice::group_channels {

namespace {
    std::mutex                          s_mtx;
    // groupId -> the Mumble channel we created for it. No per-group
    // password stored here anymore (at the project's explicit
    // instruction) — every group shares ONE password
    // (mod_ice_channel_bootstrap.h's BootstrapResult::groupChannelPassword),
    // read fresh from there by GetGroupChannelPassword below rather than
    // captured per group.
    std::unordered_map<int32_t, int32_t> s_knownGroupChannels;
}

bool EnsureGroupChannelExists(int32_t groupId)
{
    // The game can
    // report a transient placeholder GroupId (observed: -1 and 1) for a
    // player in the brief window before the server has actually assigned
    // their real group. Treating either as real created a throwaway
    // channel that didn't correspond to any lasting group. groupId <= 1
    // blocks both of those plus 0 (solo, already excluded) and any other
    // non-positive placeholder in the same family — if a different
    // placeholder value turns up later, add it here too rather than
    // loosening this to something more permissive.
    if (groupId <= 1) return false;

    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (s_knownGroupChannels.count(groupId)) return true; // already known-good
    }

    if (ETUM::ice::g_iceClient.state() != ETUM::ice::IceConnState::Connected) {
        LOG_DIAG("[GroupChannels] Ice not connected — cannot create channel for group %d yet", groupId);
        return false;
    }

    auto boot = ETUM::ice::channel_bootstrap::GetLastResult();
    if (boot.aliveChannelId < 0) {
        LOG_DIAG("[GroupChannels] Alive channel not resolved yet (channel_bootstrap hasn't "
            "run successfully) — cannot create channel for group %d yet.", groupId);
        return false;
    }

    const std::string name = g_cfg.groupChannelPrefix + std::to_string(groupId);

    // Clones Alive's ACL (deny Enter to @all, allow via the password/
    // token group — see createChannelFromTemplate) using the ONE shared
    // group-channel password (boot.groupChannelPassword — resolved via
    // group_channel_password > channel_password > random, see
    // mod_ice_channel_bootstrap.cpp), and parents as Alive's sibling
    // instead of root.
    int32_t newChannelId = -1;
    std::string appliedPassword;
    if (!ETUM::ice::g_iceClient.createChannelFromTemplate(name, boot.aliveParentId,
            boot.aliveChannelId, g_cfg.aliveChannelPassword, boot.groupChannelPassword,
            newChannelId, appliedPassword)) {
        LOG_WARN("[GroupChannels] createChannelFromTemplate('%s') failed — group %d will "
            "retry next reconcile cycle.", name.c_str(), groupId);
        return false;
    }

    LOG_BASIC("[GroupChannels] Created Mumble channel '%s' (id=%d) for group %d, cloned from "
        "Alive (id=%d).", name.c_str(), newChannelId, groupId, boot.aliveChannelId);

    {
        std::lock_guard<std::mutex> lk(s_mtx);
        s_knownGroupChannels[groupId] = newChannelId;
    }
    return true;
}

bool RemoveGroupChannelIfEmpty(int32_t groupId)
{
    if (groupId <= 1) return false; // see EnsureGroupChannelExists' comment

    int32_t channelId = -1;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        auto it = s_knownGroupChannels.find(groupId);
        if (it == s_knownGroupChannels.end()) return false;
        channelId = it->second;
    }

    if (ETUM::ice::g_iceClient.state() != ETUM::ice::IceConnState::Connected) {
        LOG_DIAG("[GroupChannels] Ice not connected — cannot remove channel %d for "
            "group %d yet; will retry next reconcile cycle.", channelId, groupId);
        return false;
    }

    // The occupancy check this always needed: our "empty" here means no
    // polled player currently has this GroupId, not that Mumble agrees the
    // channel has nobody in it — a player could be sitting in it manually.
    // isChannelEmpty() calls Server::getUsers() to confirm for real before
    // anything gets torn out from under someone.
    bool empty = false;
    if (!ETUM::ice::g_iceClient.isChannelEmpty(channelId, empty)) {
        LOG_WARN("[GroupChannels] Occupancy check failed for channel %d (group %d) — "
            "leaving it in place this cycle rather than guessing.", channelId, groupId);
        return false;
    }

    if (!empty) {
        LOG_DIAG("[GroupChannels] Channel %d (group %d) has a real Mumble user in it "
            "despite the group being empty game-side — NOT removing. Will recheck "
            "next cycle.", channelId, groupId);
        return false;
    }

    if (!ETUM::ice::g_iceClient.removeChannel(channelId)) {
        LOG_WARN("[GroupChannels] removeChannel(%d) failed for group %d — will retry "
            "next reconcile cycle.", channelId, groupId);
        return false;
    }

    LOG_BASIC("[GroupChannels] Removed empty Mumble channel %d for group %d.",
        channelId, groupId);

    {
        std::lock_guard<std::mutex> lk(s_mtx);
        s_knownGroupChannels.erase(groupId);
    }
    return true;
}

bool GetGroupChannelPassword(int32_t groupId, std::string& outPassword)
{
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (!s_knownGroupChannels.count(groupId)) return false; // no known channel for this group at all
    }
    // Shared across every group (see the struct comment above) — read
    // fresh from bootstrap rather than a per-group value, so a channel
    // created before bootstrap re-resolved (e.g. across a reconnect)
    // still reports the current password rather than a stale one.
    outPassword = ETUM::ice::channel_bootstrap::GetLastResult().groupChannelPassword;
    return true;
}

void ReconcileGroupChannels(const int32_t* activeGroupIds, size_t count)
{
    std::unordered_set<int32_t> active(activeGroupIds, activeGroupIds + count);

    for (int32_t gid : active)
        EnsureGroupChannelExists(gid);

    std::vector<int32_t> toRemove;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        for (const auto& [gid, chanId] : s_knownGroupChannels)
            if (!active.count(gid)) toRemove.push_back(gid);
    }
    for (int32_t gid : toRemove)
        RemoveGroupChannelIfEmpty(gid);
}

} // namespace ETUM::ice::group_channels
