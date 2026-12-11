#pragma once
// ============================================================
// PURPOSE: Player-authored map waypoints, shared with the
//          author's party — ADD_WAYPOINT / DELETE_WAYPOINT /
//          GET_WAYPOINTS.
//
// Notes:
//   Stored PER PLAYER, at players\<steamId>\waypoints.ndjson,
//   alongside that player's live_dino.json and dino_snapshots —
//   not in one server-wide file. Keeps a player's own data
//   together, makes "delete this player's data" a folder delete,
//   and means one player's corrupt file can't affect anyone else.
//   Same standalone-small-store shape as PartyCodeStore
//   (mod_party.h) and BanRegistry (mod_companion_bans.h): one
//   file, one mutex, not routed through PlayerStore's
//   player_data.json merge queue. Waypoints are rare-write (a
//   player drops one occasionally) and don't need per-session
//   history, so that machinery would be disproportionate.
//   Stored as NDJSON (one flat record per line) rather than the
//   single nested JSON object the other registries use, because
//   json::ParseFlatObject cannot descend into nested objects or
//   arrays and a waypoint needs five fields. One record per line
//   keeps every line flat and parseable by the existing helper,
//   and matches the NDJSON convention already used by the wire
//   protocol.
//   Thread-safe via one mutex — same "any IOCP thread may call
//   this" contract as every other companion-side registry.
//   VISIBILITY IS TWO-PART. The waypoint itself carries a
//   `shared` flag — the project's own intent, which IS durable and
//   so IS stored. Whether a given viewer may see a shared
//   waypoint is resolved live in handleGetWaypoints against the
//   party relationship, because THAT changes constantly (GroupId
//   comes from the per-tick snapshot) while the project's intent
//   does not. Baking a viewer list into the record at save time
//   would go stale the moment someone left the group.
//   Default is NOT shared: a waypoint is private unless the
//   author opts in.
//   Coordinates are stored in RAW WORLD UNITS, the same space
//   GET_LIVE_MAP_POSITIONS reports and the same space the game's
//   own Asset Location box shows (X = "Long", Y = "Lat"). They
//   are deliberately NOT stored as map-image pixels: the pixel
//   mapping depends on the client's MAP_BOUNDS calibration
//   constants, which have already been re-derived once and would
//   silently invalidate every saved waypoint if they changed
//   again.
// ============================================================
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>
#include <mutex>

namespace ETUM::companion {

struct Waypoint {
    uint64_t     id = 0;          // unique within this server, monotonic
    std::wstring label;           // player-supplied, length-capped on add
    double       worldX = 0.0;    // raw world units — see
    double       worldY = 0.0;
    long long    createdAtMs = 0;
    bool         shared = false;  // author opted into party visibility — see
};

class WaypointStore {
public:
    // Files are per player and loaded lazily on first access, so there is
    // no server-wide Load at startup — nothing to scan, and a player who
    // never logs in costs nothing.
    //
    // ids are unique per player rather than server-wide now that storage
    // is per-file; DELETE/SET_SHARED are always scoped to the caller, so
    // an id only ever has to be unambiguous within one player's set.

    // Returns 0 on rejection (empty label, at the per-player cap, or a
    // non-finite coordinate), otherwise the new waypoint's id.
    // maxPerPlayer is passed in rather than read from config here so the
    // store stays free of config coupling, matching the other registries.
    // outWasDuplicate is set when this add was collapsed onto an existing,
    // effectively-identical waypoint instead of creating a new one — see
    // the implementation for why that suppression exists at all.
    uint64_t Add(const std::wstring& steamId64, const std::wstring& label,
                 double worldX, double worldY, bool shared, size_t maxPerPlayer,
                 bool* outWasDuplicate = nullptr);

    // Toggles the project's sharing intent. Scoped to the owner for the
    // same reason Delete is: a player can never change the visibility of
    // someone else's marker. Returns false if the id isn't theirs.
    bool SetShared(const std::wstring& steamId64, uint64_t id, bool shared);

    // Only deletes if the waypoint belongs to steamId64 — a player can
    // never delete a party member's marker. Returns false if not found
    // OR not owned, deliberately without distinguishing the two, so this
    // can't be used to probe for other players' waypoint ids.
    bool Delete(const std::wstring& steamId64, uint64_t id);

    std::vector<Waypoint> GetForPlayer(const std::wstring& steamId64) const;

    // Removes every waypoint belonging to a player. Not called on
    // disconnect — waypoints persist across sessions by design, the same
    // way a party code does — this exists for admin cleanup.
    void ClearPlayer(const std::wstring& steamId64);

private:
    // Both require m_mtx held. loadPlayer is a no-op once that player is
    // already in the cache.
    void loadPlayer(const std::wstring& steamId64);
    bool persistPlayer(const std::wstring& steamId64);
    static std::wstring pathFor(const std::wstring& steamId64);

    mutable std::mutex                                          m_mtx;
    std::unordered_map<std::wstring, std::vector<Waypoint>>     m_byPlayer;
    std::unordered_map<std::wstring, uint64_t>                  m_nextId;
    std::unordered_map<std::wstring, bool>                      m_loaded;
};

extern WaypointStore g_waypoints;

} // namespace ETUM::companion
