// ============================================================
// [ETUMMOD] FILE: plg_host_discovery.cpp
// BINARY: plugin_isle_positional.dll
// PURPOSE:'s client-side host discovery. Real — see
//          plg_host_discovery.h note.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <sstream>
#include <thread>
#include <chrono>

#include "plg_host_discovery.h"
#include "plg_logger.h"

// Same convention plg_channel.cpp uses: every .cpp except plg_main.cpp
// must define this before including the real header, or its own
// non-inline mumble_getPluginFunctionsVersion() definition collides with
// plg_main.obj's at link time (LNK2005) — plg_main.cpp is the one
// translation unit meant to own that definition.
#define MUMBLE_PLUGIN_NO_DEFAULT_FUNCTION_DEFINITIONS
#include "../include/MumblePlugin.h"

#include "../../Shared/shared_obfuscation.h"
#include "../../Shared/shared_cipher.h"

namespace plg::host_discovery {

// Mumble's root channel is always id 0 — no lookup needed.
constexpr mumble_channelid_t kRootChannelId = 0;

// A description fetch can legitimately return EC_UNSYNCHRONIZED_BLOB right
// after mumble_onServerSynchronized fires, per getChannelDescription's own
// doc comment ("no way to request the synchronization... via the
// Plugin-API"). A few short retries covers the ordinary case; if it's
// still unsynchronized after these, TryDiscover gives up for this session
// — the caller falls back to PlgConfig's compile-time defaults,
// same as any other failure here.
constexpr int    kMaxAttempts   = 5;
constexpr int    kRetryDelayMs  = 300;

// Parses "host=..;port=..;server_id=.." into a DiscoveredHost. Returns
// valid=false if any required field is missing/malformed.
static DiscoveredHost ParsePayload(const std::string& payload)
{
    DiscoveredHost result;
    std::istringstream ss(payload);
    std::string field;
    while (std::getline(ss, field, ';'))
    {
        auto eq = field.find('=');
        if (eq == std::string::npos) continue;
        std::string key = field.substr(0, eq);
        std::string val = field.substr(eq + 1);

        if (key == "host") result.host = val;
        else if (key == "port") result.port = (uint16_t)atoi(val.c_str());
        else if (key == "server_id") result.serverId = val;
    }

    result.valid = !result.host.empty() && result.port != 0;
    return result;
}

// Tries the full unwrap+decode pipeline first, then falls back to
// treating the raw [isle-ETUM] block content as a plain payload directly
// (covers the server having obfuscation/cipher disabled). See header.
static DiscoveredHost TryDecode(const std::string& rawDescription)
{
    std::string inner = ETUM::obfuscation::UnwrapPublished(rawDescription);
    if (inner.empty()) {
        PLG_LOG_DIAG("[HostDiscovery] No [isle-ETUM] block found in root channel description");
        return {};
    }

    // Attempt 1: assume both obfuscation AND cipher were applied (the
    // default configuration on the server side — see mod_config.h).
    {
        std::string decoded = ETUM::cipher::DecodeServerBlob(inner);
        DiscoveredHost r = ParsePayload(decoded);
        if (r.valid) {
            PLG_LOG_DIAG("[HostDiscovery] Decoded via full cipher pipeline: host=%s port=%u",
                r.host.c_str(), (unsigned)r.port);
            return r;
        }
    }

    // Attempt 2: assume the server had icePayloadCipherEnabled=false — the
    // unwrapped block IS the plain payload already.
    {
        DiscoveredHost r = ParsePayload(inner);
        if (r.valid) {
            PLG_LOG_DIAG("[HostDiscovery] Decoded as plain (uncjphered) payload: host=%s port=%u",
                r.host.c_str(), (unsigned)r.port);
            return r;
        }
    }

    PLG_LOG_DIAG("[HostDiscovery] Found [isle-ETUM] block but could not decode it "
        "via either the ciphered or plain-payload path");
    return {};
}

DiscoveredHost TryDiscover(MumbleAPI_v_1_2_x* api, mumble_plugin_id_t pluginId,
    mumble_connection_t connection)
{
    if (!api || !api->getChannelDescription) {
        PLG_LOG_WARN("[HostDiscovery] getChannelDescription not available on this "
            "MumbleAPI instance — falling back to PlgConfig compile-time defaults.");
        return {};
    }

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        const char* description = nullptr;
        auto ec = api->getChannelDescription(pluginId, connection, kRootChannelId, &description);

        if (ec == MUMBLE_EC_OK && description) {
            std::string raw(description);
            api->freeMemory(pluginId, description);

            DiscoveredHost result = TryDecode(raw);
            if (result.valid) return result;

            // Decoded pipeline found nothing usable — this is a real
            // "no discovery info published" case, not a transient sync
            // gap, so don't burn the remaining retries on it.
            return {};
        }

        if (ec == MUMBLE_EC_UNSYNCHRONIZED_BLOB) {
            PLG_LOG_DIAG("[HostDiscovery] Root channel description not yet "
                "synchronized (attempt %d/%d) — retrying in %dms",
                attempt + 1, kMaxAttempts, kRetryDelayMs);
            std::this_thread::sleep_for(std::chrono::milliseconds(kRetryDelayMs));
            continue;
        }

        PLG_LOG_WARN("[HostDiscovery] getChannelDescription failed: %d (%s)",
            (int)ec, mumble_errorMessage((int16_t)ec));
        return {};
    }

    PLG_LOG_DIAG("[HostDiscovery] Root channel description still unsynchronized "
        "after %d attempts — giving up for this session.", kMaxAttempts);
    return {};
}

} // namespace plg::host_discovery
