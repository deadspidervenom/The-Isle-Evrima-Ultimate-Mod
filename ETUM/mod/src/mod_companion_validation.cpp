// ============================================================
// PURPOSE: ValidationMiddleware + ConnectionRateLimiter implementation.
//          See mod_companion_validation.h.
// ============================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdio>

#include "mod_companion_validation.h"
#include "mod_companion_credentials.h"   // AppendSharedSuspiciousLog, PersonalSuspiciousLogPath
#include "mod_companion_config.h"
#include "mod_logger.h"

namespace ETUM::companion {

    ValidationMiddleware   g_companionValidation;
    ConnectionRateLimiter   g_companionRateLimiter;

    // ── Local helpers ─────────────────────────────────────────────────────────

    static std::string WideToNarrow(const std::wstring& ws)
    {
        std::string out;
        out.reserve(ws.size());
        for (wchar_t c : ws) out.push_back((char)(c & 0x7F));
        return out;
    }

    static std::string UtcNowIso()
    {
        SYSTEMTIME st;
        GetSystemTime(&st);
        char buf[32];
        snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return buf;
    }

    static const char* ReasonName(ViolationReason r)
    {
        switch (r) {
        case ViolationReason::OutOfBounds: return "OUT_OF_BOUNDS";
        case ViolationReason::TooFrequent: return "TOO_FREQUENT";
        case ViolationReason::Malformed:   return "MALFORMED";
        default:                           return "UNKNOWN";
        }
    }

    // ── ValidationMiddleware ──────────────────────────────────────────────────

    void ValidationMiddleware::Init(const std::wstring& sharedLogPath, const std::wstring& reportsDir)
    {
        m_sharedLogPath = sharedLogPath;
        m_reportsDir = reportsDir;
        m_initialized = true;
    }

    void ValidationMiddleware::RegisterRule(const ValidationRule& rule)
    {
        std::lock_guard<std::mutex> lk(m_rulesMtx);
        m_rules[rule.name] = rule;
    }

    // Now takes `ip` — this is what lets the personal-log path be built
    // as reports\<ip>\<steamid>_suspicious_activity.log via
    // PersonalSuspiciousLogPath (mod_companion_credentials.h), matching the
    // same per-IP report layout used by the login-time checks.
    void ValidationMiddleware::LogViolation(const std::wstring& steamId64, const std::string& ip,
        const std::string& ruleName, ViolationReason reason, double value)
    {
        if (!m_initialized) {
            LOG_WARN("ValidationMiddleware::LogViolation called before Init()");
            return;
        }

        std::string narrowSteam = WideToNarrow(steamId64);
        std::string now = UtcNowIso();

        char sharedLine[320];
        snprintf(sharedLine, sizeof(sharedLine),
            "[%s] VALIDATION_FAIL steam=%s ip=%s rule=%s reason=%s (see reports\\%s\\%s_suspicious_activity.log)",
            now.c_str(), narrowSteam.c_str(), ip.c_str(), ruleName.c_str(), ReasonName(reason),
            ip.c_str(), narrowSteam.c_str());
        AppendSharedSuspiciousLog(m_sharedLogPath, sharedLine);

        std::wstring path = PersonalSuspiciousLogPath(m_reportsDir, ip, steamId64);

        bool shouldWritePersonal = true;
        {
            std::lock_guard<std::mutex> lk(m_personalLogMtx);
            uint64_t now64 = GetTickCount64();
            auto it = m_lastPersonalLogMs.find(steamId64);
            int limitSec = g_companionCfg.suspiciousPersonalLogRateLimitSec > 0
                ? g_companionCfg.suspiciousPersonalLogRateLimitSec : 30;
            if (it != m_lastPersonalLogMs.end() && (now64 - it->second) < (uint64_t)limitSec * 1000ULL)
                shouldWritePersonal = false;
            else
                m_lastPersonalLogMs[steamId64] = now64;
        }

        if (shouldWritePersonal) {
            char personalLine[384];
            snprintf(personalLine, sizeof(personalLine),
                "[%s] rule=%s reason=%s value=%.4f", now.c_str(), ruleName.c_str(), ReasonName(reason), value);
            size_t slash = path.find_last_of(L'\\');
            if (slash != std::wstring::npos) CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);
            HANDLE hFile = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                std::string data = personalLine + std::string("\r\n");
                DWORD written = 0;
                WriteFile(hFile, data.c_str(), (DWORD)data.size(), &written, nullptr);
                CloseHandle(hFile);
            }
        }
    }

    // Now takes `ip` (matches header) and forwards it to LogViolation.
    bool ValidationMiddleware::Validate(const std::wstring& steamId64, const std::string& ip,
        const std::string& ruleName, double value)
    {
        ValidationRule rule;
        {
            std::lock_guard<std::mutex> lk(m_rulesMtx);
            auto it = m_rules.find(ruleName);
            if (it == m_rules.end()) {
                // No rule registered for this name — only a few commands
                // have rules so far; treat as pass-through rather than a false failure,
                // but log at DIAG so a missing rule registration is visible
                // once real commands start calling this.
                LOG_DIAG("ValidationMiddleware::Validate: no rule registered for '%s' — allowing",
                    ruleName.c_str());
                return true;
            }
            rule = it->second;
        }

        if (value < rule.minValue || value > rule.maxValue) {
            LogViolation(steamId64, ip, ruleName, ViolationReason::OutOfBounds, value);
            return false;
        }

        if (rule.minIntervalMs > 0) {
            std::string key = WideToNarrow(steamId64) + "|" + ruleName;
            std::lock_guard<std::mutex> lk(m_rateMtx);
            uint64_t now = GetTickCount64();
            auto it = m_lastSeenMs.find(key);
            if (it != m_lastSeenMs.end() && (now - it->second) < (uint64_t)rule.minIntervalMs) {
                LogViolation(steamId64, ip, ruleName, ViolationReason::TooFrequent, value);
                return false;
            }
            m_lastSeenMs[key] = now;
        }

        return true;
    }

    // Now takes `ip` (matches header) and forwards it to LogViolation.
    bool ValidationMiddleware::ValidateShape(const std::wstring& steamId64, const std::string& ip,
        const std::string& ruleName, bool shapeOk)
    {
        if (shapeOk) return true;
        LogViolation(steamId64, ip, ruleName, ViolationReason::Malformed, 0.0);
        return false;
    }

    // ── ConnectionRateLimiter ─────────────────────────────────────────

    bool ConnectionRateLimiter::AllowRequest(const std::string& sessionKey, bool isExemptAdmin,
        int maxPerSec, int maxInFlight)
    {
        if (isExemptAdmin) return true; // documented admin exemption

        std::lock_guard<std::mutex> lk(m_mtx);
        auto& s = m_sessions[sessionKey];
        uint64_t now = GetTickCount64();

        if (now - s.windowStartMs >= 1000ULL) {
            s.windowStartMs = now;
            s.countThisWindow = 0;
        }

        if (s.countThisWindow >= maxPerSec) return false;
        if (s.inFlight >= maxInFlight) return false;

        ++s.countThisWindow;
        return true;
    }

    void ConnectionRateLimiter::BeginInFlight(const std::string& sessionKey)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        ++m_sessions[sessionKey].inFlight;
    }

    void ConnectionRateLimiter::EndInFlight(const std::string& sessionKey)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        auto it = m_sessions.find(sessionKey);
        if (it != m_sessions.end() && it->second.inFlight > 0) --it->second.inFlight;
    }

    void ConnectionRateLimiter::RemoveSession(const std::string& sessionKey)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_sessions.erase(sessionKey);
    }

} // namespace ETUM::companion