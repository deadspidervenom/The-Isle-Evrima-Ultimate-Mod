#pragma once
//
// Player-density heatmap, built from server-side movement trails.
//
// ── Why the trails are built HERE and not uploaded by the client ─────────
//
// The obvious design is for each companion client to send up the trail it
// already draws for its own dino. It is also the wrong one, and quietly so:
// a client can only report itself, and only while the app is open. The
// heatmap would then show where COMPANION USERS have been, not where
// players have been, and the difference is invisible on the map — a hotspot
// would mean "app adoption is high here" as much as "people are here". On a
// server where a third of players run the app you would be looking at a
// third of the truth with no way to tell.
//
// The server already has what is needed. handleGetLiveMapPositions walks
// ETUM::g_presence.allSteamIds() and reads each player's position out of
// g_snapshots — every player, app or no app, at heartbeat cadence. Trails
// built from that source cover the whole server by construction, and no new
// client command, no new trust boundary, and no upload path has to exist.
//
// The client keeps its own local trail for its own dino. That is a
// different feature with a different purpose (where have *I* been) and is
// left alone.
//
// ── Shape ───────────────────────────────────────────────────────────────
//
// Per player: a bounded ring of recent world positions, cleared when the
// dino dies — matching the client trail's own lifetime rule, because a
// heatmap that remembers a dead dino's path is showing a place nobody is.
//
// Per cell: the number of DISTINCT players whose trail passed within the
// stamp radius. Distinct players, not samples — otherwise one person
// standing still for an hour outweighs twenty passing through, which
// inverts the entire point.
//
#include <cstdint>
#include <string>
#include <vector>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <mutex>

namespace ETUM::companion {

/// One occupied cell of the density grid, in world units at its centre.
struct HeatCell {
    double  worldX = 0;
    double  worldY = 0;
    /// Distinct players whose trail passed within the stamp radius.
    int32_t players = 0;
    /// Index into the configured threshold list — the colour band. -1 means
    /// below the first threshold, in which case the cell is not emitted at
    /// all and never reaches a client.
    int32_t tier = -1;
};

class HeatmapTracker {
public:
    /// Called from the heartbeat with one player's current position. Cheap
    /// enough to call every refresh: it appends at most one point and only
    /// when the player has actually moved a cell's worth.
    void Observe(const std::wstring& steamId64, double worldX, double worldY, bool isAlive);

    /// Drops a player's trail entirely — death, disconnect, or eviction.
    void Clear(const std::wstring& steamId64);

    /// Rebuilds and returns the occupied cells at or above the first
    /// threshold. Empty when nowhere on the map is busy enough, which is
    /// the normal state on a quiet server and is not an error.
    std::vector<HeatCell> Build();

    /// Thresholds are the colour bands: a cell with at least thresholds[0]
    /// distinct players is tier 0, at least thresholds[1] is tier 1, and so
    /// on. Below thresholds[0] the cell is not emitted.
    ///
    /// The first threshold is what makes a single wanderer invisible, which
    /// is the whole safety property here: one player alone can never be
    /// located by this layer, however long they stand still.
    void Configure(std::vector<int32_t> thresholds, double cellSize, double stampRadius);

    /// Largest configured threshold, for the client's legend.
    std::vector<int32_t> Thresholds();


private:
    struct Trail {
        std::deque<std::pair<double, double>> points;
        double lastX = 0, lastY = 0;
        bool   seeded = false;
    };

    std::mutex m_mtx;
    std::unordered_map<std::wstring, Trail> m_trails;

    // Defaults are overwritten by Configure from companion.ini at startup.
    std::vector<int32_t> m_thresholds{ 10, 25, 50, 100, 200 };
    double m_cellSize    = 5000.0;   // world units per grid cell
    double m_stampRadius = 7500.0;   // "a decent radius around trails"

    /// Ring length per player. At heartbeat cadence with one point per cell
    /// of movement, this is a long walk, not a long time — a player who
    /// stops contributes nothing further, which is the intent.
    // Was kMaxTrailPoints. Now companion.ini [map]
    // heatmap_max_trail_points — purely presentational, so an operator
    // has a real reason to change it.

};

extern HeatmapTracker g_heatmap;

} // namespace ETUM::companion
