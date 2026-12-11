#pragma once
// ============================================================
// PURPOSE: — wraps the cipher-encoded blob (Shared/shared_cipher.h,
//          in the [isle-ETUM]/[/isle-ETUM] delimiters before it
//          is published as the Mumble root channel description,
//          and periodically self-checks that the published description
//          still round-trips correctly, re-publishing if something (an
//          admin, another plugin) has stomped on it.
//
// Notes:
//   Status: real. Layering, in order:
//             1. Plain payload: "host=..;port=..;server_id=.."
//             2. Shared/shared_cipher.h EncodeServerBlob() → obfuscated blob
//             3. Shared/shared_obfuscation.h WrapForPublish() wraps that
//                blob in [isle-ETUM] / [/isle-ETUM] delimiter tags. Used to
//                also wrap each character of the blob in its own
//                alternating <span style="color:#000000">/<span style=
//                "color:#FFFFFF"> tag as visual camouflage — removed,
//                see shared_obfuscation.h's own comment: the
//                resulting description was large enough to reliably miss
//                the Mumble Plugin API's blob-sync window on the client
//                side, which was the actual cause of persistent discovery
//                failures.
//   Decoding on the client side (plg_host_discovery.h) reverses
//   steps 3→2 in that order using the SAME shared_obfuscation.h /
//   shared_cipher.h functions — see those headers for why the
//   wrap/unwrap and cipher logic itself lives in Shared/ rather
//   than being duplicated per-binary.
//   Self-heal: every g_cfg.iceObfuscationRecheckIntervalSec seconds
//   (default 300 — see mod_config.h), re-fetch the live root channel
//   description via mod_ice_client.h and call
//   ETUM::cipher::VerifyRoundTrip() against the expected payload. If
//   it no longer round-trips (someone/something changed the
//   description), re-publish and log at BASIC — this should be rare
//   and worth an operator's attention when it happens.
// ============================================================

#include <string>

namespace ETUM::ice::obfuscation {

// Thin re-exports of Shared/shared_obfuscation.h's functions, kept here so
// every OTHER mod_ice_*.cpp file only needs to include THIS header (not
// reach into Shared/ directly) — see .cpp for the one-line forwards.
std::string WrapForPublish(const std::string& blob);
std::string UnwrapPublished(const std::string& fullDescription);

// Starts the self-heal recheck timer. Call once after mod_ice_client.h's
// IceClient reports its first successful connect.
void StartSelfHealTimer();
void StopSelfHealTimer();

} // namespace ETUM::ice::obfuscation
