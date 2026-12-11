#pragma once
// ============================================================
// [ETUMMOD] FILE: mod_group_channel_prefs.h
// PURPOSE: Tracks whether each player has asked (via the companion app's
//          join/leave button — Account Info page, not yet built when this
//          file was written) to be routed into their group's Mumble
//          channel. Read by mod_tcp_server.cpp's GETPOS/STATE feed
//          (consumed by the plugin's ChannelRouter — see
//          plg_channel.cpp), written by mod_companion_server.cpp's
//          JOIN_GROUP_CHANNEL/LEAVE_GROUP_CHANNEL handlers. Session-only —
//          nothing here is persisted to disk; a fresh login starts at the
//          default (false), same as every other "not asked yet" case.
//
// Notes:
//   Group-channel routing itself is NOT automatic (removed from
//   plg_channel.cpp's ChannelRouter at the project owner's
//   explicit instruction — grouped-alive players route to the
//   plain alive channel by default). This flag is what lets a
//   player opt BACK into their group channel specifically,
//   without the plugin needing to poll the companion server
//   directly — it rides the same STATE line the plugin already
//   polls every GETPOS tick.
// ============================================================

#include <string>

namespace ETUM::group_channel_prefs {

// Sets whether steamId64 currently wants to be routed into their group's
// Mumble channel. Called from mod_companion_server.cpp's
// JOIN_GROUP_CHANNEL/LEAVE_GROUP_CHANNEL handlers.
void SetWantsGroupChannel(const std::wstring& steamId64, bool wants);

// Defaults to false for a steamId64 that's never called SetWantsGroupChannel
// this session (fresh login, or a player who's never touched the button).
bool GetWantsGroupChannel(const std::wstring& steamId64);

// Call on player disconnect/eviction so a reconnecting player starts back
// at the default (false) rather than resuming a stale preference from
// their previous session — same reconnect-hygiene reasoning
// mod_dino_restore.cpp's ClearCaptureTrack already uses for its own
// per-session caches.
void ClearPref(const std::wstring& steamId64);

} // namespace ETUM::group_channel_prefs
