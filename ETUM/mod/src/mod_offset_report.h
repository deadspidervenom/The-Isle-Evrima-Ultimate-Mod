#pragma once
// ============================================================
// PURPOSE: Writes reports\offset_health.txt at startup — every scan target
//          with whether it resolved, plus the offsets this build depends on
//          and where each came from.
//
// Notes:
//   WHY THIS EXISTS. Core Principle 5 commits this project to
//   updating offsets BY HAND from UE4SS dumps after every game
//   patch. Until now, a broken offset surfaced as a feature quietly
//   misbehaving, with the only evidence a LOG_WARN buried in a
//   server log that also contains everything else. "Something broke
//   since the update" had no faster answer than reading the whole
//   log.
//
//           This turns that into one file that says which four things need
//           re-dumping.
//   A FILE, NOT A PANEL. The project's own call, and the better one:
//   a file survives the server failing to start, which is exactly
//   when it is most needed. A companion panel requires a running
//   server, a working TCP listener, and an authenticated admin —
//   three things a bad offset can take out.
//   IT COVERS MORE THAN THE SCANNER. Three tiers of offset feed
//   this build and all three break on a patch:
//             1. UFunction scan targets  — resolved at runtime, so their
//                                          state is genuinely known.
//             2. offsets.ini class fields — admin-editable, so the report
//                                          shows the value in use.
//             3. constexpr struct layouts — mod_dino_apply.cpp's spawn::
//                                          block. NOT admin-editable and
//                                          deliberately so (an admin cannot
//                                          verify a struct offset), but
//                                          nothing listed them anywhere,
//                                          which was the real gap.
//   Tier 3 cannot be validated at runtime — it is reported as a
//   manifest to re-check, not as a pass/fail.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <string>

namespace ETUM {

struct ScanResults;   // mod_offset_scanner.h

namespace offset_report {

/// Writes the report to <reportsDir>\offset_health.txt, overwriting any
/// previous one — this describes THIS process's startup, so keeping history
/// would only invite reading a stale one after a patch.
///
/// Called once, after FindNativeBodies and before hooks are installed, so
/// the file exists even if a later install step crashes the process.
///
/// Never throws and never blocks startup: a report that can't be written is
/// a warning, not a failure. Returns false in that case.
bool WriteReport(const ScanResults& scan, const std::wstring& reportsDir);

} // namespace offset_report
} // namespace ETUM
