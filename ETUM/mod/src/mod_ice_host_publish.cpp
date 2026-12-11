// ============================================================
// PURPOSE:'s publish pipeline. Real and confirmed live — see
//          mod_ice_host_publish.h note.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <sstream>

#include "mod_ice_host_publish.h"
#include "mod_ice_client.h"
#include "mod_ice_obfuscation.h"
#include "mod_config.h"
#include "mod_logger.h"
#include "../../Shared/shared_cipher.h"

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::ice::host_publish {

std::string BuildPayload()
{
    std::ostringstream oss;
    oss << "host=" << g_cfg.serverExternalIp
        << ";port=" << g_cfg.tcpPort
        << ";server_id=" << g_cfg.serverId;
    return oss.str();
}

// Problem seen: external players couldn't reach the game server, even
// with the plugin's discovery toggle already on. BuildPayload above will
// happily stringify whatever g_cfg.serverExternalIp currently holds, with
// zero validation — and mod_config.cpp's own [server] server_external_ip
// loader falls back to "0.0.0.0" when the ini key is absent (see its own
// comment), which is a BIND sentinel ("all interfaces"), not a connectable
// address. An operator who never explicitly filled in server_external_ip
// ends up publishing "host=0.0.0.0;..." into the Mumble channel
// description, which the plugin's discovery (plg_host_discovery.h) reads
// and trusts completely — every external player's plugin then dials
// 0.0.0.0, which does not route anywhere from another machine. This can
// go unnoticed by the operator's OWN local testing, since some Windows
// TCP stacks treat a connect() to 0.0.0.0 as loopback, and separately
// mod_tcp_server.cpp's NormalizeTestIp already substitutes
// serverExternalIp for local test connections regardless of whether that
// value is any good — neither of those safety nets exists for a genuinely
// external player.
//
// Publishing 0.0.0.0 (or nothing at all) is worse than not publishing:
// with no [isle-ETUM] block found, the plugin's discovery fails cleanly
// and falls back to its own compiled-in default (plg_config.h) — which,
// if that default happens to be right, would have connected the player
// fine. A CONFIDENT but wrong discovery result overrides that working
// fallback with a broken one. So this refuses to publish rather than
// publish a sentinel that will never route: same "discovery is additive,
// never a hard requirement" contract, just enforced on the publish side
// too, not only the client's decode-failure side.
static bool IsPublishableExternalIp(const std::string& ip)
{
    return !ip.empty() && ip != "0.0.0.0";
}

bool PublishNow()
{
    if (!IsPublishableExternalIp(g_cfg.serverExternalIp)) {
        LOG_WARN("[HostPublish] server_external_ip is '%s' — not a real address to publish for "
            "discovery. [server] server_external_ip in config.ini almost certainly needs to be "
            "set to this server's actual public IP/hostname. Skipping publish — clients fall back "
            "to their own compiled-in default instead of being told to connect somewhere that "
            "won't route.", g_cfg.serverExternalIp.c_str());
        return false;
    }

    const std::string payload = BuildPayload();

    std::string blob = g_cfg.icePayloadCipherEnabled
        ? ETUM::cipher::EncodeServerBlob(payload, g_cfg.icePayloadCipherKey)
        : payload;

    std::string finalDescription = g_cfg.iceObfuscateDescription
        ? ETUM::ice::obfuscation::WrapForPublish(blob)
        : blob;

    LOG_DIAG("[HostPublish] Publishing root channel description "
        "(payload='%s' cipher=%d obfuscate=%d, %zu bytes final)",
        payload.c_str(), (int)g_cfg.icePayloadCipherEnabled,
        (int)g_cfg.iceObfuscateDescription, finalDescription.size());

    if (!ETUM::ice::g_iceClient.setRootChannelDescription(finalDescription)) {
        LOG_WARN("[HostPublish] setRootChannelDescription() failed — Ice may not be "
            "connected yet, or the root channel decoded with unexplained trailing "
            "bytes (see mod_ice_client.cpp's setRootChannelDescription).");
        return false;
    }

    LOG_BASIC("Published server host info to Mumble root channel description");
    return true;
}

void RegisterWithIceClient()
{
    ETUM::ice::g_iceClient.onConnected([]() {
        PublishNow();
        ETUM::ice::obfuscation::StartSelfHealTimer();
    });
}

} // namespace ETUM::ice::host_publish
