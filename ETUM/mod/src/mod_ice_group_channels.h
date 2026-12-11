#pragma once
// ============================================================
// PURPOSE: — creates/tears down per-group Mumble sub-channels on
//          demand (rather than requiring an admin to pre-create every
//          possible "EVRIMA Group-<id>" channel by hand), each cloned from
//          the admin's own Alive channel (ACL + a fresh per-group
//          password — see mod_ice_channel_bootstrap.h and
//          IceClient::createChannelFromTemplate) so only a player this
//          server actually moves in — i.e. an actual current group member
//          — can get in.
//
// Notes:
//   Status: both EnsureGroupChannelExists() and
//   RemoveGroupChannelIfEmpty() are real. Creation clones Alive
//   via createChannelFromTemplate and parents as Alive's sibling
//   (mod_ice_channel_bootstrap.h's aliveParentId), not root.
//   Removal is gated on isChannelEmpty, a Server::getUsers()
//   occupancy check — see mod_ice_client.cpp.
//   Trigger: group channels are NOT auto-moved into (removed from
//   plg_channel.cpp's ChannelRouter at the project's explicit
//   request — grouped-alive players route to the plain alive
//   channel like everyone else). Joining/leaving a group's
//   channel is meant to be the player's own choice, via a button
//   in the companion app — not yet built. This subsystem's job is
//   only to make sure the channel (and its password, see
//   GetGroupChannelPassword) exists and is ready by the time a
//   player might want to join it, not to move anyone into it.
//   Teardown: when a group's member count (as tracked by the
//   existing heartbeat position poll's per-player GroupId reads)
//   drops to zero, RemoveGroupChannelIfEmpty tears the channel
//   down (after confirming via isChannelEmpty that no real Mumble
//   user is still sitting in it).
// ============================================================

#include <cstdint>
#include <string>

namespace ETUM::ice::group_channels {

// Ensures a Mumble channel named "<group_channel_prefix><groupId>" exists
// as Alive's sibling, cloned from Alive's ACL with a fresh per-group
// password (see GetGroupChannelPassword), creating it via Ice if missing.
// Returns true if the channel exists or was created; false on failure
// (logged) — including if mod_ice_channel_bootstrap.h hasn't resolved
// Alive yet, since there's nothing to clone from until it has.
bool EnsureGroupChannelExists(int32_t groupId);

// Removes the Mumble channel for `groupId` if it exists and is currently
// empty. Safe to call speculatively (e.g. from the same periodic sweep
// that already tracks group membership) — a non-empty or already-absent
// channel is a silent no-op, not an error.
bool RemoveGroupChannelIfEmpty(int32_t groupId);

// The password every group channel shares (NOT unique per group — see
// mod_ice_channel_bootstrap.h's BootstrapResult::groupChannelPassword and
// its note for why). Returns false only if groupId has no known
// channel at all (never created, or already torn down) — otherwise always
// succeeds, since the password itself is resolved once for the whole
// server session, not per group. For delivering to the actual current
// member(s) of this group via the STATE/GETPOS feed — never broadcast to
// players outside the group.
bool GetGroupChannelPassword(int32_t groupId, std::string& outPassword);

// Call periodically (e.g. from mod_heartbeat.cpp's existing 15-second
// presence cycle) with the current set of distinct non-zero GroupIds seen
// across all polled players this tick. Diffs against the previously-known
// set to decide which channels need creating vs. tearing down.
void ReconcileGroupChannels(const int32_t* activeGroupIds, size_t count);

} // namespace ETUM::ice::group_channels
