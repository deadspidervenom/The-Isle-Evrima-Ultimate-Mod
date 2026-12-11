#pragma once
// ============================================================
// PURPOSE: — publishes this server's connection info
//          ("host=..;port=..;server_id=..") into the Mumble server's ROOT
//          channel description via Ice, so the Mumble plugin (client side,
//          see plg_host_discovery.h) can auto-discover the correct
//          version.dll TCP endpoint without an operator hand-configuring
//          PLG_SERVER_HOST_DEFAULT per player.
//
// Notes:
//   Status: real, wired, and confirmed live —
//   observed in a real server log firing PublishNow() on
//   IceClient's first successful connect, with
//   setRootChannelDescription() returning true.
//   Payload format (unchanged by the wrapping/ciphering,
//   which happen strictly around this string, never inside it):
//             host=<g_cfg.serverExternalIp>;port=<g_cfg.tcpPort>;server_id=<g_cfg.serverId>
//   Publish flow:
//             1. Build the plain payload string (this file).
//             2. ETUM::cipher::EncodeServerBlob() if g_cfg.icePayloadCipherEnabled
//                (Shared/shared_cipher.h).
//             3. ETUM::ice::obfuscation::WrapForPublish() if
//                g_cfg.iceObfuscateDescription (mod_ice_obfuscation.h).
//             4. ETUM::ice::g_iceClient.setRootChannelDescription() (mod_ice_client.h).
//   Republish is triggered by mod_ice_client.h's onConnected()
//   callback (every fresh Ice connection) AND whenever
//   g_cfg.serverExternalIp/tcpPort/serverId change via a config
//   hot-reload (not yet wired — config.ini currently requires a
//   restart for [server]/[tcp] changes, matching existing behavior).
// ============================================================

namespace ETUM::ice::host_publish {

// Builds the current payload string from live config  and
// publishes it via the full pipeline described in. Safe to call
// repeatedly (e.g. on every IceClient reconnect) — idempotent if nothing
// changed. Returns false if publishing failed at any step (logged).
bool PublishNow();

// Registers PublishNow() as an IceClient onConnected() subscriber. Call
// once during startup (mod_main.cpp), after ETUM::ice::g_iceClient.start().
void RegisterWithIceClient();

// Builds the current plain payload string, with none of the
// wrapping/ciphering applied. Exposed so mod_ice_obfuscation.cpp's self-heal
// check has something to compare a decoded live description against,
// without duplicating the format string in two files.
std::string BuildPayload();

} // namespace ETUM::ice::host_publish
