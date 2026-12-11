// ============================================================
// PURPOSE: Implementation of the "Advanced_Boom" camera mode. See
//          camerapositionmath.h for the full architecture writeup.
//
// Notes:
//   This file is self-contained on purpose (same convention already
//   used by mod_test_logging.cpp's own curve sampler and
//   mod_chat_hook.cpp's ReadFTextAsString): the small set of
//   GUObjectArray/FName/ProcessEvent helpers needed here are
//   re-implemented locally rather than shared, so this file has no
//   dependency on any other "scanner" module and can't be broken by
//   changes to them.
//   Every ProcessEvent call in this file targets
//   UCurveFloat::GetFloatValue(float) ONLY — a pure data read with
//   no Blueprint graph execution and no game-state mutation. This
//   is why it's safe to call from a background thread here, unlike
//   the general "game thread only" rule this project applies to
//   calling into gameplay UFunctions elsewhere (see
//   mod_chat_hook.h's caution on ReadFTextAsString).
//   Curve VALUES are cached forever, keyed by the curve object's
//   address — once sampled, a given UCurveFloat asset is never
//   re-sampled. Curve POINTERS themselves are re-read from the pawn
//   every call (cheap — 8 pointer reads), so a respawn/redeem that
//   changes species is picked up immediately without any explicit
//   invalidation logic.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <array>
#include <string>
#include <mutex>
#include <unordered_map>
#include <atomic>

#include "mod_camerapositionmath.h"
#include "mod_config.h"
#include "mod_memory.h"
#include "mod_logger.h"
#include "mod_offset_scanner.h"
#include "mod_coord_converter.h"
#include "mod_player_store.h"

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM::cammath {

// =============================================================================
// Local engine-layout constants
// =============================================================================

namespace {

    constexpr int32_t  OBJS_PER_CHUNK   = 65536;
    constexpr uint32_t OFF_OBJS_PTR     = 0x10;   // FUObjectItem** Objects
    constexpr uint32_t OFF_OBJS_NUM     = 0x24;   // int32 NumElements
    constexpr uint32_t OFF_OBJ_FNAME    = 0x18;   // FName.ComparisonIndex
    constexpr uint32_t OFF_OBJ_OUTER    = 0x20;   // UObject* OuterPrivate
    constexpr uint32_t OFF_FUNC_FLAGS   = 0xB0;
    constexpr uint32_t FUNC_CANDIDATE_MASK =
        0x000400u | 0x08000000u | 0x00400000u | 0x00200000u | 0x00100000u | 0x80000000u;

    struct UE_FName   { int32_t Idx; int32_t Number; };
    struct UE_FString { wchar_t* Data; int32_t Num; int32_t Max; };
    typedef void(__fastcall* FNameToStr_t)(const UE_FName*, UE_FString*);
    typedef void(__fastcall* ProcessEventFn)(void*, void*, void*);

    // ── FName::ToString resolution (shared by class-name lookup + the
    //    GetFloatValue disambiguation scan below) ────────────────────────────
    std::atomic<FNameToStr_t> s_fnameToStr{ nullptr };

    void EnsureFNameToStrResolved()
    {
        if (s_fnameToStr.load(std::memory_order_acquire)) return;
        if (!ETUM::g_cfg.offsets.rva_FNameToString) return;
        uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        s_fnameToStr.store(
            reinterpret_cast<FNameToStr_t>(imageBase + ETUM::g_cfg.offsets.rva_FNameToString),
            std::memory_order_release);
    }

    bool FNameMatchesASCII(uint32_t compIdx, const char* target)
    {
        auto toStr = s_fnameToStr.load(std::memory_order_acquire);
        if (!toStr || !target || !compIdx) return false;

        UE_FName   name{ (int32_t)compIdx, 0 };
        UE_FString str{};
        __try { toStr(&name, &str); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }

        if (!str.Data || str.Num <= 1) return false;
        size_t tlen = strlen(target);
        if ((size_t)(str.Num - 1) != tlen) return false;
        for (size_t i = 0; i < tlen; ++i)
            if ((char)str.Data[i] != target[i]) return false;
        return true;
    }

    // Resolves an FName index to a narrow ASCII string. Used only for the
    // best-effort "dino_class" persistence field — never for any decision
    // logic (curve selection is entirely pointer/value driven, not
    // species-name driven, per this file's design).
    std::string ResolveFNameNarrow(uint32_t compIdx)
    {
        auto toStr = s_fnameToStr.load(std::memory_order_acquire);
        if (!toStr || !compIdx) return {};

        UE_FName   name{ (int32_t)compIdx, 0 };
        UE_FString str{};

        // Isolate the SEH-guarded call in its own lambda so this function's
        // `std::string out;` below doesn't share scope with __try (C2712).
        auto CallToStr = [&]() -> bool {
            __try { toStr(&name, &str); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
            };
        if (!CallToStr()) return {};

        if (!str.Data || str.Num <= 1 || str.Num > 256) return {};
        if (!mem::safeReadBytes(reinterpret_cast<uintptr_t>(str.Data),
            (size_t)str.Num * sizeof(wchar_t)))
            return {};

        std::string out;
        out.reserve((size_t)(str.Num - 1));
        for (int i = 0; i < str.Num - 1; ++i)
            out.push_back((char)(str.Data[i] & 0x7F));
        return out;
    }

    std::string ResolveClassName(uintptr_t pawn)
    {
        EnsureFNameToStrResolved();
        if (!pawn) return {};

        uintptr_t classPtr = 0;
        if (!mem::safeRead(pawn + ETUM::g_cfg.offsets.obj_ClassPrivate, classPtr) || !classPtr)
            return {};

        uint32_t nameIdx = 0;
        if (!mem::safeRead(classPtr + OFF_OBJ_FNAME, nameIdx) || !nameIdx)
            return {};

        return ResolveFNameNarrow(nameIdx);
    }

    // ── One-time GUObjectArray scan for UCurveFloat::GetFloatValue ──────────
    // Disambiguated from UCurveVector/UCurveLinearColor's same-named
    // accessor by checking the owning (Outer) class's own FName == "CurveFloat".
    std::atomic<bool> s_curveFuncScanned{ false };
    std::mutex        s_curveFuncScanMtx;
    uintptr_t         s_getFloatValueFuncObj = 0;

    void EnsureCurveFuncScanned()
    {
        if (s_curveFuncScanned.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lk(s_curveFuncScanMtx);
        if (s_curveFuncScanned.load(std::memory_order_acquire)) return; // lost the race

        EnsureFNameToStrResolved();
        if (!s_fnameToStr.load(std::memory_order_acquire) ||
            !ETUM::g_cfg.offsets.rva_GObjects)
        {
            s_curveFuncScanned.store(true, std::memory_order_release);
            return;
        }

        uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        uintptr_t guObjArr  = imageBase + ETUM::g_cfg.offsets.rva_GObjects;

        uintptr_t chunksTablePtr = 0;
        int32_t   numElems       = 0;
        if (!mem::safeRead(guObjArr + OFF_OBJS_PTR, chunksTablePtr) || !chunksTablePtr ||
            !mem::safeRead(guObjArr + OFF_OBJS_NUM, numElems) || numElems <= 0)
        {
            s_curveFuncScanned.store(true, std::memory_order_release);
            LOG_WARN("[AdvancedBoom] GUObjectArray not readable — curve sampling unavailable "
                     "this session");
            return;
        }

        const int32_t itemStride = OffsetScanner::ObjectItemStride(imageBase);

        for (int32_t i = 0; i < numElems; ++i)
        {
            int32_t chunkIdx = i / OBJS_PER_CHUNK;
            int32_t inChunk  = i % OBJS_PER_CHUNK;

            uintptr_t chunkPtr = 0;
            if (!mem::safeRead(chunksTablePtr + (uintptr_t)chunkIdx * sizeof(uintptr_t), chunkPtr) || !chunkPtr)
                continue;

            uintptr_t itemAddr = chunkPtr + (uintptr_t)inChunk * (uintptr_t)itemStride;
            uintptr_t objAddr  = 0;
            if (!mem::safeRead(itemAddr, objAddr) || !objAddr) continue;

            uint32_t funcFlags = 0;
            if (!mem::safeRead(objAddr + OFF_FUNC_FLAGS, funcFlags)) continue;
            if (!(funcFlags & FUNC_CANDIDATE_MASK)) continue;

            uint32_t nameIdx = 0;
            if (!mem::safeRead(objAddr + OFF_OBJ_FNAME, nameIdx) || !nameIdx) continue;
            if (!FNameMatchesASCII(nameIdx, "GetFloatValue")) continue;

            uintptr_t outerObj = 0;
            if (!mem::safeRead(objAddr + OFF_OBJ_OUTER, outerObj) || !outerObj) continue;
            uint32_t outerNameIdx = 0;
            if (!mem::safeRead(outerObj + OFF_OBJ_FNAME, outerNameIdx)) continue;
            if (!FNameMatchesASCII(outerNameIdx, "CurveFloat")) continue;

            s_getFloatValueFuncObj = objAddr;
            LOG_DIAG("[AdvancedBoom] Resolved UCurveFloat::GetFloatValue @ obj=0x%llX",
                     (unsigned long long)objAddr);
            break;
        }

        if (!s_getFloatValueFuncObj)
            LOG_WARN("[AdvancedBoom] UCurveFloat::GetFloatValue not found in GUObjectArray — "
                     "Advanced_Boom will fall back to a flat default distance for every pawn "
                     "this session");

        s_curveFuncScanned.store(true, std::memory_order_release);
    }

    struct GetFloatValueParams { float InTime; float ReturnValue; };

    bool CallGetFloatValue(uintptr_t curveObj, float time, float& outValue)
    {
        if (!curveObj || !s_getFloatValueFuncObj) return false;
        if (!ETUM::g_cfg.offsets.rva_ProcessEvent) return false;
        if (!mem::safeReadBytes(curveObj, 0x10)) return false; // must look like a live UObject

        uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        auto pe = reinterpret_cast<ProcessEventFn>(imageBase + ETUM::g_cfg.offsets.rva_ProcessEvent);

        GetFloatValueParams params{};
        params.InTime = time;

        __try {
            pe(reinterpret_cast<void*>(curveObj),
               reinterpret_cast<void*>(s_getFloatValueFuncObj),
               &params);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            LOG_WARN("[AdvancedBoom] SEH fault calling GetFloatValue on curve 0x%llX",
                     (unsigned long long)curveObj);
            return false;
        }

        outValue = params.ReturnValue;
        return true;
    }

    // ── Curve VALUE cache (address -> 5 sampled floats), forever ────────────
    std::mutex                                          s_curveCacheMtx;
    std::unordered_map<uintptr_t, std::array<float, 5>> s_curveCache;

    constexpr float kAges[5] = { 0.0f, 0.25f, 0.5f, 0.75f, 1.0f };

    bool GetOrSampleCurve(uintptr_t curveObj, std::array<float, 5>& out, bool& wasNew)
    {
        wasNew = false;
        if (!curveObj) return false;

        {
            std::lock_guard<std::mutex> lk(s_curveCacheMtx);
            auto it = s_curveCache.find(curveObj);
            if (it != s_curveCache.end()) { out = it->second; return true; }
        }

        EnsureCurveFuncScanned();
        if (!s_getFloatValueFuncObj) return false;

        std::array<float, 5> samples{};
        for (int i = 0; i < 5; ++i)
        {
            float v = 0.0f;
            if (!CallGetFloatValue(curveObj, kAges[i], v)) return false;
            samples[i] = v;
        }

        {
            std::lock_guard<std::mutex> lk(s_curveCacheMtx);
            s_curveCache[curveObj] = samples;
        }
        out = samples;
        wasNew = true;
        return true;
    }

    // ── Curve pointer slots ─────────────────────────────────────────────────
    enum class Slot : int {
        Horizontal = 0, Downwards, Upwards, Up45,
        HorizontalZoomed, DownwardsZoomed, UpwardsZoomed, Up45Zoomed,
        Count
    };

    struct CurvePointers { uintptr_t p[(int)Slot::Count] = {}; };

    bool ReadCurvePointers(uintptr_t pawn, CurvePointers& out)
    {
        if (!pawn) return false;
        const auto& off = ETUM::g_cfg.offsets;
        bool any = false;
        auto rd = [&](uint32_t offset, Slot slot) {
            uintptr_t v = 0;
            if (mem::safeRead(pawn + offset, v) && v) { out.p[(int)slot] = v; any = true; }
        };
        rd(off.dino_CamCurve_Horizontal,       Slot::Horizontal);
        rd(off.dino_CamCurve_Downwards,        Slot::Downwards);
        rd(off.dino_CamCurve_Upwards,          Slot::Upwards);
        rd(off.dino_CamCurve_Up45,             Slot::Up45);
        rd(off.dino_CamCurve_HorizontalZoomed, Slot::HorizontalZoomed);
        rd(off.dino_CamCurve_DownwardsZoomed,  Slot::DownwardsZoomed);
        rd(off.dino_CamCurve_UpwardsZoomed,    Slot::UpwardsZoomed);
        rd(off.dino_CamCurve_Up45Zoomed,       Slot::Up45Zoomed);
        return any;
    }

    // ── Piecewise-linear interpolation across the 5 fixed age breakpoints ──
    float InterpolateCurve(const std::array<float, 5>& s, float age)
    {
        if (age <= 0.0f) return s[0];
        if (age >= 1.0f) return s[4];
        float scaled = age / 0.25f;          // 0..4
        int   idx    = (int)scaled;
        if (idx >= 4) idx = 3;
        float t = scaled - (float)idx;
        return s[idx] + (s[idx + 1] - s[idx]) * t;
    }

    // ── Piecewise-linear blend across the 4 pitch anchors ───────────────────
    // -90 (Downwards) / 0 (Horizontal) / +45 (Up45) / +90 (Upwards)
    float BlendByPitch(float down, float horiz, float up45, float up90, double pitchDeg)
    {
        if (pitchDeg <= -90.0) return down;
        if (pitchDeg >=  90.0) return up90;
        if (pitchDeg <= 0.0) {
            double t = (pitchDeg + 90.0) / 90.0;
            return (float)(down + (double)(horiz - down) * t);
        }
        if (pitchDeg <= 45.0) {
            double t = pitchDeg / 45.0;
            return (float)(horiz + (double)(up45 - horiz) * t);
        }
        double t = (pitchDeg - 45.0) / 45.0;
        return (float)(up45 + (double)(up90 - up45) * t);
    }

    // ── Zoom step tracking (best-effort stub — see header) ──────────────────
    std::mutex                        s_zoomMtx;
    std::unordered_map<uintptr_t,int> s_zoomSteps;

    // Reserved for future tuning once a live zoom-step source is found.
    // All 1.0 today — deliberately a no-op multiplier until real per-step
    // distance data exists.
    float s_zoomStepDistanceScale[8] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };

    // ── Persistence: camera_curves.json (sibling of player_data.json) ──────
    std::string JsonEscape(const std::string& s)
    {
        std::string out;
        out.reserve(s.size() + 4);
        for (unsigned char c : s) {
            if (c == '"')       out += "\\\"";
            else if (c == '\\') out += "\\\\";
            else if (c < 0x20)  { char b[8]; _snprintf_s(b, sizeof(b), _TRUNCATE, "\\u%04x", c); out += b; }
            else                out += (char)c;
        }
        return out;
    }

    std::string CurveArrayJson(const std::array<float, 5>& s)
    {
        char buf[160];
        _snprintf_s(buf, sizeof(buf), _TRUNCATE,
            "[%.4f,%.4f,%.4f,%.4f,%.4f]", s[0], s[1], s[2], s[3], s[4]);
        return buf;
    }

    void PersistCurveState(const std::wstring& steamId64, uintptr_t pawn,
        const CurvePointers& ptrs,
        const std::array<float, 5>& hs, bool hOk,
        const std::array<float, 5>& ds, bool dOk,
        const std::array<float, 5>& us, bool uOk,
        const std::array<float, 5>& u45s, bool u45Ok,
        const std::array<float, 5>& hzs, bool hzOk,
        const std::array<float, 5>& dzs, bool dzOk,
        const std::array<float, 5>& uzs, bool uzOk,
        const std::array<float, 5>& u45zs, bool u45zOk,
        float age)
    {
        if (steamId64.empty()) return;
        std::string dinoClass = ResolveClassName(pawn);

        SYSTEMTIME st; GetSystemTime(&st);
        char ts[32];
        _snprintf_s(ts, sizeof(ts), _TRUNCATE, "%04d-%02d-%02dT%02d:%02d:%02dZ",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

        std::string json;
        json.reserve(768);
        json += "{\n";
        json += "  \"dino_class\": \"" + JsonEscape(dinoClass.empty() ? "unknown" : dinoClass) + "\",\n";
        json += "  \"age\": " + std::to_string(age) + ",\n";
        json += "  \"sampled_utc\": \"" + std::string(ts) + "\",\n";
        json += "  \"curves\": {\n";

        bool wroteAny = false;
        auto field = [&](const char* name, bool ok, const std::array<float, 5>& s) {
            if (!ok) return;
            if (wroteAny) json += ",\n";
            json += "    \"" + std::string(name) + "\": " + CurveArrayJson(s);
            wroteAny = true;
            };
        field("HorizontalCameraYawOffset", hOk, hs);
        field("DownwardsCameraYawOffset", dOk, ds);
        field("UpwardsCameraYawOffset", uOk, us);
        field("Up45CameraYawOffset", u45Ok, u45s);
        field("HorizontalCameraYawOffsetZoomed", hzOk, hzs);
        field("DownwardsCameraYawOffsetZoomed", dzOk, dzs);
        field("UpwardsCameraYawOffsetZoomed", uzOk, uzs);
        field("Up45CameraYawOffsetZoomed", u45zOk, u45zs);
        json += "\n  }\n}\n";

        (void)ptrs;
        g_playerStore.onCameraCurveState(steamId64, json);
    }

} // anonymous namespace

// =============================================================================
// Public API
// =============================================================================

void SetZoomStep(uintptr_t pawn, int step)
{
    if (!pawn) return;
    if (step < 0) step = 0;
    if (step > 7) step = 7;
    std::lock_guard<std::mutex> lk(s_zoomMtx);
    s_zoomSteps[pawn] = step;
}

int GetZoomStep(uintptr_t pawn)
{
    if (!pawn) return 7; // default/farthest, per confirmed design
    std::lock_guard<std::mutex> lk(s_zoomMtx);
    auto it = s_zoomSteps.find(pawn);
    return (it != s_zoomSteps.end()) ? it->second : 7;
}

void ClearZoomStep(uintptr_t pawn)
{
    if (!pawn) return;
    std::lock_guard<std::mutex> lk(s_zoomMtx);
    s_zoomSteps.erase(pawn);
}

ETUM::Vec3f ComputeAdvancedBoomCameraPos(
    uintptr_t pawn,
    uintptr_t root,
    double pawnX, double pawnY, double pawnZ,
    double pitchDeg, double yawDeg,
    const std::wstring& steamId64,
    float boomHeight)
{
    // ── Step 1: age from RelativeScale3D.X (root component) ────────────────
    float age = 0.0f;
    if (root) {
        double sx = 0.0;
        if (mem::safeRead(root + ETUM::g_cfg.offsets.sc_RelativeScale3D, sx)) {
            age = (float)sx;
            if (age < 0.0f) age = 0.0f;
            if (age > 1.0f) age = 1.0f;
        }
    }

    // ── Step 2: read this pawn's 8 curve pointers ───────────────────────────
    CurvePointers ptrs{};
    bool anyPtr = ReadCurvePointers(pawn, ptrs);

    if (!anyPtr) {
        // Not a dinosaur pawn (e.g. admin free-cam / spectator) or curves not
        // yet resolved this tick — fall back to a flat, safe distance rather
        // than collapsing the camera onto the pawn's exact position.
        return coord::third_person_listener_pos(pawnX, pawnY, pawnZ, pitchDeg, yawDeg,
            300.0f, boomHeight);
    }

    // ── Step 3: pick base vs. zoomed variant per slot (heuristic — see header) ──
    int  zoomStep = GetZoomStep(pawn);
    bool wantZoomed = (zoomStep <= 3);

    auto pick = [&](Slot base, Slot zoomed) -> uintptr_t {
        if (wantZoomed && ptrs.p[(int)zoomed]) return ptrs.p[(int)zoomed];
        return ptrs.p[(int)base];
        };

    uintptr_t hPtr = pick(Slot::Horizontal, Slot::HorizontalZoomed);
    uintptr_t dPtr = pick(Slot::Downwards, Slot::DownwardsZoomed);
    uintptr_t uPtr = pick(Slot::Upwards, Slot::UpwardsZoomed);
    uintptr_t u45Ptr = pick(Slot::Up45, Slot::Up45Zoomed);

    // ── Step 4: sample (or fetch cached) values for each ────────────────────
    std::array<float, 5> hs{}, ds{}, us{}, u45s{};
    bool hOk, dOk, uOk, u45Ok;
    bool newH, newD, newU, newU45;

    hOk = GetOrSampleCurve(hPtr, hs, newH);
    dOk = GetOrSampleCurve(dPtr, ds, newD);
    uOk = GetOrSampleCurve(uPtr, us, newU);
    u45Ok = GetOrSampleCurve(u45Ptr, u45s, newU45);

    // Also sample the raw Zoomed slots directly (independent of pick()'s
    // heuristic above) purely for camera_curves.json persistence, so the file
    // captures whatever Zoomed data the server exposes for this pawn regardless
    // of which variant wantZoomed happened to select this tick.
    std::array<float, 5> hzs{}, dzs{}, uzs{}, u45zs{};
    bool hzOk = false, dzOk = false, uzOk = false, u45zOk = false;
    bool newHz = false, newDz = false, newUz = false, newU45z = false;

    hzOk = GetOrSampleCurve(ptrs.p[(int)Slot::HorizontalZoomed], hzs, newHz);
    dzOk = GetOrSampleCurve(ptrs.p[(int)Slot::DownwardsZoomed], dzs, newDz);
    uzOk = GetOrSampleCurve(ptrs.p[(int)Slot::UpwardsZoomed], uzs, newUz);
    u45zOk = GetOrSampleCurve(ptrs.p[(int)Slot::Up45Zoomed], u45zs, newU45z);

    if (!hOk && !dOk && !uOk && !u45Ok) {
        return coord::third_person_listener_pos(pawnX, pawnY, pawnZ, pitchDeg, yawDeg,
            300.0f, boomHeight);
    }

    // ── Step 5: interpolate each available curve by current age ─────────────
    float horizV = hOk ? InterpolateCurve(hs, age) : 0.0f;
    float downV = dOk ? InterpolateCurve(ds, age) : horizV;
    float upV = uOk ? InterpolateCurve(us, age) : horizV;
    float up45V = u45Ok ? InterpolateCurve(u45s, age) : horizV;

    // ── Step 6: blend by current camera pitch ────────────────────────────────
    float blended = BlendByPitch(downV, horizV, up45V, upV, pitchDeg);

    // ── Step 7: negatives → positive distance ───────────────────────────────
    float distance = std::fabs(blended);

    // ── Step 8: reserved future zoom-step distance scale (all 1.0 today) ────
    int stepClamped = zoomStep < 0 ? 0 : (zoomStep > 7 ? 7 : zoomStep);
    distance *= s_zoomStepDistanceScale[stepClamped];

    // ── Persist on first sighting of any new curve sample (base OR zoomed) ──
    if (newH || newD || newU || newU45 || newHz || newDz || newUz || newU45z) {
        PersistCurveState(steamId64, pawn, ptrs,
            hs, hOk, ds, dOk, us, uOk, u45s, u45Ok,
            hzs, hzOk, dzs, dzOk, uzs, uzOk, u45zs, u45zOk,
            age);
    }

    // ── Persist on first sighting of any new curve sample ───────────────────
if (newH || newD || newU || newU45 || newHz || newDz || newUz || newU45z) {
    PersistCurveState(steamId64, pawn, ptrs,
        hs, hOk, ds, dOk, us, uOk, u45s, u45Ok,
        hzs, hzOk, dzs, dzOk, uzs, uzOk, u45zs, u45zOk,
        age);
}

// ── Step 9: reuse the existing boom-arm rotation math ────────────────────
return coord::third_person_listener_pos(pawnX, pawnY, pawnZ, pitchDeg, yawDeg,
    distance, boomHeight);
}

} // namespace ETUM::cammath
