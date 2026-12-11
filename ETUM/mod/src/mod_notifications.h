#pragma once
// ── In-game notifications ───────────────────────────
//
// Shows a real on-screen engine notification to a specific connected
// player, via TIPlayerController::ClientShowNotification (a Client,
// Reliable RPC), called ourselves through the real ProcessEvent — same
// general mechanism this project already proved out for
// SeedZoneNameObjectPtrFromEngine's Conv_StringToText call
// (mod_hooks.cpp), just with real message content instead of an empty
// string, and the target player's own PlayerController as context instead
// of an arbitrary CDO (an RPC needs the specific connection it belongs to).
//
// See mod_game_thread_pump.h for why every ProcessEvent call in here is
// queued rather than made directly: this file's own function is safe to
// call from ANY thread (the companion TCP server, the heartbeat thread,
// wherever a reward or event fires), and the actual engine call happens
// later, on the real game thread, the next time the pump drains.
#include <string>

namespace ETUM {

// Queues an on-screen notification for steamId64. Safe to call from any
// thread. A silent no-op if the player isn't currently connected (no live
// PlayerController), if the required UFunctions never resolved this
// session, or if message is empty — none of those are errors worth
// surfacing to the caller, since a notification is inherently
// best-effort, not a delivery-guaranteed message.
void ShowNotification(const std::wstring& steamId64, const std::wstring& message);

} // namespace ETUM
