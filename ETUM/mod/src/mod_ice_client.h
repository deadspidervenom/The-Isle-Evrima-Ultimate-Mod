#pragma once
// ============================================================
// PURPOSE: Shared Ice connection lifecycle for the Mumble-Ice features —
//          host-discovery publish and group-channel creation. One Ice
//          connection, in-process inside version.dll, serving both —
//          NOT a separate process/binary.
//
// Notes:
//   Status: the SDK
//   was never vendored (GPL-2.0-only vs this project's AGPL-3.0,
//   and never will be. Instead this file
//   hand-rolls the wire protocol directly. Framing, requests,
//   replies, operation modes, proxies, and channel-struct
//   read/write (getChannelState/setChannelState) are all real and
//   live-verified against a Mumble 1.5.857 server — see the
//   MILESTONE comments in the .cpp. addChannel/removeChannel/
//   isChannelEmpty (getUsers) below are also real wire calls,
//   encoded per the current published MumbleServer.ice, but NOT
//   YET live-verified the way the milestones above were — get a
//   log confirming them before calling them "verified" rather
//   than "encoded". This header defines the shape everything else
//   (mod_ice_host_publish.h,
//   mod_ice_group_channels.h) is written
//   against.
//   Host resolution priority order:
//             1. config.ini [mumble] ice_host, if set — used as-is.
//             2. The game server's own g_cfg.serverExternalIp, on icePort.
//             3. 127.0.0.1 / localhost, on icePort (secondary, not first —
//                some hosting platforms firewall loopback inter-process
//                connections even on the same box).
//             4. None connect → log a clear warning and fall through to
//                client-side fallback tiers (unaffected by this file —
//                see plg_host_discovery.h on the plugin side). Soft
//                failure, not fatal to the mod.
//   g_cfg.iceAutoConnect = false (or a blank ice_host with no
//   successful auto-discovery) is the "disable Ice" switch — no
//   separate flag is needed,'s own framing.
//   Runs on its OWN background thread (reconnect loop with backoff),
//   analogous to mod_heartbeat.cpp/mod_logwatcher.cpp — never on
//   the game thread. All calls into g_presence/g_cfg from this
//   subsystem must go through the same thread-safety rules already
//   documented on those types.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <atomic>
#include <string>
#include <thread>
#include <mutex>
#include <vector>
#include <functional>

namespace ETUM::ice {

// ── Connection state ──────────────────────────────────────────────────────
enum class IceConnState : uint8_t {
    Disconnected = 0,
    Connecting,
    Connected,
};

// Fired on every successful (re)connect — this is the event's
// publish step and's self-heal recheck both hang off of ("re-publish
// whenever the bot (re)connects").
using OnConnectedCallback = std::function<void()>;

// Lightweight public projection of a Channel (getChannels()/findChannelByName
// below) — id/name/parent only, since that's all any current caller needs
// for lookup purposes. See IceChannel in the .cpp for the full struct this
// is decoded alongside (same field order, same verified decode).
struct ChannelInfo {
    int32_t     id     = 0;
    std::string name;
    int32_t     parent = 0;
};

// Not cryptographic, just unguessable — same security bar as the static
// channel passwords this project already deploys. Not a member of
// IceClient since it doesn't touch the connection at all; used by
// createChannelFromTemplate/applyTemplateACL internally and by
// mod_ice_channel_bootstrap.cpp for the one shared group-channel password.
std::string GenerateRandomPassword();

// ── IceClient ──────────────────────────────────────────────────────────────
// Owns the Ice connection lifetime and the resolve → connect → retry loop. Everything else in the
// mod_ice_* family goes through this rather than touching Ice directly.
class IceClient {
public:
    IceClient()  = default;
    ~IceClient() { stop(); }

    IceClient(const IceClient&)            = delete;
    IceClient& operator=(const IceClient&) = delete;

    // Start the background connect/reconnect thread. No-op if
    // g_cfg.iceAutoConnect is false and g_cfg.iceHost is blank ('s
    // "disable Ice" condition) — logs at DIAG and returns false in that case.
    bool start();

    // Signal shutdown and join the background thread.
    void stop();

    // Register a callback fired on every successful (re)connect. May be
    // called multiple times to register more than one subscriber (host
    // publish, link-code listener setup, group-channel listener setup all
    // need to know when a fresh connection is available).
    void onConnected(OnConnectedCallback cb);

    IceConnState state() const { return m_state.load(std::memory_order_relaxed); }

    // ── Root channel description helpers ────────
    // Real, live-verified (milestone 6 — read-modify-write, non-destructive
    // round trip confirmed against a live server). See .cpp.
    // Returns false on any failure (not connected, Ice call failed, etc.).
    bool getRootChannelDescription(std::string& outDescription);
    bool setRootChannelDescription(const std::string& newDescription);

    // ── Group-channel create/remove ──────────────────────────
    // Real wire calls, encoded per Server::addChannel/removeChannel in the
    // current published MumbleServer.ice (checked against the slice text,
    // not assumed — neither operation is `idempotent`, unlike
    // get/setChannelState, so both use kModeNormal). NOT YET live-verified
    // against this project's server — needs the same log-confirmed
    // treatment milestones 1-6 got. See mod_ice_client.cpp.
    //
    // addChannel: parentId=0 is the root. Resolving a real parent (e.g. the
    // configured alive_channel) now uses findChannelByName below.
    bool addChannel(const std::string& name, int32_t parentId, int32_t& outChannelId);

    // removeChannel: called from mod_ice_group_channels.cpp's
    // RemoveGroupChannelIfEmpty, but ONLY after isChannelEmpty (below)
    // confirms no real Mumble user is sitting in the channel — never call
    // this directly without that check first.
    bool removeChannel(int32_t channelId);

    // ── Occupancy check (Server::getUsers(), reduced) ────────────────────
    // Real wire call — getUsers() IS `idempotent` in the slice (unlike
    // addChannel/removeChannel above; checked, not assumed, against the
    // same primary source). Decodes the full User struct per entry (see
    // .cpp) even though only the channel field is used, because a
    // dictionary's wire encoding has no per-entry length prefix — skipping
    // fields we don't need isn't possible without losing the position of
    // the next entry. NOT YET live-verified — same caveat as addChannel/
    // removeChannel. On success (return true), outEmpty reports whether
    // any currently-connected user is sitting in channelId.
    bool isChannelEmpty(int32_t channelId, bool& outEmpty);

    // ── Channel enumeration (Server::getChannels()) ──────────────────────
    // Real wire call — getChannels() IS `idempotent` (checked against the
    // primary source, same as getUsers). Reuses the exact Channel struct
    // decode GetChannel/SetChannel already trust (id, name, parent, links,
    // description, temporary, position — verified field order, see
    // mod_ice_client.cpp), just wrapped in the same dictionary-decode
    // pattern getUsers uses. NOT YET live-verified — same caveat as every
    // other addition on this list. Returns false only on hard failure
    // (not connected, decode failure); an empty result is a valid answer
    // (a server with only the root channel).
    bool getChannels(std::vector<ChannelInfo>& outChannels);

    // Convenience wrapper around getChannels(): first exact-name match, or
    // false if not found (including if getChannels() itself failed).
    bool findChannelByName(const std::string& name, int32_t& outChannelId);

    // ── Channel-from-template (Server::getACL/setACL) ────────────────────
    // Creates a new channel under parentId, then clones templateChannelId's
    // LOCAL (non-inherited, non-built-in) ACL/Group entries onto it — used
    // for Dead/Global bootstrap and every group channel, all cloning from
    // the admin's own Alive channel. See applyTemplateACL for exactly what
    // "clones" means — NOT a raw copy of getACL's full reply (fixed:
    // the old version included Mumble's built-in all/auth/admin groups
    // and parent-inherited entries, which is wrong to stamp onto a
    // sibling channel).
    // templateCurrentPassword is the template's OWN currently-configured
    // password (e.g. g_cfg.aliveChannelPassword) — used to find the
    // password/token group reliably by its known value instead of
    // guessing which entry it is (fixed, round 2: guessing by
    // "whatever custom group is left after filtering" silently found
    // nothing in live testing — a Mumble token group doesn't necessarily
    // appear as its own Group entry in getACL's reply at all, only as an
    // ACL rule's group reference — see applyTemplateACL for the full
    // story). Pass an empty string if the template's password isn't known
    // (falls back to the old best-effort heuristic).
    // desiredPassword, if non-empty, is used as the new channel's password
    // verbatim instead of generating a random one — for
    // dead_channel_password/global_channel_password/group_channel_password/
    // channel_password precedence, see mod_ice_channel_bootstrap.cpp. Pass
    // an empty string to fall back to a random password (only generated at
    // all if the template actually has a password/token group — see
    // applyTemplateACL).
    // outPassword receives whatever password actually ended up set (empty
    // string if the template had no password group — not an error, just
    // nothing to report).
    // If a channel by `name` already exists (e.g. a previous call's
    // addChannel succeeded but its ACL apply failed), that channel is
    // reused and re-ACL'd instead of creating a duplicate — see the .cpp's
    // fix note; this used to create a fresh channel on every retry.
    // getACL/setACL themselves are NOT exposed as separate public
    // methods — nothing else needs raw ACL access, so it stays internal to
    // keep this (and applyTemplateACL below) the only places that have to
    // get the ACL/Group wire format right. On ACL-apply failure,
    // outChannelId is still set (so the caller can retry or clean it up)
    // but the return value is false — do not assume the channel is
    // protected in that case.
    bool createChannelFromTemplate(const std::string& name, int32_t parentId,
        int32_t templateChannelId, const std::string& templateCurrentPassword,
        const std::string& desiredPassword, int32_t& outChannelId, std::string& outPassword);

    // The getACL+filter+rename-password-group+setACL half of
    // createChannelFromTemplate, split out so a channel that already
    // exists (by name) can have its ACL (re)applied without going through
    // addChannel again. Exposed publicly for the same reuse reason, not
    // because callers should normally reach for this over
    // createChannelFromTemplate directly. See createChannelFromTemplate's
    // own comment for what "clones" means, what templateCurrentPassword is
    // for, and what desiredPassword does.
    bool applyTemplateACL(int32_t channelId, int32_t templateChannelId,
        const std::string& templateCurrentPassword, const std::string& desiredPassword,
        std::string& outPassword);

private:
    void threadFunc();

    // Host resolution above.
    std::string resolveIceHost() const;

    // Asks Meta::getBootedServers for the virtual server's identity and
    // stores it in m_serverName/m_serverCategory. Every channel operation
    // is invoked on that identity, so a connection without it is useless.
    // Takes the socket as an opaque value to keep WinSock2 out of this
    // header.
    bool ResolveServerIdentity(uintptr_t sock);

    std::thread            m_thread;
    std::atomic<bool>      m_running{false};
    std::atomic<IceConnState> m_state{IceConnState::Disconnected};

    std::mutex                          m_callbackMtx;
    std::vector<OnConnectedCallback>    m_onConnectedCallbacks;

    // ── Live connection state ───────────────────────────────────────────
    // The socket is opened and owned by the background thread, but the two
    // public description methods are called from OTHER threads (host
    // publish, the obfuscation re-check timer). One Ice connection cannot
    // interleave two request/reply exchanges — the replies would be read by
    // whichever caller got there first — so every use is serialised on
    // m_ioMtx and each request gets a distinct id from m_nextRequestId.
    std::mutex          m_ioMtx;
    uintptr_t           m_sock = 0;      // SOCKET, kept opaque to avoid WinSock2 in this header
    std::atomic<int32_t> m_nextRequestId{100};

    // Identity of the virtual server, from getBootedServers on connect.
    // NOT hardcoded: a live server reported name='1' category='s', but that
    // is what the server said rather than an assumption about Murmur.
    std::string m_serverName;
    std::string m_serverCategory;

    // The one-shot probes (version, channel read, write self-test) run on
    // the FIRST successful connect only. Re-running them on every reconnect
    // would write to a live server's root channel every 30 seconds.
    bool m_probesRun = false;
};

// ── Global instance ────────────────────────────────────────────────────────
extern IceClient g_iceClient;

} // namespace ETUM::ice
