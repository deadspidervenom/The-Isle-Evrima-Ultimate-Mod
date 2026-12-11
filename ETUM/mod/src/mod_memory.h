#pragma once
// mod_memory.h — IsleETUM in-process memory read helpers
//
// All reads are direct pointer dereferences guarded by IsBadReadPtr.
// This is NOT ReadProcessMemory — we are running IN the game process.
// IsBadReadPtr is safe on MSVC/Windows and is the correct guard here.
//
// All FVector/FRotator components in UE 5.6 are DOUBLE (8 bytes), not float.
// FString: wchar_t* Data (+0x00), int32 Num (+0x08), int32 Max (+0x0C)
//          Num includes the null terminator; string length = Num - 1.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <string>

namespace ETUM::mem {

    // ── safeRead<T> ──────────────────────────────────────────────────────────
    // Read sizeof(T) bytes from addr into out. Returns true on success.
    // addr = 0 or unreadable → returns false, out is unchanged.
    template<typename T>
    inline bool safeRead(uintptr_t addr, T& out)
    {
        if (!addr) return false;
        if (IsBadReadPtr(reinterpret_cast<const void*>(addr), sizeof(T)))
            return false;
        out = *reinterpret_cast<const T*>(addr);
        return true;
    }

    // ── safeReadBytes ────────────────────────────────────────────────────────
    // Returns true when the byte range [addr, addr+len) is readable.
    inline bool safeReadBytes(uintptr_t addr, size_t len)
    {
        if (!addr || !len) return false;
        return !IsBadReadPtr(reinterpret_cast<const void*>(addr), len);
    }

    // ── safeWrite<T> ─────────────────────────────────────────────────────────
    // Write sizeof(T) bytes from `val` to addr. Returns true on success.
    // addr = 0 or unwritable → returns false, no partial write attempted.
    // Same IsBadReadPtr-style guard as safeRead above, just the Write
    // counterpart — added for mod_dino_skins.h's live-apply path, which is
    // this project's first write into memory it doesn't itself own/didn't
    // itself allocate (every existing write elsewhere in this codebase —
    // mod_dino_apply.cpp's WriteLinearColor/WriteCustomizer/etc. — writes
    // into a heap buffer THIS DLL allocated, e.g. for AddSpawnRequest's
    // params, never into a live actor's own property in place).
    template<typename T>
    inline bool safeWrite(uintptr_t addr, const T& val)
    {
        if (!addr) return false;
        if (IsBadWritePtr(reinterpret_cast<void*>(addr), sizeof(T)))
            return false;
        *reinterpret_cast<T*>(addr) = val;
        return true;
    }

    // ── readFStringW ─────────────────────────────────────────────────────────
    // Read a UE5 FString from baseAddr (layout: wchar_t* data, int32 num, int32 max).
    // Returns empty wstring on any invalid pointer or bad Num value.
    // maxLen guards against runaway reads (4096 is sane for any game string).
    inline std::wstring readFStringW(uintptr_t baseAddr, int maxLen = 4096)
    {
        if (!baseAddr) return {};

        wchar_t* dataPtr = nullptr;
        int32_t  num     = 0;

        if (!safeRead(baseAddr,        dataPtr)) return {};
        if (!safeRead(baseAddr + 0x08, num))     return {};

        // Num includes null terminator; string length = Num - 1.
        // Num <= 1 means empty string or just the null terminator.
        if (num <= 1 || num > maxLen) return {};

        size_t byteLen = static_cast<size_t>(num) * sizeof(wchar_t);
        if (!safeReadBytes(reinterpret_cast<uintptr_t>(dataPtr), byteLen))
            return {};

        // Copy and strip trailing null terminator.
        std::wstring result(dataPtr, static_cast<size_t>(num - 1));
        return result;
    }

    // ── readFStringA ─────────────────────────────────────────────────────────
    // Same as readFStringW but returns a narrow std::string (ASCII/Latin-1).
    // Used for fields we know to be pure ASCII (SteamIDs, IPs).
    inline std::string readFStringA(uintptr_t baseAddr, int maxLen = 4096)
    {
        std::wstring ws = readFStringW(baseAddr, maxLen);
        if (ws.empty()) return {};
        std::string result;
        result.reserve(ws.size());
        for (wchar_t c : ws)
            result.push_back(static_cast<char>(c & 0x7F));
        return result;
    }

    // ── isValidSteamId ───────────────────────────────────────────────────────
    // Validates a Steam ID64: exactly 17 decimal digits starting with "7656".
    inline bool isValidSteamId(const std::wstring& id)
    {
        if (id.size() != 17) return false;
        if (id[0] != L'7' || id[1] != L'6' || id[2] != L'5' || id[3] != L'6')
            return false;
        for (wchar_t c : id) {
            if (c < L'0' || c > L'9') return false;
        }
        return true;
    }

    inline bool isValidSteamId(const std::string& id)
    {
        if (id.size() != 17) return false;
        if (id[0] != '7' || id[1] != '6' || id[2] != '5' || id[3] != '6')
            return false;
        for (char c : id) {
            if (c < '0' || c > '9') return false;
        }
        return true;
    }

    // ── isPlausibleIpString ──────────────────────────────────────────────────
    // Validates that `ip` actually looks like an IPv4/IPv6 address, as opposed
    // to a garbage/placeholder value occasionally read out of
    // UNetConnection::RemoteAddr on this build (observed literal value:
    // "unreal"). NOT an RFC-strict validator — it only needs to reject known
    // garbage/non-address text so linking code can safely fall back to
    // username-based linking when no real IP is available.
    inline bool isPlausibleIpString(const std::string& ip)
    {
        if (ip.empty() || ip.size() > 45) return false;

        auto ieq = [&](const char* s) { return _stricmp(ip.c_str(), s) == 0; };
        if (ieq("unreal") || ieq("none") || ieq("unknown") ||
            ieq("invalid") || ieq("null") || ieq("0.0.0.0"))
            return false;

        bool hasDot = ip.find('.') != std::string::npos;
        bool hasColon = ip.find(':') != std::string::npos;
        if (!hasDot && !hasColon) return false; // no separator at all -> not an address

        for (char c : ip) {
            bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                (c >= 'A' && c <= 'F') || c == '.' || c == ':' || c == '%';
            if (!ok) return false;
        }

        if (hasDot && !hasColon) {
            // Cheap IPv4 shape check: exactly 3 dots.
            int dots = 0;
            for (char c : ip) if (c == '.') ++dots;
            if (dots != 3) return false;
        }
        return true;
    }

    // ── vtableSlot ───────────────────────────────────────────────────────────
    // Return the function pointer at vtable slot [slotIndex] of the object at objPtr.
    // Returns nullptr if any pointer in the chain is invalid.
    inline uintptr_t vtableSlot(uintptr_t objPtr, uint32_t slotIndex)
    {
        if (!objPtr) return 0;
        uintptr_t vtable = 0;
        if (!safeRead(objPtr, vtable) || !vtable) return 0;
        uintptr_t slotAddr = vtable + static_cast<uintptr_t>(slotIndex) * sizeof(uintptr_t);
        uintptr_t fnPtr = 0;
        if (!safeRead(slotAddr, fnPtr)) return 0;
        return fnPtr;
    }

    // ── hexDumpWindow ────────────────────────────────────────────────────────
// Dumps [centerAddr - bytesBefore, centerAddr + bytesAfter) as space-separated
// hex bytes into outBuf. Unreadable bytes show as "??". Diagnostic-only —
// used for LOG_TRACE offset verification, not on any hot path.
    inline void hexDumpWindow(uintptr_t centerAddr, int bytesBefore, int bytesAfter,
        char* outBuf, size_t outBufSize)
    {
        if (!outBuf || outBufSize == 0) return;
        outBuf[0] = '\0';
        uintptr_t start = centerAddr - (uintptr_t)bytesBefore;
        int total = bytesBefore + bytesAfter;
        size_t pos = 0;
        for (int i = 0; i < total && pos + 4 < outBufSize; ++i) {
            uint8_t b = 0;
            bool ok = safeRead(start + (uintptr_t)i, b);
            int n = _snprintf_s(outBuf + pos, outBufSize - pos, _TRUNCATE,
                ok ? "%02X " : "?? ", (unsigned)b);
            if (n > 0) pos += (size_t)n;
        }
    }

    // ── TArrayHeader / readTArrayHeader ─────────────────────────────────────
    // UE5 TArray<T> layout: T* Data (+0x00), int32 Num (+0x08), int32 Max (+0x0C)
    // — 16 bytes total. This reads only the HEADER (pointer + count); the
    // caller is responsible for reading each element from `data` with the
    // correct per-element size/stride and its own safeRead/safeReadBytes
    // calls (element layout varies per TArray<T> instantiation, there's no
    // generic way to read elements without knowing T).
    struct TArrayHeader {
        uintptr_t data = 0;
        int32_t   num  = 0;
    };

    inline bool readTArrayHeader(uintptr_t baseAddr, TArrayHeader& out, int32_t maxSane = 100000)
    {
        if (!baseAddr) return false;
        uintptr_t dataPtr = 0;
        int32_t   num     = 0;
        if (!safeRead(baseAddr, dataPtr)) return false;
        if (!safeRead(baseAddr + 0x08, num)) return false;
        if (num < 0 || num > maxSane) return false;
        if (num > 0 && !dataPtr) return false;
        out.data = dataPtr;
        out.num  = num;
        return true;
    }

} // namespace ETUM::mem
