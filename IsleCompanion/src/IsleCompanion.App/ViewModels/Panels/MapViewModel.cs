using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Text.Json.Nodes;
using System.Threading;
using System.Threading.Tasks;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using Avalonia;
using Avalonia.Media;   // RadialGradientBrush — heat region fill
using Avalonia.Threading;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// live map. Not a WebView; MapView.axaml draws
/// gateway-map.webp (bundled as an Avalonia asset, Assets/gateway-map.webp,
/// full 7800x7817) on a plain Canvas with its own pan/zoom, and this view model's only job
/// is turning GET_LIVE_MAP_POSITIONS responses into pre-computed Dots —
/// see WorldToScreen. All party/species/show-all filtering already
/// happened server-side (handleGetLiveMapPositions) before this view
/// model ever sees a position, so it carries none of that logic itself.
///
/// Polling (not push): background, always running once StartPolling is
/// called once at app composition (MainWindowViewModel), not gated by
/// panel selection any more — see IsActive/StartPolling/PollLoopAsync.
/// Used to fully stop/restart on every
/// panel navigation (StopPolling cancelled the whole loop); now it just
/// throttles to 4x the CURRENT base interval while IsActive is false,
/// computed fresh each tick rather than compounding, and does an instant
/// unthrottled refresh the moment IsActive flips back to true — see
/// PollLoopAsync's own comment. This keeps trail recording running in the
/// background too (no separate change needed there — it already just
/// rides this same loop) and removes the load-lag that used to show up
/// the moment this panel was first opened. IsActive today just mirrors
/// "is this panel the one on screen", same as StartPolling/StopPolling
/// used to be gated — but it's a settable property specifically so a
/// future always-visible mini-map overlay can also flip it true without
/// this class needing to know that overlay exists.
/// other panel in this app, rather than a dedicated push channel — a few
/// seconds of staleness on a map is unlikely to matter, and this avoids
/// making the server track "who currently has the map open" at all.
/// </summary>
public sealed partial class MapViewModel : PanelViewModelBase
{
    public override string Title => "Map";
    public override string IconKey => "MapOutline";
    // Whole-map gate — turning FeatureId::Map off hides this
    // panel entirely, per the project's own "toggle off the entire map or
    // select parts" instruction. Select parts (zones/heatmap/party/
    // species) are handled inside RefreshAvailableModes/heatmap-probe
    // logic below via _connection.Features directly, not through this —
    // this is specifically the all-or-nothing case.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "Map" };

    /// <summary>
    /// Bumped by hand whenever this file changes in a way worth confirming
    /// on a running client. It goes out in the "[Map] Panel built" line, so
    /// one grep of the client log settles "is this the build I just
    /// shipped?" — the question that cost a whole round when a stale binary
    /// was mistaken for a rendering bug.
    /// </summary>
    private const string MapBuildTag = "zonewarmup-r60";

    // Fallback only. The live value comes from the server's
    // [map] refresh_interval_ms via GET_SESSION_INFO, so an operator can
    // tune map responsiveness without shipping a new client.
    //
    // Note that this bounds how often the client ASKS, not how fresh the
    // answer is: positions are served from the capture cache, which
    // refreshes every [dino_restore] live_update_interval_ms (5000ms by
    // default). Polling faster than that just re-fetches the same values,
    // so lower BOTH when you want genuinely faster dots.
    private static readonly TimeSpan DefaultPollInterval = TimeSpan.FromSeconds(4);

    /// <summary>Current 1/zoom counter-scale, applied to every marker so they hold a constant on-screen size.</summary>
    private double _markerScale = 1.0;

    /// <summary>Poll interval actually in use, and whether it came from the server — surfaced in the diagnostic line.</summary>
    private double _lastIntervalMs = 4000;
    private bool _intervalFromServer;

    /// <summary>
    /// Whether this map is the thing
    /// currently being looked at — the Map panel being on screen, or (once
    /// it exists) a mini-map overlay being shown. Settable rather than
    /// computed from SelectedPanel internally, specifically so
    /// MainWindowViewModel (or a future overlay) can drive it without this
    /// class needing to know what's asking. Does NOT start or stop
    /// polling — see StartPolling, now called once at composition — it
    /// only changes how fast PollLoopAsync's position poll runs, and
    /// triggers one instant unthrottled refresh on the false→true edge.
    /// </summary>
    [ObservableProperty] private bool _isActive;

    /// <summary>
    /// Interrupts PollLoopAsync's current
    /// Task.Delay early, without cancelling the whole loop, so
    /// OnIsActiveChanged can wake it immediately for the "becoming active
    /// triggers an instant refresh" requirement — waiting out whatever
    /// throttled delay happened to already be in flight would defeat the
    /// point. Recreated fresh each loop iteration; the field lets
    /// OnIsActiveChanged reach whichever instance is currently live.
    /// </summary>
    private CancellationTokenSource? _delayInterruptCts;

    partial void OnIsActiveChanged(bool value)
    {
        if (!value) return;
        _delayInterruptCts?.Cancel();   // false→true edge: wake the loop now, don't wait out a throttled delay
        RefreshAvailableModes();        // same "pick up an admin's mid-session mode change" refresh StartPolling used to do on every re-open — see that method's own comment
    }

    /// <summary>
    /// Correction, carried over from when this only ran inside
    /// StartPolling Re-read fresh every time the map becomes active
    /// rather than only once at startup — an admin flipping
    /// [map] party_mode_enabled/species_mode_enabled mid-session should
    /// take effect the next time a player looks at the Map, not require
    /// an app restart. Cheap enough to do at every activation, not just
    /// the very first one, now that StartPolling itself only ever runs
    /// once (see the persistent-polling change).
    /// </summary>
    private void RefreshAvailableModes()
    {
        AvailableModes.Clear();
        if (_connection.MapPartyModeEnabled) AvailableModes.Add("party");
        if (_connection.MapSpeciesModeEnabled) AvailableModes.Add("species");
        if (AvailableModes.Count == 0) AvailableModes.Add("self");
        if (!AvailableModes.Contains(Mode))
            Mode = AvailableModes[0];

        // Zones/heatmap "select parts" hiding — as specified, same refresh point as party/species
        // above (re-read on every activation, not just once at startup).
        if (_connection.Features.TryGetValue("MapZones", out var zonesEnabled) && !zonesEnabled)
        {
            ShowZones = false;
        }
        if (_connection.Features.TryGetValue("MapHeatmap", out var heatmapEnabled) && !heatmapEnabled)
        {
            // Reuses the existing HeatmapAvailable/ShowHeatmap pair that
            // FetchHeatmapAsync's own probe already drives on a failed
            // request — setting it here avoids even attempting that
            // request when we already know the answer from session info.
            HeatmapAvailable = false;
            ShowHeatmap = false;
        }
        // Waypoints — previously had no equivalent toggle to
        // hook into here (always polled unconditionally); added ShowWaypoints
        // below, same shape as ShowZones, specifically to close that gap.
        if (_connection.Features.TryGetValue("Waypoints", out var waypointsEnabled) && !waypointsEnabled)
        {
            ShowWaypoints = false;
        }
    }

    /// <summary>Serializes waypoint refreshes — see RefreshWaypointsAsync.</summary>
    private readonly SemaphoreSlim _waypointGate = new(1, 1);

    /// <summary>
    /// Mirrors ShowZones. Gates RefreshWaypointsAsync and
    /// AddWaypointAtPixelAsync (both return early when this is off) and is
    /// bound to a checkbox in MapView.axaml, same as ShowZones.
    /// </summary>
    [ObservableProperty] private bool _showWaypoints = true;

    private DateTime _lastWaypointPollUtc = DateTime.MinValue;
    private static readonly TimeSpan WaypointPollInterval = TimeSpan.FromSeconds(3);

    /// <summary>
    /// Live zone overlay, ON by default to match the server's own default —
    /// migration locations are common knowledge in practice. The server can
    /// still refuse (zones_enabled=false), in which case this stays on and
    /// simply gets an empty list back.
    /// </summary>
    [ObservableProperty] private bool _showZones = true;

    public ObservableCollection<MapZoneViewModel> Zones { get; } = new();

    // Zones are level-placed actors whose state changes on the game's own
    // migration timers (minutes, per TIMigrationManager's
    // TimeBetweenMigrationChecks), so polling them at the position rate
    // would be pure waste — and the server side walks 80 actors per call.
    private DateTime _lastZonePollUtc = DateTime.MinValue;
    /// <summary>
    /// Reconciliation only. Zone state arrives by MAP_ZONE_UPDATE push
    /// within a second of changing, so this no longer carries the feature —
    /// it exists to repair state after a dropped push or a reconnect.
    /// Fifteen seconds of polling 82 zones to learn nothing was the cost
    /// this removes.
    /// </summary>
    private static readonly TimeSpan ZonePollInterval = TimeSpan.FromSeconds(120);

    /// The species from the last full fetch, reused when applying pushes.
    private string _yourSpecies = string.Empty;

    /// Latches once the server has given a yes-or-no on the heatmap. Reset
    /// on disconnect so a reconnect to a differently configured server (or
    /// the same one after an ini edit) asks again.
    private bool _heatmapProbed;

    // ── Zone discovery warm-up ───────────────────────────────────────────
    // The server's FIRST reply to GET_MAP_ZONES is empty BY DESIGN. The
    // ~80 zone actors are found by walking the object array, and that walk
    // runs on its own thread precisely so it never stalls a companion
    // request — so the request that triggers it returns before it
    // finishes, and only the NEXT one has zones. (companion.ini's
    // [map] zones_enabled comment says exactly this.)
    //
    // That is what actually made zones take two minutes to appear, and it
    // is not what the queue item guessed. _lastZonePollUtc already starts
    // at MinValue, so a fetch DID happen on the first poll tick — it just
    // came back empty every time, and the retry was ZonePollInterval away.
    //
    // So: poll fast until a non-empty answer arrives, then drop to the
    // slow steady-state interval. Capped, because a server that genuinely
    // has no zones configured must not be asked every few seconds forever.
    private bool _zonesEverPopulated;
    private int _zoneWarmupAttempts;
    private static readonly TimeSpan ZoneWarmupInterval = TimeSpan.FromSeconds(3);
    private const int ZoneWarmupMaxAttempts = 10;   // ~30s, then fall back to ZonePollInterval
    private readonly SemaphoreSlim _zoneGate = new(1, 1);

    /// <summary>
    /// Per-player zone colours and per-type visibility. Local preference,
    /// unlike calibration — see MapZoneStyleService for why that split.
    /// </summary>
    public MapZoneStyleService ZoneStyle { get; } = new();

    /// <summary>
    /// One row per zone type for the toolbar: its swatch, its name, and its
    /// own visibility toggle. Built once from the enum so the legend and
    /// the toggles are the same list — a legend that could disagree with
    /// what's drawn would be worse than none.
    /// </summary>

    // ── Density heatmap ─────────────────────────────────────────────────

    public ObservableCollection<HeatRegionViewModel> HeatRegions { get; } = new();

    /// <summary>
    /// Client-side toggle. Independent of the server's gate: the server
    /// decides whether the data exists for you at all, this decides whether
    /// you want to look at it. Turning it on cannot produce data the server
    /// withheld.
    /// </summary>
    [ObservableProperty] private bool _showHeatmap;

    /// <summary>Hidden entirely when the server has the feature off, rather than shown disabled.</summary>
    [ObservableProperty] private bool _heatmapAvailable;

    [ObservableProperty] private string _heatmapStatus = string.Empty;

    /// <summary>
    /// Colour ramp, coldest first. Deliberately not red-through-green:
    /// this layer answers "how busy" and green would read as "safe", which
    /// is the opposite of what a crowd means to most of the roster.
    /// </summary>
    // Alpha ran 0x33-0x5C (20-36%). Against Gateway's bright greens
    // and tans only the top tier was visible at all, so a heatmap that was
    // working correctly looked like it was doing nothing below 200.
    //
    // Now 0x66-0xB3 (40-70%), climbing with the tier so a busier area is
    // both a hotter hue AND more solid — two channels agreeing rather than
    // hue alone carrying it. Still translucent: the point is to see which
    // terrain is busy, and an opaque blob hides the thing you're reading it
    // against.
    // The ramp was yellow-orange-red-violet, which collided head-on
    // with the zone colours: migration is orange and mass migration is red,
    // so a hot cell sat on an orange zone was orange on orange and a warm
    // one on a red zone was red on red. Two unrelated meanings, one hue.
    //
    // Moved into blue-through-purple, which the map barely uses — the
    // terrain is green and tan, and the only blue is water, which the heat
    // layer has no reason to cover. Zones keep the warm end of the spectrum
    // to themselves and the two layers stop competing.
    private static readonly string[] HeatFills =
    {
        "#5C4DA6FF", "#703D7FFF", "#8A4D5CFF", "#A3803DFF", "#B8B33DFF",
    };
    // Opaque outlines. The fill says "busy", the edge says "this far and no
    // further", and a translucent edge on a translucent fill blurs exactly
    // the boundary the shape exists to communicate.
    private static readonly string[] HeatStrokes =
    {
        "#FF4DA6FF", "#FF3D7FFF", "#FF7A4DFF", "#FF9E3DFF", "#FFC44DFF",
    };

    partial void OnShowHeatmapChanged(bool value)
    {
        AppLogger.Info($"[Map] Heatmap toggle set to {value}.");
        if (value) _ = FetchHeatmapAsync(applyCells: true);
        else Dispatcher.UIThread.Post(() => HeatRegions.Clear());
    }

    public Task RefreshHeatmapAsync(CancellationToken ct = default)
        => ShowHeatmap ? FetchHeatmapAsync(applyCells: true, ct) : Task.CompletedTask;

    /// <summary>
    /// Asks the server for the heatmap and interprets the answer.
    ///
    /// The availability probe used to force ShowHeatmap on, call the
    /// refresh, and force it back off — from a background Task. That set an
    /// ObservableProperty off the UI thread, and it put a second sender on
    /// the socket concurrently with the zone poll, which is what produced
    /// the server's spliced NDJSON line. The probe now asks directly and
    /// only touches availability, with applyCells telling it whether anyone
    /// is actually looking.
    /// </summary>
    private async Task FetchHeatmapAsync(bool applyCells, CancellationToken ct = default)
    {
        if (_connection.State != ConnectionState.Authenticated) return;

        CompanionResponse resp;
        try { resp = await _connection.GetMapHeatmapAsync(ct).ConfigureAwait(false); }
        catch (Exception ex) { AppLogger.Warn("[Map] Heatmap request failed", ex); return; }

        if (!resp.Ok)
        {
            // A refusal is a permanent answer for this session, not a
            // transient failure, so the toggle is withdrawn rather than
            // left on to retry forever against a server that will keep
            // saying no.
            // These are bound properties and this runs off the UI thread,
            // so the assignments are marshalled. The probe path reaches
            // here on every server with the feature off, which is the
            // default — so this is the common case, not an edge one.
            var reason = resp.Error switch
            {
                "HEATMAP_DISABLED"   => "The heatmap is turned off on this server.",
                "HEATMAP_ADMIN_ONLY" => "The heatmap is limited to admins on this server.",
                _                    => "The heatmap is unavailable.",
            };
            Dispatcher.UIThread.Post(() =>
            {
                HeatmapAvailable = false;
                ShowHeatmap = false;
                HeatmapStatus = reason;
            });
            AppLogger.Info($"[Map] Heatmap unavailable: {resp.Error}.");
            return;
        }

        Dispatcher.UIThread.Post(() =>
        {
            HeatmapAvailable = true;
            HeatmapStatus = string.Empty;
        });
        if (!applyCells) return;

        double cellSize = resp.Data?["cellSize"]?.GetValue<double>() ?? 5000.0;
        if (resp.Data?["cells"] is not JsonArray cells) return;

        var regions = BuildHeatRegions(cells, cellSize);

        Dispatcher.UIThread.Post(() =>
        {
            HeatRegions.Clear();
            foreach (var r in regions) HeatRegions.Add(r);
        });

        AppLogger.Info($"[Map] Heatmap: {cells.Count} cell(s) merged into {regions.Count} region(s).");
    }

    /// <summary>
    /// Flood-fills touching cells of the same tier into regions, then walks
    /// each region's boundary into a polygon.
    ///
    /// Merging by tier rather than merging everything and colouring by peak
    /// is what keeps a busy core visible inside a larger warm area — the
    /// tiers nest instead of the hottest one being swallowed.
    /// </summary>
    private List<HeatRegionViewModel> BuildHeatRegions(JsonArray cells, double cellSize)
    {
        var byCell = new Dictionary<(long, long), (int tier, int players)>();
        foreach (var node in cells)
        {
            if (node is not JsonObject o) continue;
            double wx = o["x"]?.GetValue<double>() ?? 0;
            double wy = o["y"]?.GetValue<double>() ?? 0;
            int tier   = o["tier"]?.GetValue<int>() ?? 0;
            int people = o["players"]?.GetValue<int>() ?? 0;
            byCell[((long)Math.Floor(wx / cellSize), (long)Math.Floor(wy / cellSize))] = (tier, people);
        }

        var result = new List<HeatRegionViewModel>();
        // Keyed by cell AND tier: the same cell legitimately belongs to a
        // region at every tier at or below its own, and collapsing that into
        // one key would drop the nested hotter regions.
        var seenPerTier = new HashSet<(long, long, int)>();

        // Lowest tier first so hotter regions are added later and therefore
        // paint on top of the cooler ones containing them.
        foreach (var tierLevel in byCell.Values.Select(v => v.tier).Distinct().OrderBy(t => t))
        {
            foreach (var start in byCell.Where(kv => kv.Value.tier >= tierLevel).Select(kv => kv.Key))
            {
                if (!seenPerTier.Add((start.Item1, start.Item2, tierLevel))) continue;

                var region = new List<(long, long)>();
                var queue = new Queue<(long, long)>();
                queue.Enqueue(start);
                var local = new HashSet<(long, long)> { start };

                while (queue.Count > 0)
                {
                    var c = queue.Dequeue();
                    region.Add(c);
                    foreach (var (dx, dy) in new[] { (1L, 0L), (-1L, 0L), (0L, 1L), (0L, -1L) })
                    {
                        var n = (c.Item1 + dx, c.Item2 + dy);
                        if (!byCell.TryGetValue(n, out var v) || v.tier < tierLevel) continue;
                        if (!local.Add(n)) continue;
                        seenPerTier.Add((n.Item1, n.Item2, tierLevel));
                        queue.Enqueue(n);
                    }
                }

                if (region.Count == 0) continue;

                int peak = region.Max(c => byCell[c].players);
                var pts = BuildRegionOutline(region, cellSize);
                if (pts.Count < 3) continue;

                int idx = Math.Clamp(tierLevel, 0, HeatFills.Length - 1);
                result.Add(new HeatRegionViewModel(
                    pts, tierLevel, peak, HeatFills[idx], HeatStrokes[idx],
                    $"{peak} players through here")
                {
                    // Counter-scaled, like the zone outlines. This was
                    // a hardcoded StrokeThickness="2" in the markup, which is
                    // 2 MAP pixels — 0.22 screen pixels at the 0.11 zoom the
                    // map opens at, so the outline was never actually drawn.
                    // Heavier than a zone's 1.2 because a density blob has no
                    // interior detail to help you find its edge.
                    ResolvedStrokeThickness = ZoneStrokeThickness * 2.5,
                });
            }
        }

        return result;
    }

    /// <summary>
    /// Convex hull of the region's cell corners, in MAP PIXELS.
    ///
    /// A hull rather than a true boundary trace: a marching-squares outline
    /// would follow every notch of the grid and read as pixelated, which is
    /// exactly the "just a sphere or a grid" look worth avoiding. The hull
    /// gives a smooth free-form shape at the cost of filling small
    /// concavities, which for a density blob is the right trade.
    /// </summary>
    private IList<Point> BuildRegionOutline(List<(long cx, long cy)> region, double cellSize)
    {
        var pts = new List<(double x, double y)>();
        foreach (var c in region)
        {
            for (int i = 0; i < 4; i++)
            {
                double wx = (c.cx + (i is 1 or 2 ? 1 : 0)) * cellSize;
                double wy = (c.cy + (i is 2 or 3 ? 1 : 0)) * cellSize;
                var (px, py) = WorldToScreen(wx, wy);
                pts.Add((px, py));
            }
        }
        if (pts.Count < 3) return new List<Point>();

        pts = pts.Distinct().OrderBy(p => p.x).ThenBy(p => p.y).ToList();

        static double Cross((double x, double y) o, (double x, double y) a, (double x, double y) b)
            => (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);

        var hull = new List<(double x, double y)>();
        foreach (var p in pts)
        {
            while (hull.Count >= 2 && Cross(hull[^2], hull[^1], p) <= 0) hull.RemoveAt(hull.Count - 1);
            hull.Add(p);
        }
        int lower = hull.Count + 1;
        for (int i = pts.Count - 2; i >= 0; i--)
        {
            var p = pts[i];
            while (hull.Count >= lower && Cross(hull[^2], hull[^1], p) <= 0) hull.RemoveAt(hull.Count - 1);
            hull.Add(p);
        }
        // Monotone chain duplicates the start point at the end. Guarded
        // because a fully collinear region — a one-cell-wide strip degenerate
        // enough that every corner lines up — leaves the hull too short, and
        // RemoveAt on an empty list throws inside the layout pass where a
        // throw costs the whole panel rather than one shape.
        if (hull.Count == 0) return new List<Point>();
        hull.RemoveAt(hull.Count - 1);

        return hull.Select(p => new Point(p.x, p.y)).ToList();
    }


    public List<ZoneTypeToggleViewModel> ZoneTypeToggles { get; } = new();
    private MapZoneStyleService _zoneStyle => ZoneStyle;

    /// <summary>
    /// Hides zones that aren't live for this player. Proxies straight
    /// through to the style service rather than holding its own copy, for
    /// the same reason ZoneTypeToggleViewModel does: one owner means the
    /// toolbar, the colour editor and the saved file can never disagree.
    /// The setter's write raises Changed, which lands in
    /// OnZoneStyleChanged and restyles every zone in place.
    /// </summary>
    public bool HideDormantZones
    {
        get => ZoneStyle.HideDormant;
        set => ZoneStyle.HideDormant = value;
    }

    /// <summary>Raised so the view can open the colour editor; the view owns window creation, not this class.</summary>
    public event Action? ZoneColorEditorRequested;

    [RelayCommand]
    private void EditZoneColors() => ZoneColorEditorRequested?.Invoke();

    /// <summary>
    /// Re-applies colours and per-type visibility to the zones already on
    /// screen. Wired to the style service's Changed event so the colour
    /// editor updates the map as the player drags a picker, rather than on
    /// the next 15-second poll.
    /// </summary>
    private void OnZoneStyleChanged()
    {
        AppLogger.Info("[Map] Zone style changed — re-applying colours and visibility.");
        // MapZoneViewModel raises change notifications from ApplyStyle now,
        // so the items re-read in place. The Clear/re-add reset this used to
        // do was only ever a way to force that on a class with no
        // notification, and it tore down and rebuilt ~80 containers on every
        // drag of a colour picker.
        Dispatcher.UIThread.Post(() =>
        {
            OnPropertyChanged(nameof(HideDormantZones));
            foreach (var t in ZoneTypeToggles) t.Refresh();
            foreach (var z in Zones) z.ApplyStyle(ZoneStyle);
        });
    }

    /// <summary>
    /// Mirrors OnShowZonesChanged. Waypoints have no warmup
    /// concept (unlike Zones' discovery walk), so turning the toggle back
    /// on just forces an immediate refresh instead of resetting warmup
    /// state; turning it off clears the stale list rather than leaving
    /// last-known rows on screen after the toggle says "off".
    /// </summary>
    partial void OnShowWaypointsChanged(bool value)
    {
        AppLogger.Info($"[Map] Waypoints toggle set to {value}.");
        if (value)
        {
            _lastWaypointPollUtc = DateTime.MinValue;
            _ = RefreshWaypointsAsync(force: true);
        }
        else Dispatcher.UIThread.Post(Waypoints.Clear);
    }

    partial void OnShowZonesChanged(bool value)
    {
        AppLogger.Info($"[Map] Zones toggle set to {value}.");
        if (value)
        {
            // Switching the overlay on is the other moment the server may
            // have to run its discovery walk, so it gets the same warm-up
            // as opening the panel.
            _lastZonePollUtc = DateTime.MinValue;
            _zonesEverPopulated = false;
            _zoneWarmupAttempts = 0;
            _ = RefreshZonesAsync();
        }
        else Dispatcher.UIThread.Post(Zones.Clear);
    }

    /// <summary>
    /// Fetches the zone overlay. Only runs while ShowZones is on: an
    /// overlay nobody is looking at shouldn't cost the server an object
    /// walk, and the response is discarded anyway.
    /// </summary>
    /// <summary>
    /// Builds one zone from its JSON object. Shared by the GET_MAP_ZONES
    /// poll and the MAP_ZONE_UPDATE push so the two can never parse the
    /// same payload differently — the server emits both through one
    /// serializer, and this is the matching seam on the client.
    /// </summary>
    /// <summary>
    /// Applies a MAP_ZONE_UPDATE push: the server tells us which zones
    /// changed state, the moment they change, instead of us asking every
    /// fifteen seconds whether anything did.
    ///
    /// Zone state is discrete — a handful of flags and a species list — so
    /// there is nothing to interpolate between samples and nothing gained
    /// by re-sending an unchanged value. The poll is kept, slowed right
    /// down, purely as reconciliation: a push dropped across a reconnect
    /// would otherwise leave the overlay wrong indefinitely, and a rare
    /// full fetch is a cheaper insurance policy than trying to make
    /// delivery guaranteed.
    /// </summary>
    private void OnPushed(CompanionPush push)
    {
        if (!string.Equals(push.Push, "MAP_ZONE_UPDATE", StringComparison.Ordinal)) return;
        if (push.Raw?["zones"] is not JsonArray arr || arr.Count == 0) return;

        // Fires off the connection's receive thread, so everything that
        // touches the bound collection is marshalled.
        Dispatcher.UIThread.Post(() =>
        {
            int replaced = 0, added = 0;
            foreach (var node in arr)
            {
                if (node is not JsonObject o) continue;

                MapZoneViewModel z;
                try { z = ParseZone(o, _yourSpecies); }
                catch (Exception ex) { AppLogger.Warn("[Map] MAP_ZONE_UPDATE parse failed", ex); continue; }

                z.ApplyStyle(_zoneStyle);
                z.ResolvedStrokeThickness = ZoneStrokeThickness;

                // Matched on the server's id rather than on position: two
                // zones can share a centre, and a zone's identity has to
                // survive a change to every other field.
                int idx = string.IsNullOrEmpty(z.ZoneId)
                    ? -1
                    : Zones.ToList().FindIndex(existing => existing.ZoneId == z.ZoneId);

                if (idx >= 0) { Zones[idx] = z; replaced++; }
                else if (!string.IsNullOrEmpty(z.ZoneId)) { Zones.Add(z); added++; }
            }

            if (replaced + added > 0)
                AppLogger.Info($"[Map] MAP_ZONE_UPDATE applied: {replaced} replaced, {added} added.");
        });
    }

    private MapZoneViewModel ParseZone(JsonObject o, string yourSpecies)
    {
        double wx = o["x"]?.GetValue<double>() ?? 0;
        double wy = o["y"]?.GetValue<double>() ?? 0;
        int shape = o["shape"]?.GetValue<int>() ?? 0;
        double radius = o["radius"]?.GetValue<double>() ?? 0;
        double exX = o["extentX"]?.GetValue<double>() ?? 0;
        double exY = o["extentY"]?.GetValue<double>() ?? 0;

        var (cx, cy) = WorldToScreen(wx, wy);

        // World units convert to map pixels by the calibration's own
        // scale, so a zone's drawn size tracks recalibration for
        // free rather than needing its own conversion constant.
        var (upx, upy) = _calibration.UnitsPerPixel;
        double rx = shape == 2 ? exX / upx : radius / upx;
        double ry = shape == 2 ? exY / upy : radius / upy;

        // Spline outlines arrive as world XY pairs and are projected
        // here, so a recalibration re-projects them like everything
        // else rather than needing its own handling.
        IList<Point> outline = new List<Point>();
        if (o["outline"] is JsonArray pts)
        {
            var list = new List<Point>(pts.Count);
            foreach (var pn in pts)
            {
                if (pn is not JsonArray pair || pair.Count < 2) continue;
                var (px, py) = WorldToScreen(
                    pair[0]!.GetValue<double>(), pair[1]!.GetValue<double>());
                list.Add(new Point(px, py));
            }
            // Under three points there is no polygon to draw; the
            // zone falls back to its origin marker.
            if (list.Count >= 3) outline = list;
        }

        static List<string> Names(JsonNode? n) =>
            n is JsonArray arr
                ? arr.Select(x => x?.GetValue<string>() ?? string.Empty).Where(x => x.Length > 0).ToList()
                : new List<string>();

        return new MapZoneViewModel(
            cx, cy, rx, ry, shape, outline,
            o["sanctuary"]?.GetValue<bool>() ?? false,
            o["migrating"]?.GetValue<bool>() ?? false,
            o["massMigration"]?.GetValue<bool>() ?? false,
            o["active"]?.GetValue<bool>() ?? false,
            o["migrationDinoTypes"]?.GetValue<int>() ?? 0,
            o["areaShapeRaw"]?.GetValue<int>() ?? 0,
            o["activeForYou"]?.GetValue<bool>() ?? false,
            yourSpecies,
            Names(o["migrationSpecies"]),
            o["usesMigration"]?.GetValue<bool>() ?? false,
            o["lastMassMigrationZone"]?.GetValue<bool>() ?? false,
            o["zoneId"]?.GetValue<string>() ?? string.Empty,
            o["yourMigrationZone"]?.GetValue<bool>() ?? false,
            o["alreadyVisited"]?.GetValue<bool>() ?? false,
            Names(o["speciesMigrationSpecies"]));
    }

    public async Task RefreshZonesAsync(CancellationToken ct = default)
    {
        // Logged because the first zone test produced a server log with no
        // [MapZones] lines whatsoever — not even the "disabled" notice —
        // which proved the request never arrived but said nothing about
        // why. Every reason this returns early is now visible from the
        // client side, so "the toggle is off", "not connected" and "the
        // server said no" stop being indistinguishable.
        if (!ShowZones)
        {
            AppLogger.Info("[Map] Zone refresh skipped — the Zones toggle is off.");
            return;
        }
        if (_connection.State != ConnectionState.Authenticated)
        {
            AppLogger.Info($"[Map] Zone refresh skipped — connection state is {_connection.State}.");
            return;
        }
        if (!await _zoneGate.WaitAsync(0, ct).ConfigureAwait(false))
        {
            AppLogger.Info("[Map] Zone refresh skipped — one is already in flight.");
            return;
        }

        try
        {
            AppLogger.Info("[Map] Requesting zones (GET_MAP_ZONES).");
            var resp = await _connection.GetMapZonesAsync(ct).ConfigureAwait(false);
            if (!resp.Ok)
            {
                AppLogger.Warn($"[Map] GET_MAP_ZONES failed: {resp.Error}");
                return;
            }
            if (resp.Data?["zones"] is not JsonArray arr)
            {
                AppLogger.Warn("[Map] GET_MAP_ZONES returned no 'zones' array.");
                return;
            }
            AppLogger.Info($"[Map] GET_MAP_ZONES returned {arr.Count} zone(s).");
            // The map calibration may have changed since the custom zones were placed.
            Dispatcher.UIThread.Post(() => { foreach (var cz in CustomZones) cz.Recompute(WorldToScreen); });

            // The latch that ends the warm-up. Counted only here, where a
            // real response actually came back — the early returns above
            // (toggle off, not connected, one already in flight) never
            // reached the server, so they must not burn an attempt.
            if (arr.Count > 0)
            {
                _zonesEverPopulated = true;
            }
            else
            {
                _zoneWarmupAttempts++;
                AppLogger.Info($"[Map] Zone list came back empty — warm-up attempt " +
                    $"{_zoneWarmupAttempts}/{ZoneWarmupMaxAttempts}. The server's first reply after " +
                    "the overlay is enabled is empty by design while it finds the zone actors.");
            }

            // Sent once per response, not per zone — it's a property of the
            // caller, not of any zone. Empty when the server has no capture
            // for this player yet; the zone descriptions handle that.
            string yourSpecies = resp.Data?["yourSpecies"]?.GetValue<string>() ?? string.Empty;
            // Held for MAP_ZONE_UPDATE, which carries zones but not the
            // player's species — that belongs to the session, not the zone.
            _yourSpecies = yourSpecies;

            var parsed = new List<MapZoneViewModel>();
            int i0 = 0;
            foreach (var node in arr)
            {
                if (node is not JsonObject o) continue;
                parsed.Add(ParseZone(o, yourSpecies));
                parsed[^1].ApplyStyle(_zoneStyle);
                if (i0 == 0)
                    AppLogger.Info($"[Map] First zone style: type={parsed[^1].Type} " +
                        $"zoneVisible={parsed[^1].IsZoneVisible} liveForMe={parsed[^1].IsLiveForMe} " +
                        $"fill={parsed[^1].ZoneFillColor} stroke={parsed[^1].ZoneStrokeColor} " +
                        $"ellipseVisible={parsed[^1].IsEllipseVisible} boxVisible={parsed[^1].IsBoxVisible}");
                i0++;
                parsed[^1].ResolvedStrokeThickness = ZoneStrokeThickness;
            }

            // Shape mix reported once per refresh: it is the quickest way to
            // tell whether the spline-outline path is producing usable
            // polygons or silently falling back to origin markers, which is
            // the one part of zone reading based on a heuristic rather than
            // something the object dump confirmed.
            int spheres = parsed.Count(z => z.Shape == 1);
            int boxes = parsed.Count(z => z.Shape == 2);
            int splines = parsed.Count(z => z.Shape == 3);
            int outlined = parsed.Count(z => z.HasOutline);
            AppLogger.Info($"[Map] Zones parsed: {spheres} sphere, {boxes} box, {splines} spline ({outlined} with a usable outline).");

            // Size and position ranges. The counts above already prove the
            // data arrives, so anything still not visible is a matter of
            // WHERE and HOW BIG — and those are the two things the counts
            // can't tell us. This distinguishes the remaining candidates
            // outright: sizes under a pixel mean the radius/extent read is
            // landing on the wrong field, while centres outside 0..7800 /
            // 0..7817 mean the zone positions are off the image entirely.
            if (parsed.Count > 0)
            {
                var (upx, upy) = _calibration.UnitsPerPixel;
                AppLogger.Info(
                    $"[Map] Zone size px: W {parsed.Min(z => z.Width):F1}..{parsed.Max(z => z.Width):F1}, " +
                    $"H {parsed.Min(z => z.Height):F1}..{parsed.Max(z => z.Height):F1} " +
                    $"(world units: {parsed.Min(z => z.Width) * upx:F0}..{parsed.Max(z => z.Width) * upx:F0} wide). " +
                    $"Centres px: X {parsed.Min(z => z.CenterX):F0}..{parsed.Max(z => z.CenterX):F0}, " +
                    $"Y {parsed.Min(z => z.CenterY):F0}..{parsed.Max(z => z.CenterY):F0} " +
                    $"(image is {ImageWidth:F0}x{ImageHeight:F0}). " +
                    $"areaShapeRaw values seen: {string.Join(",", parsed.Select(z => z.AreaShapeRaw).Distinct().OrderBy(v => v))}");

                int offImage = parsed.Count(z =>
                    z.CenterX < 0 || z.CenterY < 0 || z.CenterX > ImageWidth || z.CenterY > ImageHeight);
                int subPixel = parsed.Count(z => z.Width < 2 || z.Height < 2);
                if (offImage > 0)
                    AppLogger.Warn($"[Map] {offImage} zone(s) sit outside the map image and will not be visible.");
                if (subPixel > 0)
                    AppLogger.Warn($"[Map] {subPixel} zone(s) are under 2 map pixels across and will be effectively invisible.");
            }

            await Dispatcher.UIThread.InvokeAsync(() =>
            {
                Zones.Clear();
                foreach (var z in parsed) Zones.Add(z);
            });
        }
        catch (OperationCanceledException) { }
        catch (Exception ex)
        {
            AppLogger.Warn("[Map] RefreshZonesAsync failed", ex);
        }
        finally
        {
            _zoneGate.Release();
        }
    }

    // ── Calibration ──────────────────────────────────────────────────────
    private double _selfWorldX, _selfWorldY;
    // Kept only so each calibration click can be logged with the height the server
    // reported and which way the dino was facing; neither feeds the fit.
    private double _selfWorldZ, _selfLookX, _selfLookY;
    private bool _haveSelfWorld;
    private DateTime _selfWorldAtUtc;
    private bool _selfInFreecam;

    /// <summary>
    /// Whether the calibration controls are offered at all. Admin-only:
    /// calibration is a server-wide truth about the map image, and a
    /// mis-calibration is silent and hard to notice, so it isn't something
    /// to leave where a curious player can wander into it.
    ///
    /// This is a UI gate, not a security boundary — the file it writes is
    /// local to the machine and affects nobody else, so there is nothing
    /// here that needs enforcing server-side.
    /// </summary>
    [ObservableProperty] private bool _canCalibrate;

    /// <summary>
    /// While on, left-clicking the map records a calibration point instead
    /// of panning. Off by default and never persisted — it's a setup task,
    /// not a mode anyone should end up in by accident.
    /// </summary>
    [ObservableProperty] private bool _calibrationMode;

    partial void OnCanCalibrateChanged(bool value)
    {
        // Losing admin while the mode is open would otherwise leave
        // left-click still capturing points with no visible controls.
        if (!value) CalibrationMode = false;
    }

    [ObservableProperty] private string? _calibrationStatus;

    // ── Multi-point calibration ─────────────────────────────────────────────────────
    //
    // Replaces the old "point A / point B" flow. An admin takes as many readings as they like - each pairs where the server
    // says they are (world) with where they click on the map image (pixel) - and Apply fits the whole transform to all of
    // them by least squares (MapCalibrationMath). Eight, spread across the island, is recommended (the circle on the map shows where). Every
    // reading shows its error and can be switched off or removed, and the one that looks like a misclick is flagged.
    //
    // _calPoints is the working list and the source of truth; the rows are rebuilt from it (and from a fresh fit) after
    // every change. Nothing here changes the live map until Apply succeeds on the server.

    private readonly List<MapCalPoint> _calPoints = new();

    /// <summary>The readings, one row each, with their fit error and a switch/remove.</summary>
    public ObservableCollection<CalibrationPointRowViewModel> CalPoints { get; } = new();

    /// <summary>How good the current fit is (typical/worst error, scale, rotation) - or why there is no fit yet.</summary>
    [ObservableProperty] private string? _calFitText;

    /// <summary>What to do next: which corner is still missing, or what the current numbers suggest.</summary>
    [ObservableProperty] private string? _calHintText;

    // ── Suggested spot ─────────────────────────────────────────────────────────────
    //
    // Replaces the old "go to the bottom-right corner" rule, which assumed land reaches every corner of the image and so
    // could never be satisfied on this map. The map image is scanned once for land (MapLandScanner / MapLandMask) and the
    // next reading is suggested as a circle on real land, as far as possible from the readings already taken. The only
    // reason a click is refused now is that it is too close to an existing reading; the refusal and its reason go in
    // CalWarningText, next to the hint, where they can't be missed.

    /// <summary>Why the last click was NOT added (shown in red beside the hint). Null once a click is accepted.</summary>
    [ObservableProperty] private string? _calWarningText;

    /// <summary>Whether the "somewhere around here is best" circle is drawn on the map.</summary>
    [ObservableProperty] private bool _calSuggestVisible;
    [ObservableProperty] private double _calSuggestLeft;
    [ObservableProperty] private double _calSuggestTop;
    [ObservableProperty] private double _calSuggestDiameter = MapLandMask.SpotRadiusPixels * 2;

    /// <summary>Outline width of the circle, kept a constant on-screen width at any zoom (same idea as the trail).</summary>
    [ObservableProperty] private double _calSuggestStroke = 4.0;

    // ── Survey ─────────────────────────────────────────────────────────────────────
    // The map image is a stitched composite of screenshots, locally misaligned by up to ~20 m in patches that no flat fit
    // can follow. Phase 1 is a survey: take readings until the app can say (MapCalibrationSurvey) that the pattern of
    // errors is learnable, showing where the image is wrong as coloured markers. Pins come in a later step.

    /// <summary>How the survey is going (shown under the hint): how learnable the map's errors are so far.</summary>
    [ObservableProperty] private string? _calSurveyText;

    /// <summary>Each reading as a colour-coded marker on the map (empty unless calibrating).</summary>
    public ObservableCollection<CalibrationMarkerViewModel> CalMarkers { get; } = new();

    private Func<double, double, double>? _gapBonus;
    private bool _surveyEnough;
    private int _surveyVersion;
    private MapCalFit? _lastFit;

    private MapLandMask? _landMask;
    private string? _landScanProblem;
    private bool _landScanStarted;
    private MapSuggestedSpot? _suggested;
    private readonly List<(double X, double Y)> _rejectedSpots = new();

    partial void OnCalibrationModeChanged(bool value)
    {
        if (value)
        {
            LoadWorkingPointsFromCalibration();       // start from what the server already holds, so points can be ADDED over several sessions
            StartLandScan();
        }
        else
        {
            _rejectedSpots.Clear();
            _suggested = null;
            CalSuggestVisible = false;
            CalWarningText = null;
            CalMarkers.Clear();
            CalSurveyText = null;
            _surveyEnough = false;
            _surveyVersion++;
        }
    }

    /// <summary>Redraws the colour-coded reading markers from the latest fit.</summary>
    private void RefreshCalibrationMarkers(MapCalFit? fit)
    {
        CalMarkers.Clear();
        if (!CalibrationMode) return;
        for (int i = 0; i < _calPoints.Count; i++)
        {
            var p = _calPoints[i];
            var r = fit?.Points[i];
            string color, label, tip;
            if (!p.Enabled || r is null || !r.Used)
            {
                color = "#FF7A8584"; label = "off"; tip = $"Point {i + 1}: switched off.";
            }
            else
            {
                color = r.ErrorMeters < 4.0 ? "#FF3DDC84" : r.ErrorMeters <= 10.0 ? "#FFE5A04B" : "#FFEF5350";
                label = $"{r.ErrorMeters:F0} m";
                tip = $"Point {i + 1}: the flat fit puts this reading {r.ErrorMeters:F1} m from where you clicked.";
            }
            CalMarkers.Add(new CalibrationMarkerViewModel(p.Px, p.Py, _markerScale, color, label, tip));
        }
    }

    /// <summary>
    /// Judges how learnable the map's errors are from the readings so far. Quick with few readings; with many (the
    /// leave-one-out check grows quickly) it runs in the background, and a stale answer is dropped if the list changed.
    /// </summary>
    private void StartSurvey(MapCalFit? fit)
    {
        int version = ++_surveyVersion;
        _gapBonus = null;
        _surveyEnough = false;
        if (fit is null || !CalibrationMode) { CalSurveyText = null; return; }

        var snapshot = _calPoints.ToList();
        _gapBonus = MapCalibrationSurvey.BuildGapBonus(snapshot, fit.Affine);
        double metersPerPixel = fit.MetersPerPixel;
        if (snapshot.Count(p => p.Enabled) < 40)
        {
            var quick = MapCalibrationSurvey.Evaluate(snapshot, metersPerPixel);
            _surveyEnough = quick.Enough;
            CalSurveyText = quick.Message;
            return;
        }

        CalSurveyText = "Survey: working out how well the readings predict each other…";
        _ = Task.Run(() =>
        {
            var status = MapCalibrationSurvey.Evaluate(snapshot, metersPerPixel);
            Dispatcher.UIThread.Post(() =>
            {
                if (version != _surveyVersion) return;
                AppLogger.Info("[MapCal] rebuild: background survey finished");
                _surveyEnough = status.Enough;
                CalSurveyText = status.Message;
                UpdateSuggestion();
                CalHintText = BuildCalibrationHint(_lastFit);
            });
        });
    }

    /// <summary>Scans the bundled map for land once per run, off the UI thread, then refreshes the hint and circle.</summary>
    private void StartLandScan()
    {
        if (_landScanStarted) return;
        _landScanStarted = true;
        _ = Task.Run(() =>
        {
            var mask = MapLandScanner.Scan(new Uri("avares://IsleCompanion/Assets/gateway-map.webp"), ImageWidth, ImageHeight, out var problem);
            Dispatcher.UIThread.Post(() =>
            {
                _landMask = mask;
                _landScanProblem = problem;
                if (CalibrationMode) RebuildCalibrationRows();
            });
        });
    }

    /// <summary>Works out where the circle goes (or hides it). Called by every rebuild, so it always matches the list.</summary>
    private void UpdateSuggestion()
    {
        _suggested = null;
        int used = _calPoints.Count(p => p.Enabled);
        if (CalibrationMode && _landMask is not null && !_surveyEnough && used < MapCalibrationMath.MaxPoints)
        {
            var existing = _calPoints.Where(p => p.Enabled).Select(p => (X: p.Px, Y: p.Py)).ToList();
            _suggested = _landMask.FindSpot(existing, _rejectedSpots, _gapBonus);
        }
        if (_suggested is { } s)
        {
            CalSuggestLeft = s.X - s.Radius;
            CalSuggestTop = s.Y - s.Radius;
            CalSuggestDiameter = s.Radius * 2;
            CalSuggestVisible = true;
        }
        else CalSuggestVisible = false;
    }

    /// <summary>"Not here": moves the circle to the next-best spot (for when the scan picked somewhere unsuitable, or it can't be reached).</summary>
    [RelayCommand]
    private void SuggestAnotherSpot()
    {
        if (_suggested is not { } s) return;
        _rejectedSpots.Add((s.X, s.Y));
        RebuildCalibrationRows();
        string? note = null;
        if (_suggested is null)
        {
            _rejectedSpots.Clear();
            RebuildCalibrationRows();
            note = "That was the last suggested spot, so the first one is shown again. You can also click anywhere on land.";
        }
        CalWarningText = note;
    }

    private void RejectCalibrationClick(string why, string clickAt)
    {
        CalWarningText = "Reading NOT added: " + why;
        CalibrationStatus = null;
        AppLogger.Info($"[MapCal] click rejected at {clickAt}: {why}");
    }

    /// <summary>
    /// What was true at the moment of a calibration click, for the log only. Added to find out why some
    /// readings sit ~20 m from where the fit puts them even though the dot had stopped moving: it records which way the
    /// dino faced (the server's reference point may sit ahead of or behind the feet), whether it was free-cam, the
    /// height the server reported, and which map image and zoom were in use. Facing is the map bearing of the camera's
    /// look vector, so it can be compared directly with the direction of each reading's error on the map.
    /// </summary>
    private string DescribeClickContext(double zoom, bool? fullImage)
    {
        string facing = "facing unknown (no look direction from the server)";
        double len = Math.Sqrt(_selfLookX * _selfLookX + _selfLookY * _selfLookY);
        if (len > 0.001)
        {
            var (x0, y0) = WorldToScreen(_selfWorldX, _selfWorldY);
            var (x1, y1) = WorldToScreen(_selfWorldX + _selfLookX / len * 10000.0, _selfWorldY + _selfLookY / len * 10000.0);
            double bearing = Math.Atan2(x1 - x0, -(y1 - y0)) * 180.0 / Math.PI;
            if (bearing < 0) bearing += 360.0;
            facing = $"facing {bearing:F0}° on the map (0 = up, 90 = right), look vector ({_selfLookX:F2}, {_selfLookY:F2})";
        }
        string image = fullImage is null ? "image unknown" : (fullImage.Value ? "full-size image" : "overview image");
        string zoomText = double.IsNaN(zoom) ? "zoom unknown" : $"zoom {zoom:F2}";
        return $"{facing} | {(_selfInFreecam ? "FREE-CAM" : "on foot")} | height {_selfWorldZ / 100.0:F1} m | {zoomText}, {image} | displayed calibration revision {_calibration.Revision}";
    }

    private void LoadWorkingPointsFromCalibration()
    {
        _calPoints.Clear();
        _calPoints.AddRange(_calibration.Points);
        RebuildCalibrationRows();
    }

    /// <summary>Human-readable state of the point list, shown next to the calibration controls.</summary>
    public string CalibrationSummary
    {
        get
        {
            var (upx, upy) = _calibration.UnitsPerPixel;
            int used = _calPoints.Count(p => p.Enabled);
            return $"{used} of {_calPoints.Count} in use (flat fit: {MapCalibrationMath.RecommendedPoints}+, survey: {MapCalibrationSurvey.MinReadings}+, spread across the island)    " +
                   $"current scale {upx:F2}/{upy:F2} units per pixel";
        }
    }

    /// <summary>Where the calibration is stored, shown so it can be found and hand-edited.</summary>
    public string CalibrationFilePath
    {
        get
        {
            return $"Local cache: {_calibration.ConfigPath} (server-authoritative; updates arrive on connect)";
        }
    }

    /// <summary>Refits and rebuilds the rows. Always called on the UI thread (see the callers).</summary>
    private void RebuildCalibrationRows()
    {
        // This rebuilds an ObservableCollection the list is bound to, so it must only ever run on the UI thread. After
        // Apply/Reset it was being called from the background thread the server request finished on, which left the
        // readings list showing every row twice and pushed the map off the screen.
        if (!Dispatcher.UIThread.CheckAccess())
        {
            Dispatcher.UIThread.Post(RebuildCalibrationRows);
            return;
        }

        // Step-by-step trace (added while chasing a freeze after switching a reading off and on quickly): if the
        // app ever hangs inside a refresh, the last "rebuild:" line in the log says which step it was in.
        var sw = System.Diagnostics.Stopwatch.StartNew();
        CalTrace($"start ({_calPoints.Count} readings, {_calPoints.Count(p => p.Enabled)} on)");

        MapCalFit? fit = null;
        string fitError = string.Empty;
        if (_calPoints.Count(p => p.Enabled) >= MapCalibrationMath.MinPoints)
            MapCalibrationMath.TryFit(_calPoints, out fit, out fitError);
        else
            fitError = $"Need at least {MapCalibrationMath.MinPoints} points to calibrate ({MapCalibrationMath.RecommendedPoints}+ recommended). You have {_calPoints.Count(p => p.Enabled)}.";

        CalTrace($"fit done ({sw.ElapsedMilliseconds} ms)");

        // With no clear misclick, still point at the reading with the highest error if it stands out from the rest.
        int worst = -1;
        if (fit is not null && fit.SuspectIndex < 0 && fit.UsedCount >= 4)
        {
            double best = 0;
            foreach (var pr in fit.Points)
                if (pr.Used && pr.ErrorMeters > best) { best = pr.ErrorMeters; worst = pr.Index; }
            if (!(best >= 5.0 && best >= 1.5 * fit.RmsMeters)) worst = -1;
        }

        CalPoints.Clear();
        for (int i = 0; i < _calPoints.Count; i++)
            CalPoints.Add(new CalibrationPointRowViewModel(this, i, _calPoints[i], fit?.Points[i], isWorst: i == worst));

        CalTrace($"rows done ({sw.ElapsedMilliseconds} ms)");

        if (fit is null)
        {
            CalFitText = _calPoints.Count == 0 ? null : fitError;
        }
        else
        {
            CalFitText = $"Fit: typical error {fit.RmsMeters:F1} m, worst {fit.MaxMeters:F1} m  ·  " +
                         $"{fit.MetersPerPixel * 100:F1} units/px  ·  map rotation {fit.RotationDegrees:+0.00;-0.00;0.00}°" +
                         (fit.ScaleDifferencePercent > 1.0 ? $"  ·  X/Y scale differ {fit.ScaleDifferencePercent:F1}%" : string.Empty);
        }
        _lastFit = fit;
        RefreshCalibrationMarkers(fit);
        CalTrace($"markers done ({sw.ElapsedMilliseconds} ms)");
        StartSurvey(fit);
        CalTrace($"survey step done ({sw.ElapsedMilliseconds} ms)");
        UpdateSuggestion();
        CalTrace($"circle done ({sw.ElapsedMilliseconds} ms)");
        CalHintText = BuildCalibrationHint(fit);
        OnPropertyChanged(nameof(CalibrationSummary));
        CalTrace($"done in {sw.ElapsedMilliseconds} ms");
    }

    private static void CalTrace(string step) => AppLogger.Info($"[MapCal] rebuild: {step}");

    private string BuildCalibrationHint(MapCalFit? fit)
    {
        int used = _calPoints.Count(p => p.Enabled);

        if (fit is not null && fit.SuspectIndex >= 0)
            return $"Point {fit.SuspectIndex + 1} looks off — check it (re-take it, or switch it off). With only {used} points the tool can't always tell which one is wrong; more points make that check dependable.";

        if (!_surveyEnough && used >= MapCalibrationMath.MaxPoints)
            return $"You have reached the {MapCalibrationMath.MaxPoints}-reading limit without the survey saying it has enough. Check the survey line below, and remove or re-take any reading that looks wrong.";

        if (_surveyEnough)
            return "The survey has enough readings. You can press Apply to publish the flat fit now; these same readings will be used to place correction pins in the next step.";

        if (used < MapCalibrationMath.MaxPoints)
        {
            string next;
            if (_suggested is not null)
                next = "Next: go to the circled area on the map and click where you are. If you can't get there, press \"Not here\".";
            else if (!string.IsNullOrEmpty(_landScanProblem))
                next = $"Next: go somewhere on land that is far from your other readings and click where you are. (No circle shown: {_landScanProblem}.)";
            else if (_landMask is null)
                next = "Next: go somewhere on land that is far from your other readings and click where you are. (Scanning the map for land…)";
            else
                next = "Next: go somewhere on land that is far from your other readings and click where you are.";

            if (used == MapCalibrationMath.MinPoints)
                next += " With exactly 3 points the fit is exact, so any misclick is invisible.";
            else if (used == MapCalibrationMath.MinPoints + 1)
                next += " With 4 points the tool can't tell which is wrong if one is off.";
            return next;
        }

        if (fit is null) return "Take at least 3 readings (8 recommended), then Apply.";
        if (fit.RmsMeters <= 6)
            return "The readings agree closely. Press Apply to publish, or add more points to tighten it further.";
        return "The readings don't agree very well (typical error " + $"{fit.RmsMeters:F0} m). If a point is flagged, fix it; otherwise add more points around the map.";
    }

    internal void SetCalibrationPointEnabled(int index, bool enabled)
    {
        if (index < 0 || index >= _calPoints.Count || _calPoints[index].Enabled == enabled) return;
        AppLogger.Info($"[MapCal] reading {index + 1} switched {(enabled ? "on" : "off")}");
        _calPoints[index] = _calPoints[index] with { Enabled = enabled };
        Dispatcher.UIThread.Post(RebuildCalibrationRows);        // not inline: this runs inside a row's own property setter
    }

    internal void RemoveCalibrationPoint(int index)
    {
        if (index < 0 || index >= _calPoints.Count) return;
        AppLogger.Info($"[MapCal] reading {index + 1} removed");
        _calPoints.RemoveAt(index);
        Dispatcher.UIThread.Post(RebuildCalibrationRows);
    }

    [RelayCommand]
    private void ClearCalibrationPoints()
    {
        _calPoints.Clear();
        CalibrationStatus = "Cleared the list. The map itself is unchanged until you Apply.";
        RebuildCalibrationRows();
    }

    /// <summary>
    /// Records where the player says they actually are, paired with where the server says they are. Called by the view on
    /// a left-click that wasn't a drag, while CalibrationMode is on. Adds one reading to the list.
    /// </summary>
    public void CaptureCalibrationPoint(double pixelX, double pixelY, double zoom = double.NaN, bool? fullImage = null)
    {
        // Where the click landed, in the same terms the map image is described in. Every click (accepted or not) is
        // logged with this, so a calibration that behaves oddly can be traced back to exactly where the points were.
        string clickAt = $"px ({pixelX:F0}, {pixelY:F0}) = {pixelX / ImageWidth * 100:F1}% across, {pixelY / ImageHeight * 100:F1}% down";

        if (!_haveSelfWorld)
        {
            RejectCalibrationClick("the server hasn't sent your position yet. Wait for your marker to appear, then click again.", clickAt);
            return;
        }

        // A stale position is the dangerous failure here, because it fails SILENTLY: the click would be paired with
        // wherever you were when the last update arrived, producing a confidently wrong calibration rather than an
        // error. Anything older than a few seconds is rejected instead.
        var age = DateTime.UtcNow - _selfWorldAtUtc;
        if (age > TimeSpan.FromSeconds(5))
        {
            RejectCalibrationClick($"your position is {age.TotalSeconds:F0}s out of date. Wait for it to update, then click again.", clickAt);
            return;
        }

        if (_calPoints.Count >= MapCalibrationMath.MaxPoints)
        {
            RejectCalibrationClick($"that's the maximum of {MapCalibrationMath.MaxPoints} points. Remove some first.", clickAt);
            return;
        }

        // A second click almost on top of an existing point is nearly always an accidental double-click, and adds nothing.
        const double minSeparationPx = 100;
        int near = MapCalibrationMath.NearbyPoint(_calPoints, pixelX, pixelY, minSeparationPx);
        if (near >= 0)
        {
            double dx = _calPoints[near].Px - pixelX, dy = _calPoints[near].Py - pixelY;
            double distPx = Math.Sqrt(dx * dx + dy * dy);
            var (upx, upy) = _calibration.UnitsPerPixel;
            double metersPerPx = (upx + upy) / 2.0 / 100.0;
            string metres = double.IsFinite(metersPerPx) ? $" (about {distPx * metersPerPx:F0} m)" : string.Empty;
            string advice = _suggested is not null ? "Fly to the circled area and click there." : "Fly somewhere else on the map and click there.";
            RejectCalibrationClick($"it is only {distPx:F0} px{metres} from point {near + 1}, and readings must be at least {minSeparationPx:F0} px apart. {advice}", clickAt);
            return;
        }

        string fromCircle = string.Empty;
        if (_suggested is { } sug)
        {
            double dx = sug.X - pixelX, dy = sug.Y - pixelY;
            fromCircle = $", {Math.Sqrt(dx * dx + dy * dy):F0} px from the suggested spot";
        }

        _calPoints.Add(new MapCalPoint(_selfWorldX, _selfWorldY, pixelX, pixelY));
        AppLogger.Info($"[MapCal] click accepted at {clickAt} as point {_calPoints.Count}{fromCircle} | {DescribeClickContext(zoom, fullImage)}");
        _rejectedSpots.Clear();
        CalWarningText = null;
        CalibrationStatus = $"Point {_calPoints.Count} added.";
        RebuildCalibrationRows();
    }

    /// <summary>
    /// After publishing (or resetting), re-reads the server's calibration into the connection's copy BEFORE the local
    /// cache adopts the new revision. The map's refresh loop compares the connection's copy against the local cache
    /// every tick; if that copy still held the OLD revision, the loop saw a "different" revision, re-adopted the old
    /// calibration and undid the change, until a restart fetched fresh server info.
    /// </summary>
    private async Task RefreshServerCalibrationCopyAsync(int publishedRevision)
    {
        try
        {
            await _connection.GetSessionInfoAsync().ConfigureAwait(false);
            if (_connection.MapCalRevision != publishedRevision)
                AppLogger.Warn($"[MapCal] Published revision {publishedRevision}, but the server now reports revision {_connection.MapCalRevision}.");
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[MapCal] Could not refresh the server's calibration after publishing; the map may revert until the app reconnects", ex);
        }
    }

    [RelayCommand]
    private async Task ApplyCalibrationAsync()
    {
        if (!MapCalibrationMath.TryFit(_calPoints, out var fit, out var fitError))
        {
            CalibrationStatus = fitError;
            return;
        }
        if (!fit.Affine.TryToBounds(ImageWidth, ImageHeight, out double minX, out double maxX, out double minY, out double maxY))
        {
            CalibrationStatus = "That fit is unusable. Check each point was taken where you were actually standing.";
            return;
        }

        // For working out which readings disagree and why: one line with every reading's pixel position and its error,
        // to be matched against the per-click lines above (same pixel positions).
        AppLogger.Info($"[MapCal] Apply: {fit.UsedCount} readings, typical error {fit.RmsMeters:F1} m, worst {fit.MaxMeters:F1} m | " +
                       string.Join("; ", fit.Points.Where(p => p.Used).Select(p => $"px({_calPoints[p.Index].Px:F0},{_calPoints[p.Index].Py:F0}) error {p.ErrorMeters:F1} m")));

        // Published to the server rather than applied locally. The server is authoritative — it validates, bumps the
        // revision and serves the result to every player — so committing it here first would leave this client showing
        // something the server might reject, and would silently diverge from everyone else if it did.
        try
        {
            var resp = await _connection.SetMapCalibrationAffineAsync(fit.Affine, MapCalibrationMath.ToJson(_calPoints)).ConfigureAwait(false);
            if (!resp.Ok)
            {
                CalibrationStatus = resp.Error switch
                {
                    "NOT_ADMIN"   => "Only a server admin can change the map calibration.",
                    "BAD_AFFINE"  => "The server rejected that fit as unusable (a map scale outside anything realistic).",
                    "BAD_POINTS"  => "The server rejected the list of readings.",
                    _             => $"The server rejected the calibration ({resp.Error}).",
                };
                return;
            }

            int revision = resp.Data?["revision"]?.GetValue<int>() ?? (_calibration.Revision + 1);
            await RefreshServerCalibrationCopyAsync(revision).ConfigureAwait(false);
            _calibration.AdoptFromServer(minX, maxX, minY, maxY, revision, fit.Affine, _calPoints.ToList());
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[Map] SetMapCalibrationAffineAsync failed", ex);
            CalibrationStatus = "Could not reach the server to publish the calibration.";
            return;
        }

        int used = fit.UsedCount;
        CalibrationStatus =
            $"Published to the server (revision {_calibration.Revision}) from {used} points — every player picks this up on their next connect. " +
            $"Typical error {fit.RmsMeters:F1} m, worst {fit.MaxMeters:F1} m." +
            (used < MapCalibrationMath.RecommendedPoints ? $" (Only {used} points: {MapCalibrationMath.RecommendedPoints}+ is recommended.)" : string.Empty);

        RebuildTrailPoints();
        RebuildCalibrationRows();                      // the list stays so more points can be added later
        _ = RefreshCoreAsync(default, showBusy: false);
    }

    [RelayCommand]
    private async Task ResetCalibrationAsync()
    {
        // Also goes through the server: resetting is as much a server-wide change as applying, and a local-only reset
        // would leave this client disagreeing with everyone else about the same map.
        _calibration.ResetToDefaults();
        try
        {
            var resp = await _connection.SetMapCalibrationAsync(
                _calibration.MinX, _calibration.MaxX,
                _calibration.MinY, _calibration.MaxY).ConfigureAwait(false);
            if (!resp.Ok)
            {
                CalibrationStatus = resp.Error == "NOT_ADMIN"
                    ? "Only a server admin can reset the map calibration."
                    : $"The server rejected the reset ({resp.Error}).";
                return;
            }
            int revision = resp.Data?["revision"]?.GetValue<int>() ?? (_calibration.Revision + 1);
            await RefreshServerCalibrationCopyAsync(revision).ConfigureAwait(false);
            _calibration.AdoptFromServer(_calibration.MinX, _calibration.MaxX,
                _calibration.MinY, _calibration.MaxY, revision);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[Map] Calibration reset failed", ex);
            CalibrationStatus = "Could not reach the server to reset the calibration.";
            return;
        }

        _calPoints.Clear();
        CalibrationStatus = "Reset to the built-in defaults, server-wide.";
        RebuildTrailPoints();
        RebuildCalibrationRows();
        _ = RefreshCoreAsync(default, showBusy: false);
    }

    /// <summary>
    /// Waypoints visible to this player: their own, plus any belonging to
    /// someone currently in their party. The split between "mine" and
    /// "theirs" comes from the server's own `mine` flag rather than being
    /// re-derived here, so the client never has to hold its own idea of
    /// who's in the party.
    /// </summary>
    public ObservableCollection<MapWaypointViewModel> Waypoints { get; } = new();

    /// <summary>
    /// Label applied to the next waypoint placed by right-clicking the map.
    /// A text box plus right-click is deliberately used instead of a modal
    /// prompt: placing a marker is a fast, repeated action during play, and
    /// a dialog per placement would make it tedious.
    /// </summary>
    [ObservableProperty] private string _newWaypointLabel = string.Empty;

    /// <summary>Set when the server refuses a waypoint (label rules, per-player cap, feature disabled).</summary>
    [ObservableProperty] private string? _waypointStatus;

    /// <summary>
    /// Whether newly placed waypoints are shared with the party. Off by
    /// default — a waypoint is private unless its author opts in, and that
    /// default is deliberately not remembered between sessions, so sharing
    /// is always a fresh decision rather than something left switched on
    /// from a previous play session.
    /// </summary>
    [ObservableProperty] private bool _shareNewWaypoints;

    /// <summary>Keeps the view centred on your own marker after every refresh.</summary>
    [ObservableProperty] private bool _followSelf;

    /// <summary>
    /// Saves a PNG of the map at the moment your dino dies, before the
    /// trail is discarded. Without this the trail simply vanishes with the
    /// dino and there is no way to review the route afterwards.
    /// </summary>
    [ObservableProperty] private bool _captureTrailAtDeath;

    /// <summary>Draws a line through everywhere you've personally walked on the current dino.</summary>
    [ObservableProperty] private bool _showTrail = true;

    /// <summary>Last reported position for the local player, in map pixels. Null until a first position arrives.</summary>
    [ObservableProperty] private Point? _selfPixel;

    /// <summary>
    /// Which way the player is looking, in degrees clockwise from map-right,
    /// ready to feed a RotateTransform directly.
    ///
    /// The map projects world X to screen-right and world Y to screen-down,
    /// so a screen rotation is just atan2(worldY, worldX) with no sign
    /// correction — the two "downward" conventions happen to agree here.
    /// A marker drawn pointing right at 0 degrees therefore ends up
    /// pointing the right way once rotated.
    /// </summary>
    [ObservableProperty] private double _lookAngleDegrees;

    /// <summary>False when the server sent no usable facing, so the indicator can be hidden rather than stuck pointing east.</summary>
    [ObservableProperty] private bool _hasLookDirection;

    // Bound individually because Avalonia's TranslateTransform takes two
    // doubles, not a Point, and because SelfPixel is nullable — these give
    // the view a non-null value to bind without a converter.
    public double SelfPixelX => SelfPixel?.X ?? 0;
    public double SelfPixelY => SelfPixel?.Y ?? 0;

    /// <summary>The counter-scale as a plain bindable value, so the look cone can hold a constant on-screen size like the markers do.</summary>
    [ObservableProperty] private double _markerScaleValue = 1.0;

    /// <summary>Zone outline width, counter-scaled to stay ~2px on screen at any zoom.</summary>
    [ObservableProperty] private double _zoneStrokeThickness = 2.0;

    partial void OnSelfPixelChanged(Point? value)
    {
        OnPropertyChanged(nameof(SelfPixelX));
        OnPropertyChanged(nameof(SelfPixelY));
    }

    /// <summary>
    /// The trail polyline in MAP PIXEL space, rebuilt whenever a point is
    /// appended. Stored as a fresh list per rebuild rather than mutated in
    /// place, because Polyline.Points does not observe collection changes —
    /// it redraws on property assignment only.
    ///
    /// NEVER null, and non-nullable for that reason. Polyline.Points is
    /// handed straight to PolylineGeometry, which passes it to
    /// AvaloniaList's constructor — and that throws ArgumentNullException
    /// on null. Because it happens during the layout pass rather than in
    /// response to any user action, a null here takes down the whole app
    /// the moment the Map panel is rendered, not just the trail. An empty
    /// list draws nothing, which is exactly what "no trail" should look
    /// like anyway.
    /// </summary>
    [ObservableProperty] private IList<TrailSegmentViewModel> _trailSegments = new List<TrailSegmentViewModel>();

    /// <summary>Counter-scaled so the trail keeps a constant on-screen width, same reasoning as MapDotViewModel.Scale.</summary>
    [ObservableProperty] private double _trailThickness = 2.0;

    /// <summary>
    /// Trail vertices in WORLD units, not pixels. Kept in world space so a
    /// future calibration change re-projects the existing trail correctly
    /// instead of bending it — the same reasoning that keeps waypoints in
    /// world units server-side.
    /// </summary>
    // A LIST OF SEGMENTS, not one continuous path. A respawn or an admin
    // teleport moves you across the island between two samples, and a
    // single polyline would draw a straight line through everything in
    // between as though you had walked it. Breaking the trail at those
    // jumps keeps it an honest record of where you actually went — which
    // matters directly for the calibration workflow, where the intended
    // process is to spawn at one corner and then again at the opposite one.
    private readonly List<List<(double X, double Y)>> _trailWorld = new();

    /// <summary>
    /// Distance between consecutive samples above which the trail is
    /// broken rather than joined. The fastest dinosaur manages roughly
    /// 1,400 world units a second, so even a slow one-second poll cannot
    /// legitimately produce a gap anywhere near this — anything larger is
    /// a spawn, a teleport, or a position source switching underneath us.
    /// </summary>
    private const double TrailBreakDistanceWorld = 20000.0;

    /// <summary>
    /// Minimum world-unit distance between stored trail points. Without
    /// it, a stationary player accumulates thousands of identical vertices
    /// at the poll rate — which at the faster refresh rates this now
    /// supports would be several per second.
    /// </summary>
    private const double TrailMinStepWorld = 250.0;

    /// <summary>Hard cap on trail length; oldest points are dropped first. A long session otherwise grows without bound.</summary>
    private const int TrailMaxPoints = 4000;

    /// <summary>
    /// Consecutive refreshes in which the local player was absent from the
    /// position list. The server drops dead players from the map, so an
    /// absence is the death signal — but a single missed poll shouldn't
    /// discard a session's trail, hence the threshold.
    /// </summary>
    private int _selfMissingTicks;
    private const int SelfMissingTicksForDeath = 3;

    /// <summary>Raised when the view should re-centre on <see cref="SelfPixel"/>.</summary>
    public event Action? CenterRequested;

    /// <summary>
    /// Raised when the trail is about to be discarded and CaptureTrailAtDeath
    /// is on. The view handles it because rendering a control to a bitmap
    /// needs the visual tree, which a view model has no business touching.
    /// </summary>
    public event Action? CaptureTrailRequested;

    /// <summary>
    /// Called by the view whenever zoom changes. Clamped because the pan/zoom
    /// range spans roughly 0.04 to 8, and an unclamped counter-scale would
    /// make markers pixel-thin at one end and swamp the viewport at the other.
    /// </summary>
    public void SetMarkerScale(double scale)
    {
        if (!double.IsFinite(scale) || scale <= 0) return;
        double clamped = Math.Clamp(scale, 0.15, 30.0);
        if (Math.Abs(clamped - _markerScale) < 0.0001) return;
        _markerScale = clamped;
        foreach (var d in Dots) d.Scale = clamped;
        foreach (var w in Waypoints) w.Scale = clamped;
        foreach (var m in CalMarkers) m.Scale = clamped;
        TrailThickness = 2.0 * clamped;
        CalSuggestStroke = 2.5 * clamped;
        MarkerScaleValue = clamped;
        // Zone AREAS scale with the map — their real extent is the
        // information — but their OUTLINES must not, or they vanish when
        // zoomed out. At the zoom in the first zone screenshot a fixed
        // 40-map-pixel stroke rendered 2.5 screen pixels wide.
        // 1.2 screen pixels, and no per-zone multiplier. The previous 2.0
        // with a 2.2x multiplier for migrating zones rendered a 4.4px ring —
        // at full zoom-out that swamped the zones themselves, which is the
        // "lines get way too thick when zoomed out" problem. State is
        // carried by fill lightness now, so the outline has no extra work
        // to do and can stay hairline.
        ZoneStrokeThickness = 1.2 * clamped;
        foreach (var z in Zones) z.ResolvedStrokeThickness = ZoneStrokeThickness;
        foreach (var h in HeatRegions) h.ResolvedStrokeThickness = ZoneStrokeThickness * 2.5;
    }

    // Native pixel dimensions of Assets/gateway-map.webp.
    public const double ImageWidth = 7800.0;
    public const double ImageHeight = 7817.0;

    // "Coordinate bounds — resolved" — started as the
    // MAP_BOUNDS liveisletracker uses for its own map-light.png, then
    // corrected against a real in-game reading, exactly as that section
    // anticipated ("recalibrate if the newer capture's crop doesn't line
    // up").
    //
    // ── Axis convention (settled by that reading, not assumed) ──
    // The game's Asset Location box reports Lat/Long. Long maps to the
    // image's HORIZONTAL axis and Lat to its VERTICAL axis, both unflipped.
    // All eight combinations of assignment and sign were checked against
    // the reference point below; this is the only one that lands anywhere
    // near it — the next best is out by 44,000 units, this one by 2,854.
    //
    // ── Calibration point #1 ──
    //   image pixel      3263, 5042
    //   in-game          Lat 113,994.153   Long -40,496.912   Alt 72,230.285
    // The pre-correction bounds put that pixel at X -43,351 / Y 178,383, so
    // the capture's crop was offset by +2,854 UU horizontally (about 18px,
    // which is inside the margin of hovering a landmark by eye) and
    // -64,389 UU vertically (409px, far outside it). Both bounds pairs are
    // shifted by those deltas below; the spans are unchanged.
    //
    // ── What is still UNVERIFIED, and how to finish it ──
    // One point can only solve TRANSLATION. It says nothing about SCALE:
    // if the newer capture is also zoomed slightly differently, positions
    // will still drift the further you get from the calibration point,
    // while remaining exact at it. Two hints that scale may be slightly
    // off already: units-per-pixel comes out at 158.33 horizontally vs
    // 157.35 vertically, which should be identical on an unstretched
    // capture, and both numbers are inherited from bounds measured against
    // a DIFFERENT image.
    //
    // To finish: stand somewhere far from the Gateway facility — ideally
    // near the opposite corner of the map, since the further apart the two
    // points are the more precisely they pin the scale — and record the
    // same pair (the cursor readout's "image px" plus the game's Lat/Long).
    // Two points on opposite diagonals determine all four constants
    // exactly, with no assumption left in them.
    // Bounds now live in config/map_calibration.ini and are solved in-app
    // from two reference points — see MapCalibrationService. They were
    // compile-time constants re-derived by hand twice; both derivations
    // used points a few hundred units apart at the Gateway facility, which
    // is why the map lines up there and drifts the further you get from
    // it. Two points, far apart, are what actually determine the scale.
    private readonly MapCalibrationService _calibration = new();

    /// <summary>Exposed so the view can show the current numbers during calibration.</summary>
    public MapCalibrationService Calibration => _calibration;

    private readonly ConnectionService _connection;
    private CancellationTokenSource? _pollCts;

    /// <summary>"party", "species", or "self" — drives which GET_LIVE_MAP_POSITIONS request goes out. "self" is the always-available fallback shown when a server has both party and species modes disabled — see AvailableModes/StartPolling. [Correction] "species" no longer carries a player-picked name: the server derives it from the caller's OWN current (alive) species, so a player can't scout an arbitrary species — see handleGetLiveMapPositions.</summary>
    [ObservableProperty] private string _mode = "party";

    /// <summary>The caller's own party code, mirrored locally after a successful SET/CLEAR — not re-fetched from the server (there's no GET for it; SET/CLEAR are the only two party-code commands, same "player only ever acts on their own" posture as everywhere else).</summary>
    [ObservableProperty] private string? _partyCode;

    [ObservableProperty] private string? _statusText;
    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private bool _isSavingPartyCode;

    public ObservableCollection<MapDotViewModel> Dots { get; } = new();

    /// <summary>
    /// [Correction] — which mode(s) this server
    /// currently offers (ConnectionService.MapPartyModeEnabled/
    /// MapSpeciesModeEnabled, learned from GET_SESSION_INFO). Rebuilt in
    /// StartPolling so a mode an admin disables mid-session disappears
    /// the next time this panel is opened, not just at app startup.
    /// Always has at least one entry — "self" is added whenever BOTH
    /// party and species are disabled, so there's always something to
    /// select and the map can never show as fully non-functional; per
    /// the project's own instruction, the map is never truly "disabled,"
    /// worst case it only ever shows your own location. (Your own
    /// location is actually shown in every mode, not just "self" — see
    /// handleGetLiveMapPositions' own comment — "self" just exists as an
    /// explicit selectable option for the case where party/species
    /// aren't there to also pick from.)
    /// </summary>
    public ObservableCollection<string> AvailableModes { get; } = new();

    // ── Custom Zones ─────────────────────────────────────────────────────
    // Admin-drawn zones for the server's custom prime condition. Everyone sees
    // them when that task is selected. Admins can always see and edit them.

    public ObservableCollection<MapCustomZoneViewModel> CustomZones { get; } = new();

    [ObservableProperty] private bool _showCustomZones = true;

    /// <summary>This session is an admin, so the editor is shown.</summary>
    [ObservableProperty] private bool _canEditCustomZones;

    /// <summary>
    /// The server has a custom prime condition switched on. The editor is shown to admins
    /// either way but can only be used when this is true, since the zones only matter to
    /// a custom condition.
    /// </summary>
    [ObservableProperty] private bool _customZonesEditAvailable;

    /// <summary>Players get their own Custom zones toggle whenever the server's task is custom_zones.</summary>
    [ObservableProperty] private bool _customZonesToggleVisible;

    /// <summary>Edit mode: right-click adds a zone, Ctrl+right-click moves the selected one.</summary>
    [ObservableProperty] private bool _editCustomZones;

    [ObservableProperty] private MapCustomZoneViewModel? _selectedCustomZone;
    [ObservableProperty] private string _customZonesStatus = string.Empty;
    [ObservableProperty] private string _customZonesRequiredText = "0";

    /// <summary>Any custom zone is on the map, so the legend entry is worth showing.</summary>
    [ObservableProperty] private bool _hasCustomZones;

    private bool _customZonesDirty;
    private int _nextTempZoneId = -1;

    private static readonly string[] CustomZonePalette =
        { "#FF8C00", "#00BFFF", "#FF4D9D", "#9ACD32", "#B388FF", "#FFD400", "#20C9A6", "#FF6B5B" };

    partial void OnSelectedCustomZoneChanged(MapCustomZoneViewModel? oldValue, MapCustomZoneViewModel? newValue)
    {
        if (oldValue is not null) { oldValue.IsSelected = false; oldValue.Recompute(WorldToScreen); }
        if (newValue is not null) { newValue.IsSelected = true; newValue.Recompute(WorldToScreen); }
    }

    partial void OnEditCustomZonesChanged(bool value)
    {
        if (!value) SelectedCustomZone = null;
    }

    /// <summary>Called when session info arrives. Rebuilds the zones unless the admin has unsaved edits.</summary>
    private void ApplyCustomPrime()
    {
        var info = _connection.CustomPrime;
        CanEditCustomZones = _connection.IsAdminSession;
        CustomZonesEditAvailable = info.Enabled;
        CustomZonesToggleVisible = info.Enabled && info.ZonesActive;
        if (!CustomZonesEditAvailable && EditCustomZones) EditCustomZones = false;

        if (_customZonesDirty) return;   // never overwrite an admin's unsaved work

        bool show = info.Enabled && (info.ZonesActive || _connection.IsAdminSession);
        int keepId = SelectedCustomZone?.Id ?? 0;

        foreach (var z in CustomZones) z.Edited -= OnCustomZoneEdited;
        CustomZones.Clear();
        if (show)
        {
            var visited = new HashSet<int>(info.Visited);
            foreach (var z in info.Zones)
            {
                var vm = new MapCustomZoneViewModel
                {
                    Id = z.Id, Name = z.Name, Shape = z.Shape == "box" ? "box" : "circle",
                    WorldX = z.X, WorldY = z.Y, RadiusX = z.Rx, RadiusY = z.Ry, Color = z.Color,
                    Visited = visited.Contains(z.Id),
                };
                vm.Edited += OnCustomZoneEdited;
                vm.Recompute(WorldToScreen);
                CustomZones.Add(vm);
            }
            CustomZonesRequiredText = info.Required.ToString();
        }
        HasCustomZones = CustomZones.Count > 0;
        SelectedCustomZone = keepId != 0 ? CustomZones.FirstOrDefault(z => z.Id == keepId) : null;
    }

    private void OnCustomZoneEdited(MapCustomZoneViewModel z)
    {
        z.Recompute(WorldToScreen);
        if (EditCustomZones)
        {
            _customZonesDirty = true;
            CustomZonesStatus = "Unsaved changes.";
        }
    }

    /// <summary>Edit mode, right-click: add a zone at this map position and select it.</summary>
    public void AddCustomZoneAtPixel(double pixelX, double pixelY)
    {
        if (!EditCustomZones || !CanEditCustomZones || !CustomZonesEditAvailable) return;
        if (CustomZones.Count >= 32) { CustomZonesStatus = "At most 32 zones."; return; }

        var (wx, wy) = ScreenToWorld(pixelX, pixelY);
        var vm = new MapCustomZoneViewModel
        {
            Id = _nextTempZoneId--,
            Name = $"Zone {CustomZones.Count + 1}",
            WorldX = wx, WorldY = wy,
            Color = CustomZonePalette[CustomZones.Count % CustomZonePalette.Length],
        };
        vm.Edited += OnCustomZoneEdited;
        vm.Recompute(WorldToScreen);
        CustomZones.Add(vm);
        HasCustomZones = true;
        SelectedCustomZone = vm;
        _customZonesDirty = true;
        CustomZonesStatus = "Unsaved changes.";
    }

    /// <summary>Edit mode, Ctrl+right-click: move the selected zone here.</summary>
    public void MoveSelectedCustomZoneToPixel(double pixelX, double pixelY)
    {
        if (!EditCustomZones || SelectedCustomZone is null) return;
        var (wx, wy) = ScreenToWorld(pixelX, pixelY);
        SelectedCustomZone.WorldX = wx;
        SelectedCustomZone.WorldY = wy;
    }

    [RelayCommand]
    private void DeleteSelectedCustomZone()
    {
        var z = SelectedCustomZone;
        if (z is null) return;
        z.Edited -= OnCustomZoneEdited;
        SelectedCustomZone = null;
        CustomZones.Remove(z);
        HasCustomZones = CustomZones.Count > 0;
        _customZonesDirty = true;
        CustomZonesStatus = "Unsaved changes.";
    }

    [RelayCommand]
    private async Task SaveCustomZonesAsync()
    {
        if (!CanEditCustomZones || !CustomZonesEditAvailable) return;
        if (!int.TryParse(CustomZonesRequiredText, out var required) || required < 0) required = 0;

        var arr = new JsonArray();
        foreach (var z in CustomZones)
        {
            arr.Add(new JsonObject
            {
                // Temporary (negative) ids tell the server to assign real ones.
                ["id"] = z.Id > 0 ? z.Id : 0,
                ["name"] = z.Name,
                ["shape"] = z.Shape,
                ["x"] = Math.Round(z.WorldX),
                ["y"] = Math.Round(z.WorldY),
                ["rx"] = Math.Round(z.RadiusX),
                ["ry"] = Math.Round(z.IsBox ? z.RadiusY : z.RadiusX),
                ["color"] = z.Color,
            });
        }

        CustomZonesStatus = "Saving…";
        try
        {
            var resp = await _connection.SetCustomZonesAsync(arr.ToJsonString(), required).ConfigureAwait(false);
            if (!resp.Ok)
            {
                CustomZonesStatus = resp.Error switch
                {
                    "NOT_ADMIN" => "Only admins can edit custom zones.",
                    "FEATURE_DISABLED" => "The custom prime condition is off on this server.",
                    _ => $"Could not save: {resp.Error}",
                };
                return;
            }
            _customZonesDirty = false;
            await _connection.GetSessionInfoAsync().ConfigureAwait(false);   // refresh with the server's real ids
            CustomZonesStatus = "Saved.";
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[Map] Saving custom zones failed", ex);
            CustomZonesStatus = "Could not reach the server.";
        }
    }

    public MapViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.FeaturesChanged += () => Dispatcher.UIThread.Post(ApplyCustomPrime);
        Dispatcher.UIThread.Post(ApplyCustomPrime);   // session info may already have arrived
        ZoneStyle.Changed += OnZoneStyleChanged;
        foreach (MapZoneType t in Enum.GetValues<MapZoneType>())
            ZoneTypeToggles.Add(new ZoneTypeToggleViewModel(t, ZoneStyle));

        // Feature stamp. Several rounds have been spent unable to tell
        // "this build doesn't contain the change" apart from "the change
        // doesn't work" — the two look identical from a screenshot. One
        // line at construction settles it for every future round.
        _connection.Pushed += OnPushed;

        // The probe used to fire here, in the constructor. The map
        // panel is built during MainWindowViewModel's constructor, which
        // runs BEFORE the connection authenticates — so FetchHeatmapAsync
        // hit its "not Authenticated" guard and returned immediately, every
        // time. HeatmapAvailable stayed false for the whole session and
        // nothing ever asked again, because the refresh path early-returns
        // while the layer is off. The toggle could never appear no matter
        // what companion.ini said.
        //
        // Probing from the poll loop instead: it only runs once
        // authenticated, and it retries until the server actually answers.

        AppLogger.Info(
            $"[Map] Panel built ({MapBuildTag}) — zoneTypes={ZoneTypeToggles.Count}, showZones={ShowZones}, " +
            $"showTrail={ShowTrail}, styleFile={ZoneStyle.ConfigPath}");
    }

    /// <summary>Called by MainWindowViewModel when this becomes the selected panel.</summary>
    /// <summary>
    /// Called ONCE, at app composition
    /// (MainWindowViewModel), not on every panel navigation any more — see
    /// this class's own header comment. Panel navigation now only flips
    /// IsActive.
    /// </summary>
    public void StartPolling()
    {
        StopPolling(); // guard against being called twice, e.g. a reconnect re-driving composition

        // [Correction] Server-side toggle, re-read fresh — see
        // RefreshAvailableModes; also re-run on every IsActive
        // false→true edge now, not just here.
        RefreshAvailableModes();

        // Zones must be on screen quickly after the panel opens.
        //
        // A previous attempt at this only reset _lastZonePollUtc, on the
        // theory that no first fetch was happening. That was wrong twice
        // over: the field already starts at MinValue so the first poll tick
        // always fetched, and the fetch that happens is the one the server
        // answers empty by design. See the zone warm-up fields for the real
        // mechanism. The interval stays at 120s for the steady state, which
        // was a deliberate r13 decision and is still right.
        _lastZonePollUtc = DateTime.MinValue;
        _zonesEverPopulated = false;
        _zoneWarmupAttempts = 0;

        var cts = new CancellationTokenSource();
        _pollCts = cts;
        _ = PollLoopAsync(cts.Token);
    }

    /// <summary>
    /// No longer called by panel
    /// navigation (see IsActive) — kept for real teardown (app shutdown),
    /// and as StartPolling's own re-entry guard.
    /// </summary>
    public void StopPolling()
    {
        _pollCts?.Cancel();
        _pollCts = null;
    }

    /// <summary>IsActive == false runs the position poll at this many times the current base interval — a FRESH multiply each tick against whatever the base currently is (server-provided or DefaultPollInterval), never against an already-throttled value, so it can't compound.</summary>
    private const int InactivePollMultiplier = 4;

    /// <summary>
    /// [Overlays] True while the mini-map overlay is showing: positions then keep polling at the normal rate even though
    /// the Map panel itself isn't on screen (otherwise they would arrive at a quarter of the speed).
    /// </summary>
    public bool KeepPollingFast { get; set; }

    private async Task PollLoopAsync(CancellationToken ct)
    {
        try
        {
            while (!ct.IsCancellationRequested)
            {
                await RefreshCoreAsync(ct, showBusy: false).ConfigureAwait(false);
                // Waypoints are near-static, so re-fetching them at the
                // position poll rate was pure cost — a request every 250ms
                // and a chance to disturb the list mid-click. Add, delete
                // and share still refresh immediately, so the only thing
                // this delays is picking up a party member's new waypoint.
                // Fast while waiting for the server's discovery walk to
                // finish, slow once it has answered — see the warm-up
                // fields for why the first answer is always empty.
                var zoneInterval =
                    (!_zonesEverPopulated && _zoneWarmupAttempts < ZoneWarmupMaxAttempts)
                        ? ZoneWarmupInterval
                        : ZonePollInterval;

                if (ShowZones && (DateTime.UtcNow - _lastZonePollUtc) >= zoneInterval)
                {
                    _lastZonePollUtc = DateTime.UtcNow;
                    await RefreshZonesAsync(ct).ConfigureAwait(false);
                    // Rides the same timer rather than getting its own. The
                    // heatmap is a rolling picture, not an event — nothing
                    // about it needs to be fresher than the zone poll, and
                    // a second timer would mean a second Build() on the
                    // server for no visible gain.
                    //
                    // Until the server has answered once, this is also the
                    // availability probe. Asking again after it has answered
                    // would be pointless traffic, so _heatmapProbed latches.
                    if (_connection.State != ConnectionState.Authenticated)
                    {
                        // A drop means the next connection might be a
                        // different server, or the same one after an ini
                        // edit. Re-ask rather than carrying a stale answer.
                        _heatmapProbed = false;

                        // Same reasoning, and the same empty-first-reply
                        // problem again: a reconnected server may have to
                        // redo its discovery walk, so go back to the fast
                        // interval rather than waiting out the slow one.
                        _zonesEverPopulated = false;
                        _zoneWarmupAttempts = 0;
                    }
                    else if (!_heatmapProbed)
                    {
                        _heatmapProbed = true;
                        await FetchHeatmapAsync(applyCells: false, ct).ConfigureAwait(false);
                    }
                    else
                    {

                        await RefreshHeatmapAsync(ct).ConfigureAwait(false);
                    }
                }

                if ((DateTime.UtcNow - _lastWaypointPollUtc) >= WaypointPollInterval)
                {
                    _lastWaypointPollUtc = DateTime.UtcNow;
                    await RefreshWaypointsAsync(ct).ConfigureAwait(false);
                }

                var interval = _connection.MapRefreshIntervalMs > 0
                    ? TimeSpan.FromMilliseconds(_connection.MapRefreshIntervalMs)
                    : DefaultPollInterval;
                // Throttle while inactive —
                // always a fresh ×4 off the base interval just computed
                // above, never off _lastIntervalMs or any other value this
                // loop already throttled, so repeated inactive ticks can't
                // compound into something slower and slower.
                if (!IsActive && !KeepPollingFast) interval = TimeSpan.FromMilliseconds(interval.TotalMilliseconds * InactivePollMultiplier);
                CanCalibrate = _connection.IsAdminSession;
                CanEditCustomZones = _connection.IsAdminSession;
                CustomZonesEditAvailable = _connection.CustomPrime.Enabled;

                // One integer comparison per tick; the body only runs when
                // an admin has actually published a new calibration.
                if (_connection.MapCalRevision >= 0 &&
                    _calibration.AdoptFromServer(
                        _connection.MapCalMinX, _connection.MapCalMaxX,
                        _connection.MapCalMinY, _connection.MapCalMaxY,
                        _connection.MapCalRevision,
                        _connection.MapCalAffine, _connection.MapCalPoints))
                {
                    // Everything already on screen was projected with the
                    // old bounds, so re-project rather than waiting for it
                    // to drift out over the next few refreshes.
                    RebuildTrailPoints();
                    _lastZonePollUtc = DateTime.MinValue;
                    await RefreshWaypointsAsync(ct, force: true).ConfigureAwait(false);
                }
                // Keeps the live "distance from point A" readout current.
                if (CalibrationMode) OnPropertyChanged(nameof(CalibrationSummary));
                _lastIntervalMs = interval.TotalMilliseconds;
                _intervalFromServer = _connection.MapRefreshIntervalMs > 0;

                // A linked, PER-ITERATION
                // token so OnIsActiveChanged can cancel just this wait (see
                // _delayInterruptCts) without tearing down the whole loop —
                // the outer ct (StopPolling) still ends the loop for real,
                // this one only ever wakes it up early. Swallow the
                // interrupt specifically (ct itself not cancelled) and fall
                // straight through to the next iteration, which is exactly
                // the "instant refresh" the false→true edge asks for —
                // IsActive is already true by the time this observes the
                // interrupt, so the interval computed at the top of the
                // NEXT iteration is already the normal, unthrottled one.
                using (var delayCts = CancellationTokenSource.CreateLinkedTokenSource(ct))
                {
                    _delayInterruptCts = delayCts;
                    try
                    {
                        await Task.Delay(interval, delayCts.Token).ConfigureAwait(false);
                    }
                    catch (OperationCanceledException) when (!ct.IsCancellationRequested)
                    {
                        // interrupted by OnIsActiveChanged — not a real cancellation, just skip the rest of this wait
                    }
                    finally
                    {
                        _delayInterruptCts = null;
                    }
                }
            }
        }
        catch (OperationCanceledException)
        {
            // normal — StopPolling() was called (real teardown now, not panel navigation — see StopPolling's own comment)
        }
    }

    /// <summary>
    /// The Refresh button. Shows the busy state; the background poll does
    /// not — see RefreshCoreAsync.
    /// </summary>
    [RelayCommand]
    private Task RefreshAsync(CancellationToken ct = default) => RefreshCoreAsync(ct, showBusy: true);

    /// <summary>
    /// showBusy exists because IsLoading is
    /// bound to the Refresh button's IsEnabled. The poll loop calls this
    /// several times a second, so having it toggle IsLoading disabled and
    /// re-enabled the button on every tick — at a 250ms interval that is
    /// four flickers a second.
    ///
    /// A background poll has no business reporting busy state at all: the
    /// user didn't ask for it and nothing should visibly change because
    /// one happened. Only the explicit Refresh command sets it.
    /// </summary>
    private async Task RefreshCoreAsync(CancellationToken ct, bool showBusy)
    {
        if (AvailableModes.Count == 0)
        {
            StatusText = "The map isn't enabled on this server.";
            return;
        }

        // SendAsync throws InvalidOperationException
        // ("Not connected") when there's no live connection, e.g. mid
        // reconnect-loop. This poll loop runs for as long as the Map panel
        // is selected, independent of connection state — unlike
        // AccountInfoViewModel's points polling, which only ever runs
        // while ALREADY connected (its own StartPolling/StopPolling are
        // wired to StateChanged, not panel selection) — so it has to
        // handle "not currently connected" as an ordinary, expected poll
        // outcome rather than something that should ever throw past this
        // method. Checking State first avoids the exception in the
        // common case; the catch (Exception) below is a deliberate
        // backstop for anything else network-related that could still
        // slip through (a drop mid-request, etc.) — an unobserved
        // exception from here previously crashed the entire app (see
        // AsyncRelayCommand's own exception-propagation behavior).
        if (_connection.State != ConnectionState.Authenticated)
        {
            // Reached before any await, so this is still on whichever
            // thread called in — the poll loop's, not necessarily the UI's.
            await Dispatcher.UIThread.InvokeAsync(Dots.Clear);
            StatusText = "Not connected.";
            return;
        }

        if (showBusy) IsLoading = true;
        try
        {
            var sw = System.Diagnostics.Stopwatch.StartNew();
            var resp = await _connection.GetLiveMapPositionsAsync(Mode, ct).ConfigureAwait(false);
            double swMs = sw.Elapsed.TotalMilliseconds;
            if (ct.IsCancellationRequested) return;

            if (!resp.Ok || resp.Data?["positions"] is not JsonArray arr)
            {
                StatusText = resp.Error ?? "Failed to load live positions.";
                return;
            }

            // Built into a local list first, then swapped on the UI thread
            // below — same reasoning as RefreshWaypointsAsync. Mutating a
            // bound ObservableCollection from the thread-pool thread this
            // continuation runs on can leave Avalonia's container generator
            // holding containers for removed items.
            var newDots = new List<MapDotViewModel>();
            bool sawSelf = false;
            var diag = new System.Text.StringBuilder();
            foreach (var node in arr)
            {
                if (node is not JsonObject obj) continue;
                var pos = LiveMapPosition.FromJson(obj);
                var (sx, sy) = WorldToScreen(pos.WorldX, pos.WorldY);
                newDots.Add(new MapDotViewModel(pos.SteamId, pos.DisplayName, sx, sy, _markerScale));

                if (pos.IsMine)
                {
                    sawSelf = true;
                    SelfPixel = new Point(sx, sy);
                    // Kept in WORLD units for calibration: the whole point
                    // is to pair "where the server says I am" with "where
                    // the player says that is on the image", and the pixel
                    // half of that pair is only meaningful once solved.
                    _selfWorldX = pos.WorldX;
                    _selfWorldY = pos.WorldY;
                    _selfWorldZ = pos.WorldZ;
                    _selfLookX = pos.LookX;
                    _selfLookY = pos.LookY;
                    _haveSelfWorld = true;
                    _selfWorldAtUtc = DateTime.UtcNow;
                    _selfInFreecam = pos.IsFreecam;

                    // A near-zero vector means the server had no camera
                    // forward for this tick; showing the indicator anyway
                    // would leave it frozen pointing east, which reads as
                    // real information rather than as missing data.
                    double lookLen = Math.Sqrt(pos.LookX * pos.LookX + pos.LookY * pos.LookY);
                    if (lookLen > 0.001)
                    {
                        LookAngleDegrees = Math.Atan2(pos.LookY, pos.LookX) * 180.0 / Math.PI;
                        HasLookDirection = true;
                    }
                    else HasLookDirection = false;

                    // Free-cam movement is the camera's, not the dinosaur's,
                    // so it stays out of the walked trail — otherwise an
                    // admin's flight path would be drawn as if they'd walked
                    // it, and the trail would no longer mean what it claims.
                    if (!pos.IsFreecam) AppendTrailPoint(pos.WorldX, pos.WorldY);
                }

                if (diag.Length > 0) diag.Append("   //   ");
                // Raw values, deliberately unrounded and unformatted — the
                // whole point is to see exactly what arrived on the wire.
                diag.Append($"{pos.DisplayName}: recv X {pos.WorldX:0.##} Y {pos.WorldY:0.##} Z {pos.WorldZ:0.##} -> px {sx:F0},{sy:F0}");
                if (sx < 0 || sy < 0 || sx > ImageWidth || sy > ImageHeight)
                    diag.Append(" [OFF-IMAGE]");
            }
            // Interval and measured round-trip appended so "the update rate
            // is slow" becomes a number rather than an impression. The three
            // values distinguish the plausible causes from each other:
            //   interval=4000 (client default) -> the server isn't sending
            //     mapRefreshIntervalMs, so companion.ini wasn't updated or
            //     the DLL wasn't rebuilt.
            //   interval small but rtt large -> the poll is fine and the
            //     server is slow to answer.
            //   both small but dots still lag -> the position SOURCE is
            //     stale, i.e. still on capture rather than heartbeat.
            diag.Append($"   //   interval {_lastIntervalMs:F0}ms ({(_intervalFromServer ? "from server" : "CLIENT DEFAULT — server did not send one")}), last rtt {swMs:F0}ms");
            DotDiagnosticText = diag.Length > 0 ? diag.ToString() : null;

            await Dispatcher.UIThread.InvokeAsync(() =>
            {
                Dots.Clear();
                foreach (var d in newDots) Dots.Add(d);
            });

            HandleSelfPresence(sawSelf);
            // Follow is no longer driven from here. It used to fire
            // CenterRequested on every refresh, which snapped the viewport
            // once per poll — four jumps a second at a 250ms interval. The
            // view now eases toward SelfPixel on its own ~60fps timer
            // instead, so following stays smooth regardless of how often
            // positions arrive. CenterRequested is left for the Center
            // button, where an instant jump is what's wanted.
            StatusText = Dots.Count > 0 ? null : Mode switch
            {
                "party" => "No party members visible right now.",
                // [Correction] Species is now derived server-side from the
                // caller's OWN current (alive) species — see
                // handleGetLiveMapPositions' own comment for why this is
                // no longer a free-text field the player picks. An empty
                // result here most likely means the caller isn't
                // currently alive and playing a dinosaur, not that
                // "nobody else is."
                "species" => "No one else is currently playing your species (or you're not alive right now).",
                _ => "You aren't currently visible on the map (not alive right now).",
            };
        }
        catch (OperationCanceledException)
        {
            // normal — StopPolling() was called (real teardown, not panel navigation any more — see StopPolling's own comment)
        }
        catch (Exception ex)
        {
            // See this method's own comment above.
            StatusText = "Connection error — will retry.";
            AppLogger.Warn("[Map] RefreshAsync failed", ex);
        }
        finally
        {
            if (showBusy) IsLoading = false;
        }
    }

    /// <summary> "Coordinate bounds — resolved" — unflipped linear map from raw world units onto gateway-map.webp's own pixel space. Public/static so MapView's code-behind (or a future unit test) can call it without needing a live view model.</summary>
    public (double ScreenX, double ScreenY) WorldToScreen(double worldX, double worldY)
    {
        // One place applies the calibration: the bounds, or - when an admin has calibrated from several readings - the full affine.
        return _calibration.WorldToPixel(worldX, worldY);
    }

    /// <summary>
    /// Inverse of WorldToScreen — image pixel space back to raw world units.
    /// Exists purely for calibration: MapView shows the world coordinate
    /// under the cursor so the four MinX/MaxX/MinY/MaxY constants can be
    /// checked against the game's own "Asset Location" readout directly,
    /// instead of eyeballing whether dots land in the right place. Two
    /// known reference points (a distinctive landmark, and somewhere far
    /// from it on the opposite diagonal) are enough to solve for all four.
    /// </summary>
    public (double WorldX, double WorldY) ScreenToWorld(double screenX, double screenY)
    {
        return _calibration.PixelToWorld(screenX, screenY);
    }

    /// <summary>Live world coordinate under the mouse pointer, formatted for the calibration readout. Empty until the pointer has been over the map.</summary>
    [ObservableProperty] private string? _cursorWorldText;

    /// <summary>
    /// Raw, unmodified worldX/worldY exactly as GET_LIVE_MAP_POSITIONS
    /// delivered them, plus the pixel they resolve to. Diagnostic only.
    ///
    /// This exists because the dot's position has been wrong in a way that
    /// resisted being worked out from screenshots: the value implied by
    /// where the dot APPEARS hasn't matched any clean transformation of
    /// the known-correct position (a 10x scale puts it off the bottom of
    /// the image; the dot renders above the top-left). Rather than keep
    /// inferring the number from measured pixels, this prints it.
    ///
    /// It also settles a second question at a glance: whether the server
    /// is running the build that sources positions from the verified
    /// capture path, or still the older heartbeat one. Those two produce
    /// very different numbers for the same standing position.
    /// </summary>
    [ObservableProperty] private string? _dotDiagnosticText;

    partial void OnModeChanged(string value) => _ = RefreshAsync();

    [RelayCommand]
    private async Task ApplyPartyCodeAsync()
    {
        if (string.IsNullOrWhiteSpace(PartyCode)) return;
        // Same "not connected shouldn't throw" reasoning as RefreshAsync above.
        if (_connection.State != ConnectionState.Authenticated)
        {
            StatusText = "Not connected.";
            return;
        }
        IsSavingPartyCode = true;
        try
        {
            var resp = await _connection.SetPartyCodeAsync(PartyCode.Trim());
            StatusText = resp.Ok ? "Party code set — party members will now see you." : (resp.Error ?? "Failed to set party code.");
            if (resp.Ok) _ = RefreshAsync();
        }
        catch (Exception ex)
        {
            StatusText = "Connection error — try again.";
            AppLogger.Warn("[Map] ApplyPartyCodeAsync failed", ex);
        }
        finally { IsSavingPartyCode = false; }
    }

    /// <summary>
    /// Tracks whether the local player is still on the map, and treats a
    /// sustained absence as death — the server drops dead players from the
    /// position list, so absence is the only death signal the map gets.
    ///
    /// Thresholded rather than acting on the first miss: a single dropped
    /// or empty poll (reconnect, a tick where the pawn read failed) would
    /// otherwise throw away a whole session's trail, and a trail cannot be
    /// reconstructed once it's gone.
    /// </summary>
    private void HandleSelfPresence(bool sawSelf)
    {
        if (sawSelf) { _selfMissingTicks = 0; return; }

        _selfMissingTicks++;
        if (_selfMissingTicks < SelfMissingTicksForDeath) return;
        if (TotalTrailPoints() == 0) return;

        // Capture BEFORE clearing — the whole point of the toggle is to
        // preserve the route that is about to disappear. The view saves
        // synchronously off this event so the trail is still on screen
        // when the bitmap is taken.
        if (CaptureTrailAtDeath) CaptureTrailRequested?.Invoke();

        _trailWorld.Clear();
        TrailSegments = new List<TrailSegmentViewModel>();
        SelfPixel = null;
        HasLookDirection = false;
    }

    /// <summary>
    /// Appends to the trail if the player has moved far enough to be worth
    /// a new vertex. Distance-gated rather than time-gated so a stationary
    /// player adds nothing at all, however fast the map refreshes.
    /// </summary>
    private void AppendTrailPoint(double worldX, double worldY)
    {
        if (_trailWorld.Count == 0) _trailWorld.Add(new List<(double, double)>());
        var current = _trailWorld[^1];

        if (current.Count > 0)
        {
            var (lx, ly) = current[^1];
            double dx = worldX - lx, dy = worldY - ly;
            double distSq = dx * dx + dy * dy;

            if (distSq < TrailMinStepWorld * TrailMinStepWorld) return;

            if (distSq > TrailBreakDistanceWorld * TrailBreakDistanceWorld)
            {
                // Start a new segment rather than joining across the jump.
                current = new List<(double, double)>();
                _trailWorld.Add(current);
            }
        }

        current.Add((worldX, worldY));

        // Cap counted across every segment, oldest dropped first, and empty
        // segments pruned so a long session can't accumulate them.
        while (TotalTrailPoints() > TrailMaxPoints && _trailWorld.Count > 0)
        {
            _trailWorld[0].RemoveAt(0);
            if (_trailWorld[0].Count == 0) _trailWorld.RemoveAt(0);
        }

        RebuildTrailPoints();
    }

    /// <summary>
    /// Whether two waypoint lists are equivalent for display purposes.
    /// Compares identity, label, sharing state and resolved pixel position
    /// — the last of these so a recalibration still forces a rebuild even
    /// though the underlying waypoints are unchanged.
    /// </summary>
    private static bool WaypointsEqual(
        System.Collections.Generic.IList<MapWaypointViewModel> a,
        System.Collections.Generic.IList<MapWaypointViewModel> b)
    {
        if (a.Count != b.Count) return false;
        for (int i = 0; i < a.Count; i++)
        {
            if (a[i].Id != b[i].Id) return false;
            if (a[i].Shared != b[i].Shared) return false;
            if (a[i].IsMine != b[i].IsMine) return false;
            if (!string.Equals(a[i].Label, b[i].Label, StringComparison.Ordinal)) return false;
            if (Math.Abs(a[i].ScreenX - b[i].ScreenX) > 0.01) return false;
            if (Math.Abs(a[i].ScreenY - b[i].ScreenY) > 0.01) return false;
        }
        return true;
    }

    private int TotalTrailPoints()
    {
        int n = 0;
        foreach (var seg in _trailWorld) n += seg.Count;
        return n;
    }

    /// <summary>
    /// Re-projects the world-space trail into map pixels. Also called after
    /// a calibration change would matter — projecting on every rebuild
    /// rather than storing pixels is what keeps the stored trail correct if
    /// MinX/MaxX/MinY/MaxY are ever revised again.
    /// </summary>
    private void RebuildTrailPoints()
    {
        // Segments of fewer than two points have no line to draw and are
        // skipped. Never null — see TrailSegments' own comment.
        var segments = new List<TrailSegmentViewModel>();
        foreach (var seg in _trailWorld)
        {
            if (seg.Count < 2) continue;
            var pts = new List<Point>(seg.Count);
            foreach (var (wx, wy) in seg)
            {
                var (sx, sy) = WorldToScreen(wx, wy);
                pts.Add(new Point(sx, sy));
            }
            segments.Add(new TrailSegmentViewModel(pts));
        }
        TrailSegments = segments;
    }

    /// <summary>
    /// Centres the view on the local player, or on the middle of the map if
    /// no position is known yet — a disabled button would leave the user
    /// wondering why, and centring the map is a reasonable thing to do
    /// regardless.
    /// </summary>
    [RelayCommand]
    private void CenterOnSelf() => CenterRequested?.Invoke();

    /// <summary>Discards the current trail without waiting for death.</summary>
    [RelayCommand]
    private void ClearTrail()
    {
        _trailWorld.Clear();
        TrailSegments = new List<TrailSegmentViewModel>();
    }

    /// <summary>
    /// Places a waypoint at a map-pixel position (where the user
    /// right-clicked), converting to raw world units first — the server
    /// stores world coordinates, never pixels.
    /// </summary>
    public async Task AddWaypointAtPixelAsync(double pixelX, double pixelY)
    {
        if (!ShowWaypoints)
        {
            WaypointStatus = "Waypoints are disabled on this server.";
            return;
        }
        if (_connection.State != ConnectionState.Authenticated) return;

        // The default label is
        // derived from the current count, so two adds issued before the
        // first round trip completes BOTH compute "Waypoint 1" — which is
        // exactly what the two identically-named rows looked like. One add
        // at a time removes that, and also stops a double-fired pointer
        // event from silently creating two markers.
        if (Interlocked.Exchange(ref _addInFlight, 1) == 1) return;

        try
        {
            var label = string.IsNullOrWhiteSpace(NewWaypointLabel)
                // Numbered off the count of the player's OWN waypoints so
                // the default name doesn't shift depending on who else is
                // in the party at the time.
                ? $"Waypoint {Waypoints.Count(w => w.IsMine) + 1}"
                : NewWaypointLabel.Trim();

            var (wx, wy) = ScreenToWorld(pixelX, pixelY);

            var resp = await _connection.AddWaypointAsync(label, wx, wy, ShareNewWaypoints).ConfigureAwait(false);
            if (!resp.Ok)
            {
                WaypointStatus = resp.Error switch
                {
                    "LIMIT"     => "Waypoint limit reached — delete one first.",
                    "BAD_LABEL" => "Label must be 1–40 characters.",
                    "DISABLED"  => "Waypoints are disabled on this server.",
                    "SHARING_DISABLED" => "This server doesn't allow sharing waypoints.",
                    _           => $"Could not add waypoint ({resp.Error}).",
                };
                return;
            }
            WaypointStatus = null;
            NewWaypointLabel = string.Empty;
            await RefreshWaypointsAsync(force: true).ConfigureAwait(false);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[Map] AddWaypointAsync failed", ex);
        }
        finally
        {
            Interlocked.Exchange(ref _addInFlight, 0);
        }
    }

    private int _addInFlight;

    /// <summary>Toggles sharing on an existing waypoint of the caller's own.</summary>
    [RelayCommand]
    private async Task ToggleWaypointSharedAsync(MapWaypointViewModel? wp)
    {
        if (wp is null || !wp.IsMine) return;
        if (_connection.State != ConnectionState.Authenticated) return;

        try
        {
            var resp = await _connection.SetWaypointSharedAsync(wp.Id, !wp.Shared).ConfigureAwait(false);
            if (!resp.Ok)
            {
                WaypointStatus = resp.Error == "SHARING_DISABLED"
                    ? "This server doesn't allow sharing waypoints."
                    : $"Could not change sharing ({resp.Error}).";
                return;
            }
            WaypointStatus = null;
            await RefreshWaypointsAsync(force: true).ConfigureAwait(false);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[Map] SetWaypointSharedAsync failed", ex);
        }
    }

    [RelayCommand]
    private async Task DeleteWaypointAsync(MapWaypointViewModel? wp)
    {
        if (wp is null || !wp.IsMine) return;
        if (_connection.State != ConnectionState.Authenticated) return;

        try
        {
            await _connection.DeleteWaypointAsync(wp.Id).ConfigureAwait(false);
            await RefreshWaypointsAsync(force: true).ConfigureAwait(false);
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[Map] DeleteWaypointAsync failed", ex);
        }
    }

    /// <summary>
    /// Re-fetches the visible waypoint set. Called on the same poll tick as
    /// positions so a party member's new marker appears without the user
    /// doing anything, and after any local add/delete so the map reflects
    /// what the server actually accepted rather than what was requested.
    /// </summary>
    /// <param name="force">
    /// True for refreshes triggered by the user's own action (add, delete,
    /// share). Those must not be dropped: with the polled refresh now on a
    /// 3-second cadence, skipping one would leave the list showing the old
    /// state for up to three seconds after a button press, which reads as
    /// the button having failed — the exact symptom this change set out to
    /// remove. Polled refreshes still skip when one is already in flight,
    /// since the in-flight result is just as current.
    /// </param>
    public async Task RefreshWaypointsAsync(CancellationToken ct = default, bool force = false)
    {
        if (!ShowWaypoints)
        {
            AppLogger.Info("[Map] Waypoint refresh skipped — the Waypoints toggle is off.");
            return;
        }
        if (_connection.State != ConnectionState.Authenticated) return;

        // Two callers race here: the poll
        // loop, and every add/delete/share which refreshes immediately
        // afterwards. Both did Clear() then Add() against the same
        // ObservableCollection, so an interleave of
        // clear-A, clear-B, add-A, add-B left every waypoint listed twice
        // — which is what the doubled ✕ buttons were.
        //
        // The gate serializes them, and the collection is only touched
        // once the whole replacement list is built, so a cancelled or
        // failed refresh can't leave it half-populated either.
        if (force)
        {
            await _waypointGate.WaitAsync(ct).ConfigureAwait(false);
        }
        else if (!await _waypointGate.WaitAsync(0, ct).ConfigureAwait(false))
        {
            return; // a refresh is already in flight; its result will be current
        }

        try
        {
            var resp = await _connection.GetWaypointsAsync(ct).ConfigureAwait(false);
            if (!resp.Ok || resp.Data?["waypoints"] is not JsonArray arr) return;

            var parsed = new List<MapWaypointViewModel>();
            // Deduplicated by
            // id. The refresh gate added earlier removed the client-side
            // race, but rows were still doubling, which means the same id
            // can arrive twice in one response. This makes the list correct
            // regardless, and the warning below says plainly whether the
            // duplication is coming from the wire or from a genuine
            // double-add (two rows, two different ids).
            var seenIds = new HashSet<ulong>();
            int dupes = 0;
            foreach (var node in arr)
            {
                if (node is not JsonObject o) continue;
                ulong id = (ulong)(o["id"]?.GetValue<double>() ?? 0);
                if (id == 0) continue;
                if (!seenIds.Add(id)) { dupes++; continue; }
                double wx = o["worldX"]?.GetValue<double>() ?? 0;
                double wy = o["worldY"]?.GetValue<double>() ?? 0;
                var (sx, sy) = WorldToScreen(wx, wy);
                parsed.Add(new MapWaypointViewModel(
                    id,
                    o["label"]?.GetValue<string>() ?? "",
                    o["ownerName"]?.GetValue<string>() ?? "",
                    o["mine"]?.GetValue<bool>() ?? false,
                    o["shared"]?.GetValue<bool>() ?? false,
                    sx, sy, _markerScale));
            }

            if (dupes > 0)
                AppLogger.Warn($"[Map] GET_WAYPOINTS returned {dupes} duplicate waypoint id(s) — filtered.");

            // Marshalled to
            // the UI thread.
            //
            // The awaits above use ConfigureAwait(false), so this ran on a
            // thread-pool thread and mutated an ObservableCollection that
            // an ItemsControl was bound to. CollectionChanged is then
            // raised off the UI thread, and Avalonia's container generator
            // is not thread-safe: it can end up with containers for items
            // that were already removed, which renders as a duplicated
            // row. That matches what the ids showed exactly — ONE item in
            // the collection, TWO rows on screen, both #1.
            //
            // I previously removed a Dispatcher call here specifically to
            // match how RefreshAsync handles Dots in this same file. That
            // was the wrong call: the existing pattern was itself unsafe,
            // it just never showed because Dots is rebuilt every poll so
            // any corrupted container is replaced within a frame. The
            // waypoint list changes rarely, so a bad row persists. Dots is
            // now marshalled too — see RefreshCoreAsync.
            // Replace the collection ONLY
            // when its content actually changed.
            //
            // Clear() + Add() destroys and recreates every item container,
            // and the poll loop was doing that several times a second. A
            // click landing during a rebuild hits a button that no longer
            // exists, so it does nothing — which is exactly the "have to
            // spam click" behaviour. Waypoints change rarely, so almost
            // every one of those rebuilds was replacing the list with an
            // identical one.
            //
            // Marker Scale is deliberately excluded from the comparison:
            // it changes on every zoom step and is updated in place by
            // SetMarkerScale, so including it would rebuild the list on
            // every scroll wheel notch for no reason.
            if (!WaypointsEqual(Waypoints, parsed))
            {
                await Dispatcher.UIThread.InvokeAsync(() =>
                {
                    Waypoints.Clear();
                    foreach (var w in parsed) Waypoints.Add(w);
                });
            }
        }
        catch (OperationCanceledException) { }
        catch (Exception ex)
        {
            AppLogger.Warn("[Map] RefreshWaypointsAsync failed", ex);
        }
        finally
        {
            _waypointGate.Release();
        }
    }

    [RelayCommand]
    private async Task ClearPartyCodeAsync()
    {
        if (_connection.State != ConnectionState.Authenticated)
        {
            StatusText = "Not connected.";
            return;
        }
        IsSavingPartyCode = true;
        try
        {
            var resp = await _connection.ClearPartyCodeAsync();
            if (resp.Ok) PartyCode = null;
            StatusText = resp.Ok ? "Party code cleared." : (resp.Error ?? "Failed to clear party code.");
            if (resp.Ok) _ = RefreshAsync();
        }
        catch (Exception ex)
        {
            StatusText = "Connection error — try again.";
            AppLogger.Warn("[Map] ClearPartyCodeAsync failed", ex);
        }
        finally { IsSavingPartyCode = false; }
    }
}

/// <summary>One drawable dot on the map — a resolved GET_LIVE_MAP_POSITIONS entry, already converted to Assets/gateway-map.webp's own pixel space via MapViewModel.WorldToScreen.</summary>
public sealed partial class MapDotViewModel : ObservableObject
{
    public string SteamId { get; }
    public string DisplayName { get; }
    public double ScreenX { get; }
    public double ScreenY { get; }

    /// <summary>
    /// Counter-scale applied to the marker so it holds a constant ON-SCREEN
    /// size at any zoom level, set to 1/zoom by the view.
    ///
    /// Everything on the map canvas lives in map-pixel space and is scaled
    /// by the canvas RenderTransform, so a marker with a fixed pixel size
    /// grows and shrinks with the map — which is why the old 600px dot was
    /// enormous. 600 map pixels is about 95,000 world units, roughly a
    /// kilometre, against a dinosaur a few metres long; a marker sized to
    /// the dino would be sub-pixel at any usable zoom, so a fixed screen
    /// size is what's actually wanted.
    ///
    /// Lives on the dot rather than the parent view model so the template
    /// can bind it straight off its own DataContext — no $parent traversal
    /// or casting in the XAML.
    /// </summary>
    [ObservableProperty] private double _scale = 1.0;

    public MapDotViewModel(string steamId, string displayName, double screenX, double screenY, double scale)
    {
        SteamId = steamId;
        DisplayName = displayName;
        ScreenX = screenX;
        ScreenY = screenY;
        _scale = scale;
    }
}


/// <summary>
/// One waypoint as drawn on the map. Mirrors MapDotViewModel's Scale
/// contract so both marker types hold a constant on-screen size — see that
/// property's comment for why the counter-scale is needed at all.
/// </summary>
public sealed partial class MapWaypointViewModel : ObservableObject
{
    public ulong Id { get; }
    public string Label { get; }
    public string OwnerName { get; }

    /// <summary>
    /// True if this is the viewer's own waypoint. Comes from the server's
    /// `mine` flag rather than a local SteamID comparison, and gates the
    /// delete button — though the server enforces ownership independently,
    /// so hiding the button is a UI courtesy, not the actual boundary.
    /// </summary>
    public bool IsMine { get; }

    /// <summary>Whether the author has shared this with their party. Only ever true for someone else's waypoint, since that's the only way it could reach you.</summary>
    public bool Shared { get; }

    public double ScreenX { get; }
    public double ScreenY { get; }

    [ObservableProperty] private double _scale = 1.0;

    /// <summary>Own waypoints render amber, a party member's render blue-grey, so the two are distinguishable at a glance without reading labels.</summary>
    /// <summary>Own private amber, own shared green, a party member's blue-grey — so sharing state is visible on the map itself, not only in the list.</summary>
    public string MarkerColor => !IsMine ? "#FF7FA6C8" : (Shared ? "#FF6FBF73" : "#FFE0A23C");

    /// <summary>Party members' markers carry the owner's name; your own don't need it.</summary>
    public string DisplayLabel => IsMine ? Label : $"{Label} ({OwnerName})";

    /// <summary>Label for the share button — states what pressing it does, not the current state.</summary>
    public string ShareButtonText => Shared ? "Unshare" : "Share";

    /// <summary>Server-assigned id, shown in the list purely to diagnose the duplicate-row problem.</summary>
    public string IdLabel => $"#{Id}";

    public MapWaypointViewModel(ulong id, string label, string ownerName, bool isMine, bool shared,
                                double screenX, double screenY, double scale)
    {
        Id = id;
        Label = label;
        OwnerName = ownerName;
        IsMine = isMine;
        Shared = shared;
        ScreenX = screenX;
        ScreenY = screenY;
        _scale = scale;
    }
}


/// <summary>
/// One unbroken run of the walked trail. Exists so the trail can be drawn
/// as several polylines rather than one — see MapViewModel._trailWorld for
/// why a single line would misrepresent a respawn or teleport.
/// </summary>
public sealed class TrailSegmentViewModel
{
    /// <summary>Never null: Polyline hands this straight to AvaloniaList, which throws on null and takes the app down during the layout pass.</summary>
    public IList<Point> Points { get; }

    public TrailSegmentViewModel(IList<Point> points) => Points = points;
}


/// <summary>
/// One live zone, already projected into map-pixel space. Sizes are in map
/// pixels rather than world units so the shapes ride the same canvas
/// transform as everything else and need no per-frame recomputation.
/// </summary>
public sealed partial class MapZoneViewModel : ObservableObject
{
    public double CenterX { get; }
    public double CenterY { get; }
    public double RadiusX { get; }
    public double RadiusY { get; }

    /// <summary>1 = sphere, 2 = box, 3 = spline (origin marker only, see mod_map_zones.cpp).</summary>
    public int Shape { get; }

    public bool IsSanctuary { get; }
    public bool IsMigrating { get; }
    public bool IsMassMigration { get; }
    public bool IsActive { get; }

    // Canvas.Left/Top take the top-left corner, and the zone is described by
    // its centre, so the offset is applied once here rather than in a
    // converter on every binding.
    public double Left => CenterX - RadiusX;
    public double Top => CenterY - RadiusY;
    public double Width => RadiusX * 2;
    public double Height => RadiusY * 2;

    /// <summary>
    /// Outline in map-pixel space for spline zones. Never null — Polygon
    /// hands this straight to AvaloniaList, which throws on null during the
    /// layout pass and takes the app down rather than just failing to draw.
    /// </summary>
    public IList<Point> Outline { get; }

    public bool HasOutline => Outline.Count >= 3;

    // The container is positioned at (Left, Top) for the ellipse and box,
    // whose geometry is relative to their own top-left. Outline points are
    // absolute map coordinates, so they need that container offset undone.
    // Cancelling it here keeps all three shapes in one template rather than
    // splitting spline zones into a separate ItemsControl with its own
    // container theme.
    /// <summary>
    /// Counter-scaled outline width, pushed in by the view model on every
    /// zoom change so the ring holds a constant on-screen width.
    ///
    /// This was an auto-property on a class with no change
    /// notification, so SetMarkerScale's loop assigned it and the bound
    /// Shapes never heard about it — zone outlines kept whatever width they
    /// had at their last refresh and only caught up on the next 15-second
    /// zone poll. Zoomed out, that left dormant zones drawn with a stroke
    /// meant for a much closer zoom.
    /// </summary>
    [ObservableProperty] private double _resolvedStrokeThickness = 1.2;

    public double OutlineOffsetX => -Left;
    public double OutlineOffsetY => -Top;

    // The three shape templates are mutually exclusive, and an outlined
    // spline zone suppresses both the ellipse and the box.
    public bool IsEllipse => !HasOutline && Shape != 2;
    public bool IsBox => !HasOutline && Shape == 2;

    // Shape choice AND the per-type visibility toggle, combined here rather
    // than nesting an IsVisible on a wrapper: a hidden type must not draw
    // any of its three possible shapes.
    public bool IsEllipseVisible => IsZoneVisible && IsEllipse;
    public bool IsBoxVisible => IsZoneVisible && IsBox;
    public bool IsOutlineVisible => IsZoneVisible && HasOutline;

    /// <summary>
    /// What the zone is, from most specific to least. A sanctuary stays a
    /// sanctuary while a migration passes through it. After that, the
    /// player's own assigned zone, a mass migration, a migration scoped to
    /// specific species, and any other running or scoped migration. A zone
    /// that takes part in migration but has nothing assigned is idle.
    /// </summary>
    public MapZoneType Type =>
        IsSanctuary                     ? MapZoneType.Sanctuary :
        IsYourMigrationZone             ? MapZoneType.YourZone :
        IsMassMigration                 ? MapZoneType.MassMigration :
        SpeciesMigrationSpecies.Count > 0 ? MapZoneType.SpeciesMigration :
        IsMigrating || MigrationSpecies.Count > 0 ? MapZoneType.Migration :
                                          MapZoneType.Other;

    public string ZoneTypeName => MapZoneStyleService.DisplayName(Type);

    /// <summary>
    /// Whether this zone is live FOR THIS PLAYER, from the server. A basic
    /// migration names the species it applies to; one that doesn't include
    /// you is reported here as false and is styled and labelled exactly
    /// like a dormant zone — a migration you can't use is not something to
    /// go looking for, so it shouldn't look like one that is.
    /// </summary>
    public bool IsLiveForMe { get; }

    /// <summary>
    /// The species a basic migration is for, by name, from the server's
    /// migrationSpecies. These are HERBIVORES — the migration spawns edible
    /// plants, so the list never names a carnivore. Empty on a mass
    /// migration and on a zone that isn't migrating.
    /// </summary>
    public IReadOnlyList<string> MigrationSpecies { get; }

    /// <summary>
    /// Species a species migration is currently scoped to, from the
    /// server's speciesMigrationSpecies.
    /// </summary>
    public IReadOnlyList<string> SpeciesMigrationSpecies { get; }

    /// <summary>
    /// bShouldUseMigration — whether this spawner takes part in the
    /// migration system at all. Configuration, not state: it stays true
    /// while the zone sits idle between migrations.
    /// </summary>
    public bool UsesMigration { get; }

    /// <summary>
    /// The manager's LastSetMassMigrationZone points here. Survives the
    /// mass-migration flag itself, so a short mass migration is still
    /// identifiable after bBecameMassMigration has cleared.
    /// </summary>
    public bool IsLastMassMigrationZone { get; }

    /// <summary>
    /// This zone is the personal migration zone the game has assigned to
    /// your dinosaur. The server matches the game's own pointer, so this is
    /// read rather than inferred.
    /// </summary>
    public bool IsYourMigrationZone { get; }

    /// <summary>
    /// Your character ID is in this zone's MigrationVisitorIDs — the game's
    /// own record that you have already been counted here.
    /// </summary>
    public bool AlreadyVisited { get; }

    /// <summary>
    /// The server's identifier for this zone, stable for the life of a
    /// server run. Exists so a pushed update can replace the zone it
    /// supersedes instead of the client re-fetching all eighty-two to
    /// discover which one moved.
    /// </summary>
    public string ZoneId { get; }

    /// <summary>
    /// The player's own species, from GET_MAP_ZONES' yourSpecies. Empty
    /// when the server has no capture for them yet, in which case the
    /// description says "dormant" without qualifying it rather than
    /// guessing.
    /// </summary>
    public string YourSpecies { get; }

    /// <summary>
    /// How many dino types a basic migration is scoped to. Basic migrations
    /// are PER DINO TYPE; a mass migration is global, which is why the two
    /// are described and coloured differently rather than lumped together.
    /// </summary>
    public int MigrationDinoTypes { get; }

    /// <summary>Raw EShapes byte, carried through so the enum's mapping can be confirmed from real data.</summary>
    public int AreaShapeRaw { get; }

    // Colours come from the player's own style service rather than being
    // hardcoded, and are resolved at construction so the map does not do
    // dictionary lookups per frame. Lightness carries state — pale when
    // dormant, saturated when live — which keeps state on the same visual
    // channel as hue instead of adding a second one.
    public string ZoneFillColor { get; private set; } = "#228B98A5";
    public string ZoneStrokeColor { get; private set; } = "#998B98A5";

    /// <summary>Set from the style service; a hidden type is simply not drawn.</summary>
    public bool IsZoneVisible { get; private set; } = true;

    public void ApplyStyle(MapZoneStyleService style)
    {
        // Fill = what the zone is (its own hue, greyed when it isn't live
        // for you). Stroke = whether it's live at all.
        ZoneFillColor = style.GetFillArgb(Type, IsLiveForMe);
        ZoneStrokeColor = style.GetStrokeArgb(Type, IsLiveForMe);

        // Type visibility follows the zone's type. The dormant filter is
        // folded in here rather than added as a second gate in the markup,
        // so all three shape templates honour it without each needing to
        // know about it.
        IsZoneVisible = style.IsVisible(Type) && (!style.HideDormant || IsLiveForMe);

        // Plain private-set properties, so assigning them notifies nobody.
        // Raising the changes here is what lets the colour editor and the
        // dormant filter update the map live without the collection reset
        // OnZoneStyleChanged used to need. IsEllipse/Box/OutlineVisible are
        // computed off IsZoneVisible, so they have to be raised too or a
        // re-shown zone stays hidden.
        OnPropertyChanged(nameof(ZoneFillColor));
        OnPropertyChanged(nameof(ZoneStrokeColor));
        OnPropertyChanged(nameof(IsZoneVisible));
        OnPropertyChanged(nameof(IsEllipseVisible));
        OnPropertyChanged(nameof(IsBoxVisible));
        OnPropertyChanged(nameof(IsOutlineVisible));
    }

    public string Description
    {
        get
        {
            // The type leads, so the tooltip answers "what is this?" before
            // "what is it doing?".
            var parts = new List<string>
            {
                Type switch
                {
                    MapZoneType.Other     => "Idle zone",
                    MapZoneType.YourZone  => "Your migration zone",
                    _                     => ZoneTypeName + " zone",
                }
            };

            if (IsSanctuary)
            {
                // A permanent map feature, so "active" or "dormant" would be
                // misleading.
                if (IsMassMigration) parts.Add("mass migration, all dinos");
            }
            else if (IsYourMigrationZone)
            {
                parts.Add("assigned to you");
            }
            else if (IsLiveForMe)
            {
                parts.Add("active");
                // A mass migration is everyone's, which is a different
                // reason to head for it than a migration that includes you.
                if (IsMassMigration) parts.Add("mass migration, all dinos");
                else if (SpeciesMigrationSpecies.Count > 0 && !string.IsNullOrWhiteSpace(YourSpecies))
                    parts.Add($"includes {YourSpecies}");
            }
            else if (IsLastMassMigrationZone)
            {
                // The manager still names this as the last mass migration
                // zone after the flag clears, which is the only way a short
                // mass migration shows up at a 15-second poll.
                parts.Add("last mass migration site");
            }
            else if (Type == MapZoneType.Other)
            {
                parts.Add("nothing assigned");
            }
            else
            {
                parts.Add(string.IsNullOrWhiteSpace(YourSpecies)
                    ? "dormant"
                    : $"dormant for {YourSpecies}");
            }

            if (AlreadyVisited) parts.Add("already counted here");

            return string.Join(" — ", parts);
        }
    }

    public MapZoneViewModel(double cx, double cy, double rx, double ry, int shape,
                            IList<Point> outline,
                            bool sanctuary,
                            bool migrating, bool massMigration, bool active,
                            int migrationDinoTypes = 0, int areaShapeRaw = 0,
                            bool liveForMe = false,
                            string yourSpecies = "", IReadOnlyList<string>? migrationSpecies = null,
                            bool usesMigration = false,
                            bool lastMassMigrationZone = false, string zoneId = "",
                            bool yourMigrationZone = false, bool alreadyVisited = false,
                            IReadOnlyList<string>? speciesMigrationSpecies = null)
    {
        MigrationDinoTypes = migrationDinoTypes;
        AreaShapeRaw = areaShapeRaw;
        CenterX = cx; CenterY = cy;
        Outline = outline;
        // A spline zone without a usable outline still gets a small fixed
        // marker, so it is visible as "a zone is here" rather than silently
        // absent or drawn at zero size.
        RadiusX = shape == 3 ? 300 : rx;
        RadiusY = shape == 3 ? 300 : ry;
        Shape = shape;
        IsSanctuary = sanctuary;
        IsLiveForMe = liveForMe;
        YourSpecies = yourSpecies ?? string.Empty;
        MigrationSpecies = migrationSpecies ?? Array.Empty<string>();
        SpeciesMigrationSpecies = speciesMigrationSpecies ?? Array.Empty<string>();
        UsesMigration = usesMigration;
        IsLastMassMigrationZone = lastMassMigrationZone;
        ZoneId = zoneId ?? string.Empty;
        IsYourMigrationZone = yourMigrationZone;
        AlreadyVisited = alreadyVisited;
        IsMigrating = migrating; IsMassMigration = massMigration; IsActive = active;
    }
}


/// <summary>
/// One zone type in the toolbar: swatch, name, and its own visibility
/// toggle. Reads and writes straight through to the style service, so the
/// toolbar, the colour editor and the map can never hold different ideas of
/// the same setting.
/// </summary>
public sealed partial class ZoneTypeToggleViewModel : ObservableObject
{
    private readonly MapZoneStyleService _style;
    public MapZoneType Type { get; }
    public string Name => MapZoneStyleService.DisplayName(Type);

    /// <summary>Full-alpha swatch — the legend shows the type's colour, not a zone's current state.</summary>
    public string SwatchColor => "#FF" + _style.GetColor(Type).TrimStart('#');

    public bool IsVisible
    {
        get => _style.IsVisible(Type);
        set
        {
            if (_style.IsVisible(Type) == value) return;
            _style.SetVisible(Type, value); // raises Changed, which calls Refresh
        }
    }

    public ZoneTypeToggleViewModel(MapZoneType type, MapZoneStyleService style)
    {
        Type = type;
        _style = style;
    }

    /// <summary>Called when the style service changes, so the editor and the toolbar stay in step.</summary>
    public void Refresh()
    {
        OnPropertyChanged(nameof(SwatchColor));
        OnPropertyChanged(nameof(IsVisible));
    }
}

/// <summary>
/// One rendered blob of the density heatmap.
///
/// Not one cell — one MERGED REGION. The server sends a sparse grid of
/// cells, and cells that touch are flood-filled into a single region here,
/// then emitted as an outline path. That is what makes the result a free
/// shape rather than a field of discs or a visible grid: the boundary is
/// wherever the busy area actually ends.
/// </summary>
public sealed partial class HeatRegionViewModel : ObservableObject
{
    /// <summary>
    /// Was a string of "x,y x,y" pairs. Polygon.Points is
    /// IList&lt;Point&gt;, and a BINDING gets no parse-time type converter —
    /// only inline XAML markup does. The failed conversion threw during the
    /// layout pass, which in Avalonia takes down the whole visual subtree
    /// rather than skipping one shape: enabling the heatmap blanked the
    /// zone toolbar, the calibration row and the entire map.
    ///
    /// Same type the zone outlines and trail segments already use, for the
    /// same reason.
    /// </summary>
    public IList<Point> Points { get; }

    /// <summary>Counter-scaled outline width — see where it's assigned.</summary>
    [ObservableProperty] private double _resolvedStrokeThickness = 3.0;

    public int    Tier { get; }
    public int    PeakPlayers { get; }
    /// <summary>
    /// A radial fade rather than a flat wash.
    ///
    /// Photoshop-style blend modes (soft light, colour burn) aren't
    /// available on Avalonia shapes — there is no per-element blend mode to
    /// set, so the layer cannot literally multiply into the map bitmap. A
    /// gradient gets most of the way there for a different reason: what
    /// makes a flat polygon read as a sticker stuck on top is its hard
    /// edge, not its opacity. Fading to transparent at the rim removes the
    /// cut-out line, and the terrain underneath stays legible through the
    /// falloff, which is what "burned in" actually looks like.
    /// </summary>
    public IBrush Fill { get; }
    public string StrokeColor { get; }
    public string Description { get; }

    public HeatRegionViewModel(IList<Point> points, int tier, int peakPlayers,
                               string fillColor, string strokeColor, string description)
    {
        // Centre at full tier alpha, rim at zero. RelativeToBoundingBox so
        // it tracks each region's own hull instead of needing pixel radii.
        // .ToImmutable() is load-bearing, not tidiness.
        //
        // RadialGradientBrush is a mutable AvaloniaObject and carries UI
        // thread affinity. This constructor runs inside BuildHeatRegions,
        // which runs on the socket thread, so the brush was being created
        // off-thread and then handed to the compositor on the UI thread —
        // Brush.OnReferencedFromCompositor calls VerifyAccess and the whole
        // process terminated on first render.
        //
        // Posting the collection update to the UI thread did not help and
        // could not: what the compositor rejects is where the OBJECT was
        // constructed, not where it was assigned. The immutable form has no
        // dispatcher affinity, so it is safe to build anywhere.
        var core = Color.Parse(fillColor);
        Fill = new RadialGradientBrush
        {
            GradientOrigin = new RelativePoint(0.5, 0.5, RelativeUnit.Relative),
            Center         = new RelativePoint(0.5, 0.5, RelativeUnit.Relative),
            RadiusX        = new RelativeScalar(0.75, RelativeUnit.Relative),
            RadiusY        = new RelativeScalar(0.75, RelativeUnit.Relative),
            GradientStops =
            {
                new GradientStop(core, 0.0),
                new GradientStop(core, 0.55),
                new GradientStop(Color.FromArgb(0, core.R, core.G, core.B), 1.0),
            },
        }.ToImmutable();
        // Never null: an AvaloniaList constructed from null throws inside
        // the layout pass, which is the same class of crash as the type
        // mismatch above.
        Points = points ?? new List<Point>();
        Tier = tier;
        PeakPlayers = peakPlayers;
        // No FillColor field any more — fillColor is consumed above by
        // Color.Parse to build the gradient. Kept as a string parameter
        // rather than an IBrush so the ramp stays a readable table of hex
        // literals at the top of the view model.
        StrokeColor = strokeColor;
        Description = description;
    }
}
