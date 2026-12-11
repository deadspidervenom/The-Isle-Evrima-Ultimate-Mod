// mod_proxy.cpp — IsleETUM proxy DLL export forwarding
//
// version.dll is a known Windows DLL (DxDiag/DirectX version query).
// The game loads our version.dll from its own directory first (DLL search order).
// We must forward all standard version.dll exports to the real System32 copy
// so any code that depends on the version API still works correctly.
//
// IMPORTANT: version.def is now a PLAIN export list (no "= module.function"
// forwarding). The .def "module.function" forwarding syntax requires an actual
// import library named "version_real.lib" to exist at link time so the linker
// can resolve the forwarded symbol — this project never produces one (we only
// LoadLibraryW the real DLL at runtime), so that approach fails with
// LNK2001 "unresolved external symbol" for every forwarded function.
//
// Instead, every export below is a real C++ function with WINAPI linkage that
// resolves the real System32 version.dll's matching export via GetProcAddress
// on first call (cached in a static function pointer) and forwards to it.
// This is exactly the "manual stub" fallback this file's header comment
// originally described as the alternative.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdio>
#include <cwchar>

// The real version.dll handle — loaded once at DLL attach.
static HMODULE g_realVersionDll = nullptr;

// Called from DllMain (DLL_PROCESS_ATTACH) before modMain starts.
// Returns true if the real DLL was loaded successfully.
bool ProxyInit()
{
    if (g_realVersionDll) return true;  // already loaded

    wchar_t sysPath[MAX_PATH] = {};
    if (!GetSystemDirectoryW(sysPath, MAX_PATH)) return false;

    wchar_t dllPath[MAX_PATH] = {};
    _snwprintf_s(dllPath, MAX_PATH, _TRUNCATE, L"%s\\version.dll", sysPath);

    g_realVersionDll = LoadLibraryW(dllPath);
    return g_realVersionDll != nullptr;
}

// Returns the handle to the real System32 version.dll (for GetProcAddress stubs).
HMODULE ProxyGetRealDll() { return g_realVersionDll; }

void ProxyShutdown()
{
    if (g_realVersionDll) {
        FreeLibrary(g_realVersionDll);
        g_realVersionDll = nullptr;
    }
}

// ── Generic resolver helper ────────────────────────────────────────────────
// Resolves `name` in the real version.dll exactly once, caches the result in
// the caller's local static. If ProxyInit() hasn't run yet (shouldn't happen —
// DllMain calls it before any export can be invoked) or the real DLL doesn't
// have this export, returns nullptr and the stub below returns a benign
// failure value instead of crashing.
static FARPROC ResolveReal(const char* name)
{
    if (!g_realVersionDll) {
        // Defensive — ProxyInit() should already have run from DllMain, but
        // if some exotic loader calls an export before DLL_PROCESS_ATTACH
        // finishes, try once more here rather than returning null forever.
        ProxyInit();
    }
    if (!g_realVersionDll) return nullptr;
    return GetProcAddress(g_realVersionDll, name);
}

// ── Stub exports ─────────────────────────────────────────────────────────────
// Real signatures from winver.h. Each forwards to the System32 version.dll.
// extern "C" + WINAPI so the names are undecorated and match version.def exactly.

extern "C" {

BOOL WINAPI GetFileVersionInfoA(LPCSTR lptstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData)
{
    using Fn = BOOL(WINAPI*)(LPCSTR, DWORD, DWORD, LPVOID);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("GetFileVersionInfoA"));
    return fn ? fn(lptstrFilename, dwHandle, dwLen, lpData) : FALSE;
}

BOOL WINAPI GetFileVersionInfoW(LPCWSTR lptstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData)
{
    using Fn = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("GetFileVersionInfoW"));
    return fn ? fn(lptstrFilename, dwHandle, dwLen, lpData) : FALSE;
}

BOOL WINAPI GetFileVersionInfoByHandle(HANDLE hHandle, DWORD dwLen, LPVOID lpData)
{
    // Newer (Win10+) export — not present on every Windows version, hence the
    // null check is especially important here.
    using Fn = BOOL(WINAPI*)(HANDLE, DWORD, LPVOID);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("GetFileVersionInfoByHandle"));
    return fn ? fn(hHandle, dwLen, lpData) : FALSE;
}

BOOL WINAPI GetFileVersionInfoExA(DWORD dwFlags, LPCSTR lpwstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData)
{
    using Fn = BOOL(WINAPI*)(DWORD, LPCSTR, DWORD, DWORD, LPVOID);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("GetFileVersionInfoExA"));
    return fn ? fn(dwFlags, lpwstrFilename, dwHandle, dwLen, lpData) : FALSE;
}

BOOL WINAPI GetFileVersionInfoExW(DWORD dwFlags, LPCWSTR lpwstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData)
{
    using Fn = BOOL(WINAPI*)(DWORD, LPCWSTR, DWORD, DWORD, LPVOID);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("GetFileVersionInfoExW"));
    return fn ? fn(dwFlags, lpwstrFilename, dwHandle, dwLen, lpData) : FALSE;
}

DWORD WINAPI GetFileVersionInfoSizeA(LPCSTR lptstrFilename, LPDWORD lpdwHandle)
{
    using Fn = DWORD(WINAPI*)(LPCSTR, LPDWORD);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("GetFileVersionInfoSizeA"));
    return fn ? fn(lptstrFilename, lpdwHandle) : 0;
}

DWORD WINAPI GetFileVersionInfoSizeW(LPCWSTR lptstrFilename, LPDWORD lpdwHandle)
{
    using Fn = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("GetFileVersionInfoSizeW"));
    return fn ? fn(lptstrFilename, lpdwHandle) : 0;
}

DWORD WINAPI GetFileVersionInfoSizeExA(DWORD dwFlags, LPCSTR lpwstrFilename, LPDWORD lpdwHandle)
{
    using Fn = DWORD(WINAPI*)(DWORD, LPCSTR, LPDWORD);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("GetFileVersionInfoSizeExA"));
    return fn ? fn(dwFlags, lpwstrFilename, lpdwHandle) : 0;
}

DWORD WINAPI GetFileVersionInfoSizeExW(DWORD dwFlags, LPCWSTR lpwstrFilename, LPDWORD lpdwHandle)
{
    using Fn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPDWORD);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("GetFileVersionInfoSizeExW"));
    return fn ? fn(dwFlags, lpwstrFilename, lpdwHandle) : 0;
}

DWORD WINAPI VerFindFileA(DWORD uFlags, LPCSTR szFileName, LPCSTR szWinDir, LPCSTR szAppDir,
                          LPSTR szCurDir, PUINT puCurDirLen, LPSTR szDestDir, PUINT puDestDirLen)
{
    using Fn = DWORD(WINAPI*)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT, LPSTR, PUINT);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("VerFindFileA"));
    return fn ? fn(uFlags, szFileName, szWinDir, szAppDir, szCurDir, puCurDirLen, szDestDir, puDestDirLen) : 0;
}

DWORD WINAPI VerFindFileW(DWORD uFlags, LPCWSTR szFileName, LPCWSTR szWinDir, LPCWSTR szAppDir,
                          LPWSTR szCurDir, PUINT puCurDirLen, LPWSTR szDestDir, PUINT puDestDirLen)
{
    using Fn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT, LPWSTR, PUINT);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("VerFindFileW"));
    return fn ? fn(uFlags, szFileName, szWinDir, szAppDir, szCurDir, puCurDirLen, szDestDir, puDestDirLen) : 0;
}

DWORD WINAPI VerInstallFileA(DWORD uFlags, LPCSTR szSrcFileName, LPCSTR szDestFileName, LPCSTR szSrcDir,
                             LPCSTR szDestDir, LPCSTR szCurDir, LPSTR szTmpFile, PUINT puTmpFileLen)
{
    using Fn = DWORD(WINAPI*)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("VerInstallFileA"));
    return fn ? fn(uFlags, szSrcFileName, szDestFileName, szSrcDir, szDestDir, szCurDir, szTmpFile, puTmpFileLen) : 0;
}

DWORD WINAPI VerInstallFileW(DWORD uFlags, LPCWSTR szSrcFileName, LPCWSTR szDestFileName, LPCWSTR szSrcDir,
                             LPCWSTR szDestDir, LPCWSTR szCurDir, LPWSTR szTmpFile, PUINT puTmpFileLen)
{
    using Fn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("VerInstallFileW"));
    return fn ? fn(uFlags, szSrcFileName, szDestFileName, szSrcDir, szDestDir, szCurDir, szTmpFile, puTmpFileLen) : 0;
}

DWORD WINAPI VerLanguageNameA(DWORD wLang, LPSTR szLang, DWORD nSize)
{
    using Fn = DWORD(WINAPI*)(DWORD, LPSTR, DWORD);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("VerLanguageNameA"));
    return fn ? fn(wLang, szLang, nSize) : 0;
}

DWORD WINAPI VerLanguageNameW(DWORD wLang, LPWSTR szLang, DWORD nSize)
{
    using Fn = DWORD(WINAPI*)(DWORD, LPWSTR, DWORD);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("VerLanguageNameW"));
    return fn ? fn(wLang, szLang, nSize) : 0;
}

BOOL WINAPI VerQueryValueA(LPCVOID pBlock, LPCSTR lpSubBlock, LPVOID* lplpBuffer, PUINT puLen)
{
    using Fn = BOOL(WINAPI*)(LPCVOID, LPCSTR, LPVOID*, PUINT);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("VerQueryValueA"));
    return fn ? fn(pBlock, lpSubBlock, lplpBuffer, puLen) : FALSE;
}

BOOL WINAPI VerQueryValueW(LPCVOID pBlock, LPCWSTR lpSubBlock, LPVOID* lplpBuffer, PUINT puLen)
{
    using Fn = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
    static Fn fn = reinterpret_cast<Fn>(ResolveReal("VerQueryValueW"));
    return fn ? fn(pBlock, lpSubBlock, lplpBuffer, puLen) : FALSE;
}

} // extern "C"

