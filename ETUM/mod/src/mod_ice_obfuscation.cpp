// ============================================================
// PURPOSE:'s [isle-ETUM] delimiter wrap/unwrap + self-heal
//          recheck. See mod_ice_obfuscation.h.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <thread>
#include <atomic>
#include <chrono>

#include "mod_ice_obfuscation.h"
#include "mod_ice_client.h"
#include "mod_ice_host_publish.h"   // BuildPayload() — expected-payload source for self-heal
#include "mod_config.h"
#include "mod_logger.h"
#include "../../Shared/shared_cipher.h"
#include "../../Shared/shared_obfuscation.h"

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::ice::obfuscation {

static std::atomic<bool> s_selfHealRunning{false};
static std::thread       s_selfHealThread;

// Thin forwards to Shared/shared_obfuscation.h — see that header
// for the actual wrap/unwrap implementation shared with the plugin side.
std::string WrapForPublish(const std::string& blob)
{
    return ETUM::obfuscation::WrapForPublish(blob);
}

std::string UnwrapPublished(const std::string& fullDescription)
{
    return ETUM::obfuscation::UnwrapPublished(fullDescription);
}

static void selfHealThreadFunc()
{
    LOG_DIAG("[Obfuscation] Self-heal timer started.");

    while (s_selfHealRunning.load(std::memory_order_relaxed))
    {
        int intervalSec = g_cfg.iceObfuscationRecheckIntervalSec > 0
            ? g_cfg.iceObfuscationRecheckIntervalSec : 300;

        for (int i = 0; i < intervalSec && s_selfHealRunning.load(std::memory_order_relaxed); ++i)
            std::this_thread::sleep_for(std::chrono::seconds(1));

        if (!s_selfHealRunning.load(std::memory_order_relaxed)) break;

        std::string live;
        if (!g_iceClient.getRootChannelDescription(live)) {
            LOG_DIAG("[Obfuscation] Self-heal check skipped — could not fetch live "
                "description (Ice not connected right now).");
            continue;
        }

        // Reverse's [isle-ETUM] delimiter wrap (if enabled) to get
        // back the cipher blob, then let VerifyRoundTrip undo's
        // cipher stage and compare against the plain payload
        // host_publish.cpp would build right now. Mirrors PublishNow()'s
        // forward pipeline exactly, in reverse, so a drift anywhere in
        // that pipeline is caught here.
        const std::string blob = g_cfg.iceObfuscateDescription
            ? UnwrapPublished(live) : live;
        const std::string expectedPayload = ETUM::ice::host_publish::BuildPayload();

        const bool matches = g_cfg.icePayloadCipherEnabled
            ? ETUM::cipher::VerifyRoundTrip(blob, expectedPayload)
            : (blob == expectedPayload);

        if (!matches) {
            LOG_BASIC("[Obfuscation] Root channel description drifted from what this "
                "server expects to have published — re-publishing.");
            ETUM::ice::host_publish::PublishNow();
        }
    }

    LOG_DIAG("[Obfuscation] Self-heal timer exited");
}

void StartSelfHealTimer()
{
    if (s_selfHealRunning.exchange(true)) return;
    s_selfHealThread = std::thread(selfHealThreadFunc);
}

void StopSelfHealTimer()
{
    if (!s_selfHealRunning.exchange(false)) return;
    if (s_selfHealThread.joinable()) s_selfHealThread.join();
}

} // namespace ETUM::ice::obfuscation
