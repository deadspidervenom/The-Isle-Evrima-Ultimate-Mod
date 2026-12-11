#include "mod_heatmap.h"
#include "mod_companion_config.h"   // heatmapMaxTrailPoints
#include "mod_logger.h"

#include <cmath>
#include <algorithm>
#include <functional>   // std::hash — CellHash

namespace ETUM::companion {

HeatmapTracker g_heatmap;

void HeatmapTracker::Configure(std::vector<int32_t> thresholds, double cellSize, double stampRadius)
{
    std::lock_guard<std::mutex> lk(m_mtx);

    // A malformed config must not be able to remove the "one player is
    // invisible" property. An empty or non-positive threshold list would
    // make tier 0 start at one player, so it is rejected rather than
    // clamped silently to something surprising.
    if (!thresholds.empty() && thresholds.front() >= 2) {
        std::sort(thresholds.begin(), thresholds.end());
        m_thresholds = std::move(thresholds);
    } else {
        LOG_WARN("[Heatmap] Ignoring thresholds: the first must be >= 2, or a lone "
                 "player would be visible. Keeping %d as the floor.", m_thresholds.front());
    }

    if (cellSize    > 100.0)  m_cellSize    = cellSize;
    if (stampRadius > 100.0)  m_stampRadius = stampRadius;

    LOG_DIAG("[Heatmap] Configured: cell=%.0f stamp=%.0f thresholds=%zu (floor=%d).",
        m_cellSize, m_stampRadius, m_thresholds.size(), m_thresholds.front());
}

std::vector<int32_t> HeatmapTracker::Thresholds()
{
    std::lock_guard<std::mutex> lk(m_mtx);
    return m_thresholds;
}

void HeatmapTracker::Observe(const std::wstring& steamId64, double worldX, double worldY, bool isAlive)
{
    std::lock_guard<std::mutex> lk(m_mtx);

    // Death wipes the trail, same rule the client's own trail follows. A
    // heatmap that remembers a dead dino's path is pointing at a place
    // nobody is, and on a server with any churn that is most of the map.
    if (!isAlive) {
        m_trails.erase(steamId64);
        return;
    }

    auto& t = m_trails[steamId64];

    // One point per cell of movement, not one per heartbeat. Without this a
    // stationary player would pile hundreds of identical points into the
    // same cell — harmless for the density count, which is by distinct
    // player, but it would fill the ring and evict the actual journey.
    if (t.seeded) {
        const double dx = worldX - t.lastX;
        const double dy = worldY - t.lastY;
        if ((dx * dx + dy * dy) < (m_cellSize * m_cellSize)) return;
    }

    t.points.emplace_back(worldX, worldY);
    t.lastX = worldX;
    t.lastY = worldY;
    t.seeded = true;

    while (t.points.size() > (size_t)ETUM::companion::g_companionCfg.heatmapMaxTrailPoints) t.points.pop_front();
}

void HeatmapTracker::Clear(const std::wstring& steamId64)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    m_trails.erase(steamId64);
}

std::vector<HeatCell> HeatmapTracker::Build()
{
    std::lock_guard<std::mutex> lk(m_mtx);

    if (m_trails.empty() || m_thresholds.empty()) return {};

    // Cell key -> the distinct players that touched it. A set, not a
    // counter: one player's trail crosses a cell many times and must still
    // count once, or a single player pacing back and forth would light up
    // the map as if a crowd were there.
    struct CellKey {
        int64_t cx, cy;
        bool operator==(const CellKey& o) const { return cx == o.cx && cy == o.cy; }
    };
    struct CellHash {
        size_t operator()(const CellKey& k) const {
            return std::hash<int64_t>()(k.cx * 73856093LL ^ k.cy * 19349663LL);
        }
    };

    std::unordered_map<CellKey, std::unordered_set<const std::wstring*>, CellHash> grid;

    // How many cells the stamp radius reaches in each direction.
    const int reach = (int)std::ceil(m_stampRadius / m_cellSize);
    const double r2 = m_stampRadius * m_stampRadius;

    for (const auto& kv : m_trails) {
        const std::wstring* who = &kv.first;

        for (const auto& pt : kv.second.points) {
            const int64_t bx = (int64_t)std::floor(pt.first  / m_cellSize);
            const int64_t by = (int64_t)std::floor(pt.second / m_cellSize);

            // Stamp a disc, not a square: the corners of a square stamp
            // would push the shape's outline out into a visible grid
            // pattern once cells merge.
            for (int oy = -reach; oy <= reach; ++oy) {
                for (int ox = -reach; ox <= reach; ++ox) {
                    const double ccx = (bx + ox + 0.5) * m_cellSize;
                    const double ccy = (by + oy + 0.5) * m_cellSize;
                    const double dx = ccx - pt.first;
                    const double dy = ccy - pt.second;
                    if ((dx * dx + dy * dy) > r2) continue;

                    grid[CellKey{ bx + ox, by + oy }].insert(who);
                }
            }
        }
    }

    // Emit only cells at or above the first threshold. Everything quieter
    // never leaves the server at all — this is where the "one player alone
    // is invisible" rule is actually enforced, rather than in the client's
    // rendering where a toggle could undo it.
    std::vector<HeatCell> out;
    out.reserve(64);

    for (const auto& kv : grid) {
        const int32_t n = (int32_t)kv.second.size();
        if (n < m_thresholds.front()) continue;

        int32_t tier = 0;
        for (size_t i = 0; i < m_thresholds.size(); ++i)
            if (n >= m_thresholds[i]) tier = (int32_t)i;

        HeatCell c;
        c.worldX  = (kv.first.cx + 0.5) * m_cellSize;
        c.worldY  = (kv.first.cy + 0.5) * m_cellSize;
        c.players = n;
        c.tier    = tier;
        out.push_back(c);
    }

    return out;
}


} // namespace ETUM::companion