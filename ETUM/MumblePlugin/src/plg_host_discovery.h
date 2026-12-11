#pragma once
// ============================================================
// [ETUMMOD] FILE: plg_host_discovery.h
// BINARY: plugin_isle_positional.dll
// PURPOSE: client side — on mumble_onServerSynchronized, reads the
//          Mumble server's ROOT channel description, looks for an
//          [isle-ETUM]...[/isle-ETUM] block (published by version.dll's
//          mod_ice_host_publish.cpp), and if found, decodes it to recover
//          "host=..;port=..;server_id=.." and uses that instead of the
//          compile-time PLG_SERVER_HOST_DEFAULT/PLG_TCP_PORT_DEFAULT
//          (plg_config.h) for THIS session's TCP connection. Gated by
//          plg_config.h's PLG_USE_ACQUIRED_HOST compile-time toggle.
//
// Notes:
//   Status: the prior note here claimed the
//   vendored MumbleAPI struct had no channel-description accessor.
//   Checked directly against MumblePlugin.h (this project's
//   vendored copy) — it does: getChannelDescription(callerID,
//   connection, channelID, &description), root channel is always
//   channelID=0. Its own doc comment warns it can return
//   EC_UNSYNCHRONIZED_BLOB if the description hasn't synced to
//   this client yet, with "no way to request the synchronization
//   to happen via the Plugin-API" — TryDiscover retries a few
//   times with a short delay rather than giving up on the first
//   EC_UNSYNCHRONIZED_BLOB; see .cpp.
//   Decode pipeline (reverses mod_ice_host_publish.cpp's publish
//   pipeline exactly):
//             1. Shared/shared_obfuscation.h UnwrapPublished(rawDescription)
//                → cipher blob (or empty if no [isle-ETUM] block present —
//                fallback).
//             2. Shared/shared_cipher.h DecodeServerBlob(blob) → plain
//                "host=..;port=..;server_id=.." payload.
//             3. Parse the three key=value fields (';'-delimited).
//   NOTE: the obfuscation/cipher steps are conditional on the
//   SAME g_cfg.iceObfuscateDescription/icePayloadCipherEnabled
//   flags the server used at publish time — but the client has no
//   way to know which flags the server used ahead of decoding. This
//   implementation tries the full pipeline first (unwrap+decode);
//   if that fails to yield a parseable payload, it falls back to
//   treating the raw [isle-ETUM] block content as the plain
//   payload directly (covers both flags being false, or an
//   operator disabling one but not the other) — see .cpp's
//   TryDecode() for the exact fallback order.
//   Fallback tiers if no [isle-ETUM] block is found at all, or
//   decoding fails entirely: fall through to the existing
//   compile-time PLG_SERVER_HOST_DEFAULT/PLG_TCP_PORT_DEFAULT
//   (plg_config.h) unchanged — this feature is additive, never a
//   hard requirement for the plugin to function.
// ============================================================

#include <string>
#include <cstdint>

// Forward-declare Mumble API types (full definition in MumblePlugin.h) —
// same pattern plg_channel.h uses. MumblePlugin.h itself must NOT be
// #included from a header: it defines mumble_getPluginFunctionsVersion()
// as a non-inline function body directly in the header, so every .cpp
// that includes it (even transitively) gets its own copy — two .obj files
// with one apiece is an LNK2005 duplicate-symbol error. Only plg_main.cpp
// includes the real header; everything else forward-declares.
struct MumbleAPI_v_1_2_x;
typedef uint32_t mumble_plugin_id_t;
typedef int32_t  mumble_connection_t;

namespace plg::host_discovery {

// Result of a successful discovery attempt.
struct DiscoveredHost {
    std::string host;
    uint16_t    port = 0;
    std::string serverId;
    bool        valid = false;
};

// Attempts to read and decode the connected Mumble server's root channel
// (channelID=0) description. Retries a few times (short delay between
// attempts) if the API reports EC_UNSYNCHRONIZED_BLOB. Returns
// a DiscoveredHost with valid=false if no [isle-ETUM] block was found,
// decoding failed, or the API call itself failed after retries. Callers
// should fall back to the existing PlgConfig defaults on invalid results.
// Caller supplies the API/plugin/connection triple rather than
// this reaching for globals, since plg_main.cpp's g_api/g_pluginId are
// file-local static.
DiscoveredHost TryDiscover(MumbleAPI_v_1_2_x* api, mumble_plugin_id_t pluginId,
    mumble_connection_t connection);

} // namespace plg::host_discovery
