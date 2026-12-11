// ============================================================
// [ETUMMOD] FILE: mod_ice_channel_bootstrap.cpp
// PURPOSE: Real. See mod_ice_channel_bootstrap.h.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <mutex>

#include "mod_ice_channel_bootstrap.h"
#include "mod_ice_client.h"
#include "mod_config.h"
#include "mod_logger.h"

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::ice::channel_bootstrap {

namespace {
    std::mutex       s_mtx;
    BootstrapResult  s_last;

    // Precedence the project owner specified: a channel-specific password first,
    // then the generic fallback, then (only if both are blank) generate a
    // fresh random one. `specific` is e.g. g_cfg.deadChannelPassword;
    // pass an empty string for group channels' own specific slot since
    // group_channel_password already occupies that role via the caller.
    std::string ResolvePassword(const std::string& specific)
    {
        if (!specific.empty()) return specific;
        if (!g_cfg.channelPassword.empty()) return g_cfg.channelPassword;
        return {}; // empty => applyTemplateACL/createChannelFromTemplate generates one
    }

    // Finds byName, or creates it from templateChannelId (cloning its ACL,
    // applying desiredPassword or generating one — see
    // IceClient::createChannelFromTemplate) if missing. Returns the
    // channel id and, ONLY if this call actually created it, the password
    // that ended up set via outPasswordOverride — left untouched
    // (std::nullopt) if the channel already existed, so the caller keeps
    // using its own configured password for that case./ in
    // the header.
    bool EnsureFromTemplate(const std::string& name, int32_t parentId, int32_t templateId,
        const std::string& desiredPassword,
        int32_t& outChannelId, std::optional<std::string>& outPasswordOverride)
    {
        outPasswordOverride.reset();

        if (ETUM::ice::g_iceClient.findChannelByName(name, outChannelId)) {
            LOG_DIAG("[ChannelBootstrap] '%s' already exists (id=%d) — leaving it untouched.",
                name.c_str(), outChannelId);
            return true;
        }

        std::string password;
        if (!ETUM::ice::g_iceClient.createChannelFromTemplate(name, parentId, templateId,
                g_cfg.aliveChannelPassword, desiredPassword, outChannelId, password)) {
            LOG_WARN("[ChannelBootstrap] Failed to create '%s' from template (id=%d, parent=%d)",
                name.c_str(), templateId, parentId);
            return false;
        }

        LOG_BASIC("[ChannelBootstrap] Created '%s' (id=%d) from Alive's ACL template.",
            name.c_str(), outChannelId);
        outPasswordOverride = password; // may be empty string if the template had no password group
        return true;
    }

    void RunBootstrap()
    {
        BootstrapResult result;

        int32_t aliveId = -1;
        if (!ETUM::ice::g_iceClient.findChannelByName(g_cfg.aliveChannel, aliveId)) {
            LOG_WARN("[ChannelBootstrap] Could not find the configured Alive channel ('%s') "
                "on the Mumble server — nothing else in this pass can run. Set it up manually "
                "first (see companion.ini's [channels] alive_channel).", g_cfg.aliveChannel.c_str());
            std::lock_guard<std::mutex> lk(s_mtx);
            s_last = result; // ranSuccessfully stays false
            return;
        }
        result.aliveChannelId = aliveId;

        // Dead/Global clone as Alive's SIBLINGS (same parent), not nested
        // under it — matches how an admin would normally lay these three
        // out side by side, and matches this project's own currently-live
        // server (all three sit directly under root).
        std::vector<ChannelInfo> allChannels;
        int32_t aliveParent = 0; // root, if lookup below somehow fails
        if (ETUM::ice::g_iceClient.getChannels(allChannels)) {
            for (const auto& ch : allChannels) {
                if (ch.id == aliveId) { aliveParent = ch.parent; break; }
            }
        }
        result.aliveParentId = aliveParent;

        bool deadOk = EnsureFromTemplate(g_cfg.deadChannel, aliveParent, aliveId,
            ResolvePassword(g_cfg.deadChannelPassword),
            result.deadChannelId, result.deadChannelPasswordOverride);
        bool globalOk = EnsureFromTemplate(g_cfg.globalChannel, aliveParent, aliveId,
            ResolvePassword(g_cfg.globalChannelPassword),
            result.globalChannelId, result.globalChannelPasswordOverride);

        // One shared password for every group channel. Always
        // resolved (never left empty) so mod_ice_group_channels.cpp always
        // has something concrete to pass as desiredPassword.
        result.groupChannelPassword = ResolvePassword(g_cfg.groupChannelPassword);
        if (result.groupChannelPassword.empty()) {
            // Both group_channel_password and channel_password were blank
            // — generate ONE random password for the whole server session
            // rather than leaving it for createChannelFromTemplate to
            // improvise a different one per group (: shared on
            // purpose, not unique).
            result.groupChannelPassword = ETUM::ice::GenerateRandomPassword();
        }

        // ranSuccessfully reflects Alive being found AND both Dead/Global
        // being either already-present or freshly created — group-channel
        // parenting is still usable even if Dead/Global failed
        // (it only needs aliveChannelId/aliveParentId), so this flag is
        // about Dead/Global specifically, not a gate on the whole feature.
        result.ranSuccessfully = deadOk && globalOk;

        std::lock_guard<std::mutex> lk(s_mtx);
        s_last = result;
    }
}

void RegisterWithIceClient()
{
    ETUM::ice::g_iceClient.onConnected([]() {
        RunBootstrap();
    });
}

BootstrapResult GetLastResult()
{
    std::lock_guard<std::mutex> lk(s_mtx);
    return s_last;
}

} // namespace ETUM::ice::channel_bootstrap
