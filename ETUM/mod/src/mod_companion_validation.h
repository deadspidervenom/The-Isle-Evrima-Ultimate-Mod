#pragma once
// ============================================================
// PURPOSE: Generic client-data validation middleware
//          and the non-admin/unlinked-session request-rate ceiling.
//
// Notes:
//   Only two field rules are registered so far (ADMIN_ADJUST_POINTS.delta
//   and WATCH_HEARTBEAT.rate). Every command handler added later
//   (e.g. an admin points-adjust command, a dino-save
//   upload) MUST call Validate()/ValidateShape() before applying
//   any state change, and MUST NOT surface which specific check
//   failed back to the client — the project's "nothing happens
//   client-side" requirement. The caller just silently drops the
//   change when Validate() returns false; the specifics live only
//   in the server-side logs this file writes.
//   Two-tier logging,:
//             - FIRST violation ever for a given (steamId, ruleName) pair
//               -> immediate write to that player's own, non-erasable
//               suspicious_activity_personal.log (reports\<ip>\<steamid>_...).
//             - Subsequent violations for the SAME player -> throttled to
//               one additional personal-log write per
//               CompanionConfig::suspiciousPersonalLogRateLimitSec
//               (default 30s) — this bounds log growth from a single
//               misbehaving/buggy client without ever suppressing the
//               block itself (every violation still blocks the change;
//               only the LOGGING is throttled).
//             - The SHARED suspicious_activity.log always gets exactly one
//               pointer line per violation (not full field-level detail —
//               that detail lives only in the personal log), consistent
//               with mod_companion_credentials.h's AppendSharedSuspiciousLog
//               already being used for the login-time cases.
//   Call Init() once at startup (mod_main.cpp integration) with the
//   shared log path and players directory before any Validate()
//   call —.
//   `ip` is threaded through every public entry point here (not just
//   stored once at session-auth time) because the personal-log path
//   is keyed by IP (reports\<ip>\<steamid>_suspicious_activity.log,
//   same layout as the login-time anti-cheat checks in
//   mod_companion_credentials.h) — the caller (mod_companion_server.cpp)
//   already has the session's peerIp on hand for every dispatched
//   command, so passing it through here avoids this class needing
//   its own session-lookup path just to find it again.
// ============================================================
#include <cstdint>
#include <string>
#include <mutex>
#include <unordered_map>

namespace ETUM::companion {

    struct ValidationRule {
        std::string name;                 // e.g. "ADMIN_ADJUST_POINTS.delta"
        double      minValue = -1e18;
        double      maxValue = 1e18;
        int         minIntervalMs = 0;    // 0 = no per-player rate check, bounds only
    };

    enum class ViolationReason : uint8_t { OutOfBounds, TooFrequent, Malformed };

    class ValidationMiddleware {
    public:
        void Init(const std::wstring& sharedLogPath, const std::wstring& reportsDir);

        void RegisterRule(const ValidationRule& rule);

        // Bounds + (optional) per-player rate check for a single named numeric
        // field. Returns true => APPLY the change; false => silently drop it
        // .
        bool Validate(const std::wstring& steamId64, const std::string& ip,
            const std::string& ruleName, double value);

        // For structural/shape violations with no single numeric value to
        // bounds-check (wrong JSON shape, unrecognized enum string, etc.).
        // `shapeOk` is the caller's own pre-computed shape check result.
        bool ValidateShape(const std::wstring& steamId64, const std::string& ip,
            const std::string& ruleName, bool shapeOk);

    private:
        void LogViolation(const std::wstring& steamId64, const std::string& ip,
            const std::string& ruleName, ViolationReason reason, double value);

        std::wstring m_sharedLogPath;
        std::wstring m_reportsDir;
        bool         m_initialized = false;

        std::mutex m_rulesMtx;
        std::unordered_map<std::string, ValidationRule> m_rules;

        std::mutex m_rateMtx;
        std::unordered_map<std::string, uint64_t> m_lastSeenMs; // key: steamId + "|" + ruleName

        std::mutex m_personalLogMtx;
        std::unordered_map<std::wstring, uint64_t> m_lastPersonalLogMs; // per-steamId throttle
    };

    extern ValidationMiddleware g_companionValidation;

    // ── — per-connection request-rate ceiling for non-admin/unlinked sessions ──
    class ConnectionRateLimiter {
    public:
        // Call once per incoming request, before dispatching it. Returns true
        // if the request is allowed to proceed, false if it must be silently
        // dropped (no response sent — matches's "no distinguishing
        // client-visible signal" framing, same spirit as).
        // isExemptAdmin: pass true for sessions whose isAdmin flag is already
        // confirmed.
        bool AllowRequest(const std::string& sessionKey, bool isExemptAdmin,
            int maxPerSec, int maxInFlight);

        void BeginInFlight(const std::string& sessionKey);
        void EndInFlight(const std::string& sessionKey);

        void RemoveSession(const std::string& sessionKey);

    private:
        struct SessionRate {
            uint64_t windowStartMs = 0;
            int      countThisWindow = 0;
            int      inFlight = 0;
        };
        std::mutex m_mtx;
        std::unordered_map<std::string, SessionRate> m_sessions;
    };

    extern ConnectionRateLimiter g_companionRateLimiter;

} // namespace ETUM::companion