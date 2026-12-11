#pragma once
// ============================================================
// [ETUMMOD] FILE: mod_ice_channel_bootstrap.h
// PURPOSE: On every successful Ice (re)connect, ensures Dead/Global exist
//          — cloning them from the admin's own Alive channel via
//          IceClient::createChannelFromTemplate if missing — and records
//          Alive's real channel id/parent so group channels (see
//          mod_ice_group_channels.cpp) can be parented as Alive's
//          siblings instead of sitting under root. The project's own
//          requirement: "admins only need to setup the Alive
//          channel and ours does the rest."
//
// Notes:
//   Idempotent by design: findChannelByName runs fresh on every
//   call, so an already-configured server (Dead/Global existing
//   from before this feature ever shipped) is detected as
//   "already exists" and left completely untouched — passwords,
//   ACLs, everything. Only a channel that's genuinely MISSING by
//   name gets created. Safe to run on every reconnect, not just
//   the first one ever.
//   Alive itself is NEVER created or modified by this file — it's
//   the one thing that stays entirely the admin's manual setup,
//   by design. If Alive can't be found by name, bootstrap fails
//   outright (logged) and nothing else in this file runs — there
//   is no template to clone Dead/Global/group channels from.
//   Dead/Global's passwords: only set here (as an override) when
//   THIS session actually auto-created them, and even then the
//   precedence as requested is respected: their own
//   dead_channel_password/global_channel_password first, then the
//   generic channel_password fallback, and only a freshly
//   generated random string if BOTH are blank — see .cpp's
//   ResolvePassword. An already-existing Dead/Global keeps using
//   g_cfg.deadChannelPassword/globalChannelPassword exactly as
//   before — this file never overrides a real config value, only
//   fills the gap when there wasn't a channel (and so no
//   meaningful password) at all.
//   Group channels: unlike Dead/Global, ALL of them share ONE
//   password (BootstrapResult::groupChannelPassword), resolved
//   once per connect via the SAME precedence (group_channel_password
//   > channel_password > random) — not unique per group, at the
//   project owner's explicit instruction (nobody but admins can see it,
//   and Enter is denied to everyone outside the token group
//   regardless).
// ============================================================

#include <string>
#include <cstdint>
#include <optional>

namespace ETUM::ice::channel_bootstrap {

struct BootstrapResult {
    bool        ranSuccessfully   = false; // false until Alive is found and Dead/Global are confirmed/created
    int32_t     aliveChannelId    = -1;
    int32_t     aliveParentId     = -1;    // group channels parent here in mod_ice_group_channels.h
    int32_t     deadChannelId     = -1;
    int32_t     globalChannelId   = -1;

    // Set ONLY when this session auto-created Dead/Global  —
    // std::nullopt means "use g_cfg.deadChannelPassword/globalChannelPassword
    // as already happens today", not "no password".
    std::optional<std::string> deadChannelPasswordOverride;
    std::optional<std::string> globalChannelPasswordOverride;

    // The ONE
    // password shared by every group channel — resolved once per
    // bootstrap run via g_cfg.groupChannelPassword > g_cfg.channelPassword
    // > a freshly generated random string (in that order), NOT unique per
    // group. Group channels don't need per-group uniqueness: nobody but
    // admins can see this password, and Enter is denied to everyone
    // except the password's own token group regardless of who knows it —
    // see mod_ice_group_channels.cpp. Always populated once bootstrap
    // succeeds (never empty, never nullopt) — used verbatim as
    // createChannelFromTemplate's desiredPassword for every group.
    std::string groupChannelPassword;
};

// Registers this module's bootstrap routine as an IceClient onConnected()
// subscriber. Call once during startup (mod_main.cpp), after
// ETUM::ice::g_iceClient.start() — same convention host_publish/
// obfuscation already use.
void RegisterWithIceClient();

// Latest result, safe to call from any thread (mutex-guarded). Returns a
// default-constructed BootstrapResult (ranSuccessfully=false, all ids -1)
// before the first bootstrap attempt completes.
BootstrapResult GetLastResult();

} // namespace ETUM::ice::channel_bootstrap
