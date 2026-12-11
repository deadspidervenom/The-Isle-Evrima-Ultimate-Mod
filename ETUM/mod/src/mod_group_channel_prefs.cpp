// ============================================================
// [ETUMMOD] FILE: mod_group_channel_prefs.cpp
// PURPOSE: Real. See mod_group_channel_prefs.h.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <unordered_map>
#include <mutex>

#include "mod_group_channel_prefs.h"

namespace ETUM::group_channel_prefs {

namespace {
    std::mutex                            s_mtx;
    std::unordered_map<std::wstring, bool> s_wants;
}

void SetWantsGroupChannel(const std::wstring& steamId64, bool wants)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    s_wants[steamId64] = wants;
}

bool GetWantsGroupChannel(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    auto it = s_wants.find(steamId64);
    return it != s_wants.end() && it->second;
}

void ClearPref(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    s_wants.erase(steamId64);
}

} // namespace ETUM::group_channel_prefs
