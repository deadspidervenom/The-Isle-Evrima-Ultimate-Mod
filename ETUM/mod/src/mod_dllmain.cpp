// mod_dllmain.cpp — IsleETUM mod DLL entry point
// DllMain must do as little as possible: the loader lock is held here.
// All real initialisation runs on a dedicated thread launched by DLL_PROCESS_ATTACH.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

// Forward declaration — defined in mod_main.cpp, inside namespace ETUM.
namespace ETUM {
    DWORD WINAPI modMain(LPVOID lpParam);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD dwReason, LPVOID lpReserved)
{
    switch (dwReason)
    {
    case DLL_PROCESS_ATTACH:
        // Prevent DLL_THREAD_ATTACH/DETACH notifications — reduces overhead.
        DisableThreadLibraryCalls(hModule);

        // Spawn the main mod thread.
        // hModule is passed so modMain can locate the DLL directory
        // (needed for config and log file paths relative to Win64\).
        {
            HANDLE hThread = CreateThread(
                nullptr,            // default security attributes
                0,                  // default stack size
                ETUM::modMain, // thread entry point
                hModule,            // parameter: our own HMODULE
                0,                  // run immediately
                nullptr             // we don't need the thread ID
            );
            if (hThread) CloseHandle(hThread);
            // If CreateThread fails we cannot do much here — the game will
            // continue without ETUM. LOG_ERR is available only after the
            // logger is initialised, which happens inside modMain.
        }
        break;

    case DLL_PROCESS_DETACH:
        // lpReserved != nullptr means the process is terminating; skip cleanup.
        // If the process is just unloading our DLL, g_running is set to false
        // in modMain's shutdown path, which stops all background threads.
        break;

    default:
        break;
    }

    return TRUE;
}
