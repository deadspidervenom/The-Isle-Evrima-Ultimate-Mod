#pragma once
// mod_snapshot.h — IsleETUM per-player positional snapshot store
//
// SnapshotStore holds the latest ETUMPlayerState for every online player,
//         keyed by SteamID64 wstring. Written by the position poll thread; read
//         by TCP GETPOS handlers on any IOCP thread.
//
// Uses shared_mutex (readers lock shared, writer locks exclusive) so
//         up to 500 simultaneous GETPOS reads never block each other. The poll
//         thread takes exclusive lock only for the brief update operation.
//
// Pre-allocates storage for 512 players on construction.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <shared_mutex>
#include <unordered_map>
#include <string>
#include <optional>

// Import shared types (ETUMPlayerState POD)
#include "../../Shared/shared_types.h"

namespace ETUM {

class SnapshotStore {
public:
    SnapshotStore();

    // ── Writer (position poll thread — exclusive lock) ─────────────────────

    // Insert or replace snapshot for a steam ID.
    void update(const std::wstring& steamId64, const ETUMPlayerState& state);

    // Remove all snapshots — called on clean shutdown.
    void clear();

    // Remove a single entry (player disconnected).
    void remove(const std::wstring& steamId64);

    // ── Reader (any IOCP thread — shared lock) ─────────────────────────────

    // Returns nullopt when steamId64 is not in the store.
    std::optional<ETUMPlayerState> get(const std::wstring& steamId64) const;

    // Returns current entry count.
    size_t size() const;

private:
    mutable std::shared_mutex m_mtx;
    std::unordered_map<std::wstring, ETUMPlayerState> m_map;
};

// Single global instance — extern; defined in mod_snapshot.cpp.
extern SnapshotStore g_snapshots;

} // namespace ETUM
