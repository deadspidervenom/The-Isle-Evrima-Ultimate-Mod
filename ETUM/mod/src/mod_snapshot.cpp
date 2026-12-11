// mod_snapshot.cpp — IsleETUM per-player positional snapshot store
//
// Implementation for SnapshotStore declared in mod_snapshot.h.
//         See header for threading model and design rationale.
//
// Pre-allocates 512 bucket capacity on construction to avoid
//         rehash-under-lock during normal server operation (500 players).

#include "mod_snapshot.h"

namespace ETUM {

// ── Global instance ─────────────────────────────────────────────────────────────

SnapshotStore g_snapshots;

// ── Construction ────────────────────────────────────────────────────────────────

SnapshotStore::SnapshotStore()
{
    // Reserve 512 buckets upfront. unordered_map load factor < 1, so this
    // handles 500 players without a single rehash in the steady state.
    m_map.reserve(512);
}

// ── Writer operations ────────────────────────────────────────────────────────────

void SnapshotStore::update(const std::wstring& steamId64, const ETUMPlayerState& state)
{
    std::unique_lock<std::shared_mutex> lk(m_mtx);
    m_map[steamId64] = state;
}

void SnapshotStore::remove(const std::wstring& steamId64)
{
    std::unique_lock<std::shared_mutex> lk(m_mtx);
    m_map.erase(steamId64);
}

void SnapshotStore::clear()
{
    std::unique_lock<std::shared_mutex> lk(m_mtx);
    m_map.clear();
}

// ── Reader operations ────────────────────────────────────────────────────────────

std::optional<ETUMPlayerState> SnapshotStore::get(const std::wstring& steamId64) const
{
    std::shared_lock<std::shared_mutex> lk(m_mtx);
    auto it = m_map.find(steamId64);
    if (it == m_map.end()) return std::nullopt;
    return it->second;
}

size_t SnapshotStore::size() const
{
    std::shared_lock<std::shared_mutex> lk(m_mtx);
    return m_map.size();
}

} // namespace ETUM
