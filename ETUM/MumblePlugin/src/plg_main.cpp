// ============================================================
// [ETUMMOD] FILE: plg_main.cpp
// BINARY: plugin_isle_positional.dll
// PURPOSE: All required Mumble plugin exports + event handlers.
//
// Notes:
//   Required exports — unchanged from prior version.
//   mumble_fetchPositionalData: NO network calls inside.
//   mumble_onServerSynchronized: unchanged flow, now exception-guarded.
//   context/identity: static buffers, Mumble must NOT free them.
//
//   EXCEPTION SAFETY (added — fixes observed Qt crash on player join):
//   Every exported function that does non-trivial work (allocation,
//   locking, thread creation, API calls into g_api) is now wrapped in
//   try/catch(std::exception)/catch(...). A C++ exception must NEVER
//   cross the DLL boundary back into Mumble's Qt event loop — Qt
//   cannot unwind through it and aborts ("Qt has caught an exception
//   thrown from an event handler"). Root cause candidates guarded
//   against here: g_api function pointers being null/unpopulated at
//   call time (registerAPIFunctions ordering), std::string/std::thread
//   allocation failures, and any Mumble API call returning a state
//   our code didn't anticipate. All catches log via PLG_LOG_ERR and
//   return/no-op rather than rethrow.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstring>
#include <cstdint>
#include <mutex>
#include <string>
#include <exception>

// Mumble plugin SDK — must be included BEFORE we define any Mumble types ourselves
#include "../include/MumblePlugin.h"

// Our modules
#define PLG_LOGGER_IMPL
#include "plg_logger.h"
#include "plg_config.h"
#include "plg_positional.h"
#include "plg_tcp_client.h"
#include "plg_channel.h"
#include "plg_host_discovery.h"

// ── Plugin identity ───────────────────────────────────────────────────────────
static const char  PLUGIN_NAME[] = "The Isle EVRIMA PA";
static const char  PLUGIN_AUTHOR[] = "Vinoren";
static const char  PLUGIN_DESC[] = "Server-authoritative Mumble positional audio for The Isle Evrima";

// ── Global Mumble API struct copy ─────────────────────────────────────────────
static MumbleAPI_v_1_2_x g_api{};   // zero-initialised; filled in mumble_registerAPIFunctions
static mumble_plugin_id_t g_pluginId = 0;
static mumble_connection_t g_connection = -1;

// Set true only after mumble_registerAPIFunctions has actually run. Every
// handler that calls into g_api must check this first — calling through an
// unpopulated function pointer is a hard crash, not a throwable exception,
// so this check exists in addition to (not instead of) the try/catch blocks
// below, which only catch genuine C++ exceptions.
static std::atomic<bool> g_apiReady{ false };

// Active connection guard — set on mumble_onServerSynchronized, cleared on disconnect
static std::mutex g_connMtx;
static bool       g_isConnected = false;

// ── Log path discovery ────────────────────────────────────────────────────────
static void initLogger()
{
    wchar_t appData[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH) == 0) return;

    wchar_t logPath[MAX_PATH] = {};
    _snwprintf_s(logPath, MAX_PATH, _TRUNCATE,
        L"%s\\Mumble\\Mumble\\Plugins\\plg_ETUM.log", appData);   // was "\\Mumble\\Plugins\\..."

    plg::log::init(PLG_HARDCODED_LOG_LEVEL, logPath);
}

// ── DllMain ──────────────────────────────────────────────────────────────────
// DllMain itself must never throw or let an exception propagate — the loader
// lock is held here and an unhandled exception during DLL_PROCESS_ATTACH can
// take the whole host process down, not just this plugin.
BOOL APIENTRY DllMain(HMODULE /*hModule*/, DWORD dwReason, LPVOID /*lpReserved*/)
{
    if (dwReason == DLL_PROCESS_ATTACH) {
        try {
            initLogger();
            plg::g_tcpClient.start();
        }
        catch (...) {
            // Logger may not be up yet — OutputDebugString is the only safe fallback here.
            OutputDebugStringA("[IsleETUM] DllMain: exception during DLL_PROCESS_ATTACH init\n");
        }
    }
    else if (dwReason == DLL_PROCESS_DETACH) {
        try {
            plg::g_tcpClient.stop();
            plg::g_channelRouter.stop();
            plg::log::shutdown();
        }
        catch (...) {
            OutputDebugStringA("[IsleETUM] DllMain: exception during DLL_PROCESS_DETACH shutdown\n");
        }
    }
    return TRUE;
}

// ═══════════════════════════════════════════════════════════════════════════════
// MANDATORY Mumble Plugin Exports
// ═══════════════════════════════════════════════════════════════════════════════

MUMBLE_EXTERN_C_BEGIN

MUMBLE_PLUGIN_EXPORT mumble_error_t MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_init(mumble_plugin_id_t id)
{
    try {
        g_pluginId = id;
        PLG_LOG_BASIC("mumble_init: pluginId=%u", (unsigned)id);
        return MUMBLE_STATUS_OK;
    }
    catch (const std::exception& e) {
        PLG_LOG_ERR("mumble_init: caught std::exception: %s", e.what());
        return MUMBLE_EC_GENERIC_ERROR;
    }
    catch (...) {
        PLG_LOG_ERR("mumble_init: caught unknown exception");
        return MUMBLE_EC_GENERIC_ERROR;
    }
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_shutdown()
{
    try {
        PLG_LOG_BASIC("mumble_shutdown");
        g_apiReady.store(false, std::memory_order_release);
        plg::g_tcpClient.stop();
        plg::g_channelRouter.stop();
        plg::g_positional.invalidate();
    }
    catch (const std::exception& e) {
        PLG_LOG_ERR("mumble_shutdown: caught std::exception: %s", e.what());
    }
    catch (...) {
        PLG_LOG_ERR("mumble_shutdown: caught unknown exception");
    }
}

MUMBLE_PLUGIN_EXPORT MumbleStringWrapper MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_getName()
{
    // No allocation, no g_api use — cannot throw. No wrapper needed.
    MumbleStringWrapper w{};
    w.data = PLUGIN_NAME;
    w.size = strlen(PLUGIN_NAME);
    w.needsReleasing = false;
    return w;
}

MUMBLE_PLUGIN_EXPORT mumble_version_t MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_getAPIVersion()
{
    return MUMBLE_PLUGIN_API_VERSION;
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_registerAPIFunctions(void* apiStruct)
{
    try {
        if (apiStruct) {
            memcpy(&g_api, apiStruct, sizeof(MumbleAPI_v_1_2_x));
            g_apiReady.store(true, std::memory_order_release);
            PLG_LOG_BASIC("mumble_registerAPIFunctions: API struct registered");
        }
        else {
            PLG_LOG_WARN("mumble_registerAPIFunctions: called with null apiStruct");
        }
    }
    catch (const std::exception& e) {
        PLG_LOG_ERR("mumble_registerAPIFunctions: caught std::exception: %s", e.what());
    }
    catch (...) {
        PLG_LOG_ERR("mumble_registerAPIFunctions: caught unknown exception");
    }
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_releaseResource(const void* pointer)
{
    // No-op, no throw path.
    (void)pointer;
}

// ── General plugin functions ──────────────────────────────────────────────────

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_setMumbleInfo(mumble_version_t, mumble_version_t, mumble_version_t)
{
    // No action required — cannot throw.
}

MUMBLE_PLUGIN_EXPORT mumble_version_t MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_getVersion()
{
    mumble_version_t v{};
    v.major = 0;
    v.minor = 1;
    v.patch = 0;
    return v;
}

MUMBLE_PLUGIN_EXPORT MumbleStringWrapper MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_getAuthor()
{
    MumbleStringWrapper w{};
    w.data = PLUGIN_AUTHOR;
    w.size = strlen(PLUGIN_AUTHOR);
    w.needsReleasing = false;
    return w;
}

MUMBLE_PLUGIN_EXPORT MumbleStringWrapper MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_getDescription()
{
    MumbleStringWrapper w{};
    w.data = PLUGIN_DESC;
    w.size = strlen(PLUGIN_DESC);
    w.needsReleasing = false;
    return w;
}

MUMBLE_PLUGIN_EXPORT uint32_t MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_getFeatures()
{
    // Logged so the log can prove Mumble actually
    // queried features at all. If mumble_init and
    // mumble_registerAPIFunctions appear but this does NOT, Mumble loaded
    // the library without fully bringing the plugin up — which would also
    // explain onServerConnected/onServerSynchronized never firing.
    PLG_LOG_BASIC("mumble_getFeatures: reporting POSITIONAL");
    return MUMBLE_FEATURE_POSITIONAL;
}

MUMBLE_PLUGIN_EXPORT uint32_t MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_deactivateFeatures(uint32_t features)
{
    // If Mumble deactivates POSITIONAL, the
    // plugin is loaded but effectively inert — worth seeing explicitly
    // rather than inferring it from silence.
    PLG_LOG_BASIC("mumble_deactivateFeatures: features=0x%X", (unsigned)features);
    return features & MUMBLE_FEATURE_POSITIONAL;
}

// ═══════════════════════════════════════════════════════════════════════════════
// Positional Audio Exports
// ═══════════════════════════════════════════════════════════════════════════════

MUMBLE_PLUGIN_EXPORT uint8_t MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_initPositionalData(const char* const* /*programNames*/,
    const uint64_t*    /*programPIDs*/,
    size_t             /*programCount*/)
{
    try {
        if (plg::g_tcpClient.isLinked() && plg::g_positional.isValid()) {
            PLG_LOG_DIAG("mumble_initPositionalData -> PDEC_OK");
            return MUMBLE_PDEC_OK;
        }
        PLG_LOG_DIAG("mumble_initPositionalData -> PDEC_ERROR_TEMP (waiting for link)");
        return MUMBLE_PDEC_ERROR_TEMP;
    }
    catch (const std::exception& e) {
        PLG_LOG_ERR("mumble_initPositionalData: caught std::exception: %s", e.what());
        return MUMBLE_PDEC_ERROR_TEMP;
    }
    catch (...) {
        PLG_LOG_ERR("mumble_initPositionalData: caught unknown exception");
        return MUMBLE_PDEC_ERROR_TEMP;
    }
}

MUMBLE_PLUGIN_EXPORT bool MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_fetchPositionalData(float* avatarPos, float* avatarDir, float* avatarAxis,
    float* cameraPos, float* cameraDir, float* cameraAxis,
    const char** context, const char** identity)
{
    // Called from Mumble's audio thread at high frequency — keep the try/catch
    // itself cheap (no-op cost on the non-throw path) but still present, since
    // this is the single most-frequently-invoked export and any latent bug in
    // fillMumbleVectors() would otherwise crash the audio thread directly.
    try {
        if (!avatarPos || !avatarDir || !avatarAxis ||
            !cameraPos || !cameraDir || !cameraAxis ||
            !context || !identity)
        {
            PLG_LOG_ERR("mumble_fetchPositionalData: called with null output pointer(s)");
            return false;
        }

        bool ok = plg::g_positional.fillMumbleVectors(
            avatarPos, avatarDir, avatarAxis,
            cameraPos, cameraDir, cameraAxis);

        *context = plg::g_contextStr;
        *identity = plg::g_identityStr;
        return ok;
    }
    catch (const std::exception& e) {
        PLG_LOG_ERR("mumble_fetchPositionalData: caught std::exception: %s", e.what());
        return false;
    }
    catch (...) {
        PLG_LOG_ERR("mumble_fetchPositionalData: caught unknown exception");
        return false;
    }
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_shutdownPositionalData()
{
    try {
        plg::g_positional.invalidate();
        PLG_LOG_DIAG("mumble_shutdownPositionalData");
    }
    catch (const std::exception& e) {
        PLG_LOG_ERR("mumble_shutdownPositionalData: caught std::exception: %s", e.what());
    }
    catch (...) {
        PLG_LOG_ERR("mumble_shutdownPositionalData: caught unknown exception");
    }
}

MUMBLE_PLUGIN_EXPORT MumbleStringWrapper MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_getPositionalDataContextPrefix()
{
    static const char prefix[] = "evrima";
    MumbleStringWrapper w{};
    w.data = prefix;
    w.size = sizeof(prefix) - 1;
    w.needsReleasing = false;
    return w;
}

// ═══════════════════════════════════════════════════════════════════════════════
// Event Handlers
// ═══════════════════════════════════════════════════════════════════════════════

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onServerConnected(mumble_connection_t connection)
{
    try {
        PLG_LOG_BASIC("mumble_onServerConnected: conn=%d", (int)connection);
        std::lock_guard<std::mutex> lk(g_connMtx);
        g_connection = connection;
        g_isConnected = true;
    }
    catch (const std::exception& e) {
        PLG_LOG_ERR("mumble_onServerConnected: caught std::exception: %s", e.what());
    }
    catch (...) {
        PLG_LOG_ERR("mumble_onServerConnected: caught unknown exception");
    }
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onServerDisconnected(mumble_connection_t /*connection*/)
{
    try {
        PLG_LOG_BASIC("mumble_onServerDisconnected");

        {
            std::lock_guard<std::mutex> lk(g_connMtx);
            g_isConnected = false;
            g_connection = -1;
        }

        plg::g_channelRouter.stop();
        plg::g_tcpClient.onMumbleDisconnected();
    }
    catch (const std::exception& e) {
        PLG_LOG_ERR("mumble_onServerDisconnected: caught std::exception: %s", e.what());
    }
    catch (...) {
        PLG_LOG_ERR("mumble_onServerDisconnected: caught unknown exception");
    }
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onServerSynchronized(mumble_connection_t connection)
{
    // This is the handler implicated in the reported crash — every step that
    // can fail (null API pointers, failed lookups, allocation) is now guarded
    // and logged rather than allowed to throw/crash through Qt's event loop.
    try
    {
        PLG_LOG_BASIC("mumble_onServerSynchronized: conn=%d", (int)connection);

        if (!g_apiReady.load(std::memory_order_acquire)) {
            PLG_LOG_WARN("mumble_onServerSynchronized: API not yet registered "
                "(mumble_registerAPIFunctions has not run) — skipping");
            return;
        }
        if (!g_api.getLocalUserID || !g_api.getUserHash) {
            PLG_LOG_WARN("mumble_onServerSynchronized: required API function "
                "pointers are null — skipping");
            return;
        }

        mumble_userid_t localUserId = 0;
        auto ec = g_api.getLocalUserID(g_pluginId, connection, &localUserId);
        if (ec != MUMBLE_EC_OK) {
            PLG_LOG_WARN("getLocalUserID failed: %d", (int)ec);
            return;
        }

        const char* hashStr = nullptr;
        ec = g_api.getUserHash(g_pluginId, connection, localUserId, &hashStr);
        if (ec != MUMBLE_EC_OK || !hashStr) {
            PLG_LOG_WARN("getUserHash failed: %d", (int)ec);
            return;
        }

        std::string certHash(hashStr);

        if (g_api.freeMemory)
            g_api.freeMemory(g_pluginId, hashStr);

        PLG_LOG_BASIC("Cert hash: %s", certHash.c_str());

        // Fetch current Mumble display name for the no-IP linking
        // fallback: if the server can't read this
        // player's in-game IP, they can temporarily set their Mumble name to
        // their own SteamID64 to complete linking, then rename freely after.
        // Failure here is non-fatal — just means that fallback isn't available
        // for this session; IP-based / pending linking still works normally.
        std::string mumbleUsername;
        if (g_api.getUserName) {
            const char* nameStr = nullptr;
            auto ecName = g_api.getUserName(g_pluginId, connection, localUserId, &nameStr);
            if (ecName == MUMBLE_EC_OK && nameStr) {
                mumbleUsername = nameStr;
                if (g_api.freeMemory)
                    g_api.freeMemory(g_pluginId, nameStr);
            }
            else {
                PLG_LOG_DIAG("getUserName failed: %d", (int)ecName);
            }
        }

        // Gated by plg_config.h's
        // PLG_USE_ACQUIRED_HOST. Must run BEFORE onMumbleSynced() below —
        // that call sets m_synced=true, which wakes TcpClient's background
        // thread to make its first connectToServer() call, and that call
        // reads g_plgConfig.serverHost/tcpPort fresh under g_configMtx. As
        // long as this has already written any discovered override by
        // then, the connect thread just picks it up naturally — no extra
        // signaling needed. If discovery fails or the toggle is off,
        // g_plgConfig is left untouched and the existing compile-time
        // defaults apply exactly as before.
#if PLG_USE_ACQUIRED_HOST
        {
            auto discovered = plg::host_discovery::TryDiscover(&g_api, g_pluginId, connection);
            if (discovered.valid) {
                std::lock_guard<std::mutex> lk(plg::g_configMtx);
                strncpy_s(plg::g_plgConfig.serverHost, discovered.host.c_str(),
                    sizeof(plg::g_plgConfig.serverHost) - 1);
                plg::g_plgConfig.tcpPort = discovered.port;
                PLG_LOG_BASIC("[HostDiscovery] Using discovered server: %s:%u (server_id=%s)",
                    discovered.host.c_str(), (unsigned)discovered.port, discovered.serverId.c_str());
            } else {
                PLG_LOG_DIAG("[HostDiscovery] No usable discovery result — keeping "
                    "compile-time defaults (%s:%u)", plg::g_plgConfig.serverHost,
                    (unsigned)plg::g_plgConfig.tcpPort);
            }
        }
#endif

        plg::g_tcpClient.onMumbleSynced(certHash, mumbleUsername);

        bool shouldStartRouting = false;
        {
            std::lock_guard<std::mutex> lk(plg::g_configMtx);
            shouldStartRouting = plg::g_plgConfig.channelRouting;
        }
        if (shouldStartRouting) {
            plg::g_channelRouter.setConnection(connection);
            plg::g_channelRouter.start(&g_api, g_pluginId);
        }
    }
    catch (const std::exception& e)
    {
        PLG_LOG_ERR("mumble_onServerSynchronized: caught std::exception: %s", e.what());
    }
    catch (...)
    {
        PLG_LOG_ERR("mumble_onServerSynchronized: caught unknown exception");
    }
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onUserAdded(mumble_connection_t /*connection*/, mumble_userid_t /*userID*/)
{
    // No action required — cannot throw.
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onUserRemoved(mumble_connection_t /*connection*/, mumble_userid_t /*userID*/)
{
    // No action required — cannot throw.
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onChannelEntered(mumble_connection_t /*conn*/, mumble_userid_t /*user*/,
    mumble_channelid_t /*from*/, mumble_channelid_t /*to*/)
{
    // No action required — cannot throw.
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onChannelExited(mumble_connection_t /*conn*/, mumble_userid_t /*user*/,
    mumble_channelid_t /*channel*/)
{
    // No action required — cannot throw.
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onUserTalkingStateChanged(mumble_connection_t /*conn*/, mumble_userid_t /*user*/,
    mumble_talking_state_t /*state*/)
{
    // No action required — cannot throw.
}

MUMBLE_PLUGIN_EXPORT bool MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onAudioInput(short* /*inputPCM*/, uint32_t /*sampleCount*/,
    uint16_t /*channelCount*/, uint32_t /*sampleRate*/, bool /*isSpeech*/)
{
    return false; // we do not modify audio input
}

MUMBLE_PLUGIN_EXPORT bool MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onAudioSourceFetched(float* /*outputPCM*/, uint32_t /*sampleCount*/,
    uint16_t /*channelCount*/, uint32_t /*sampleRate*/,
    bool /*isSpeech*/, mumble_userid_t /*userID*/)
{
    return false; // we do not modify audio output
}

MUMBLE_PLUGIN_EXPORT bool MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onAudioOutputAboutToPlay(float* /*outputPCM*/, uint32_t /*sampleCount*/,
    uint16_t /*channelCount*/, uint32_t /*sampleRate*/)
{
    return false;
}

MUMBLE_PLUGIN_EXPORT bool MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onReceiveData(mumble_connection_t /*connection*/, mumble_userid_t /*sender*/,
    const uint8_t* /*data*/, size_t /*dataLength*/,
    const char* /*dataID*/)
{
    return false; // we don't use Mumble plugin data channel
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onChannelAdded(mumble_connection_t /*conn*/, mumble_channelid_t /*channelID*/)
{
    try {
        plg::g_channelRouter.triggerImmediate();
    }
    catch (const std::exception& e) {
        PLG_LOG_ERR("mumble_onChannelAdded: caught std::exception: %s", e.what());
    }
    catch (...) {
        PLG_LOG_ERR("mumble_onChannelAdded: caught unknown exception");
    }
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onChannelRemoved(mumble_connection_t /*conn*/, mumble_channelid_t /*channelID*/)
{
    // No action needed — cannot throw.
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onChannelRenamed(mumble_connection_t /*conn*/, mumble_channelid_t /*channelID*/)
{
    // No action required — cannot throw.
}

MUMBLE_PLUGIN_EXPORT void MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_onKeyEvent(uint32_t /*keyCode*/, bool /*wasPress*/)
{
    // No action required — cannot throw.
}

// ── Update functions ──────────────────────────────────────────────────────────

MUMBLE_PLUGIN_EXPORT bool MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_hasUpdate()
{
    return false; // no update mechanism implemented
}

MUMBLE_PLUGIN_EXPORT MumbleStringWrapper MUMBLE_PLUGIN_CALLING_CONVENTION
mumble_getUpdateDownloadURL()
{
    MumbleStringWrapper w{};
    static const char empty[] = "";
    w.data = empty;
    w.size = 0;
    w.needsReleasing = false;
    return w;
}

MUMBLE_EXTERN_C_END