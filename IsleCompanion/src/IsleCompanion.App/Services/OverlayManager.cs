using System;
using System.Collections.Generic;
using System.Text.Json.Nodes;
using System.Threading.Tasks;
using Avalonia.Threading;
using IsleCompanion.App.Models;
using IsleCompanion.App.Utils;
using IsleCompanion.App.ViewModels.Overlays;
using IsleCompanion.App.ViewModels.Panels;
using IsleCompanion.App.Views.Overlays;

namespace IsleCompanion.App.Services;

/// <summary>
/// [Overlays] Owns the three in-game overlay windows (mini-map, Prime tracker, mutation tracker): creates and closes
/// them as the user switches them on and off, applies and saves their layout, runs the move/resize mode, and feeds the
/// two trackers from the live dino.
///
/// "Client safe": everything an overlay draws arrives over the SAME companion connection every other panel uses
/// (GET_MY_LIVE_DINO, and the Map panel's own live positions). This is a separate window in this app's own process -
/// nothing is injected into the game, no game memory is read, nothing is hooked. Nothing new is needed server-side.
///
/// Overlays only exist while connected to the server (they have nothing to show otherwise). All members are for the UI thread.
/// </summary>
public sealed class OverlayManager : IDisposable
{
    private static readonly TimeSpan LivePollInterval = TimeSpan.FromSeconds(5);
    private static readonly TimeSpan SaveDelay = TimeSpan.FromMilliseconds(500);
    private const double WheelStep = 0.05;

    private readonly ConnectionService _connection;
    private readonly MapViewModel _map;
    private readonly Dictionary<string, OverlayWindowBase> _windows = new();
    private readonly MiniMapOverlayViewModel _miniMapVm;
    private readonly PrimeTrackerOverlayViewModel _primeVm = new();
    private readonly MutationTrackerOverlayViewModel _mutationVm = new();
    private readonly DispatcherTimer _pollTimer;
    private readonly DispatcherTimer _saveTimer;
    private bool _polling;
    private bool _disposed;

    public OverlayLayoutStore Store { get; }

    /// <summary>Move / resize mode: overlays take mouse input, show a frame, and can be dragged and resized with the wheel.</summary>
    public bool InteractiveMode { get; private set; }

    /// <summary>Raised (UI thread) when a layout changed by something other than the panel itself (a drag, the wheel, a reset).</summary>
    public event Action? Changed;

    public OverlayManager(ConnectionService connection, MapViewModel map, OverlayLayoutStore store)
    {
        _connection = connection;
        _map = map;
        Store = store;
        _miniMapVm = new MiniMapOverlayViewModel(map);

        _pollTimer = new DispatcherTimer { Interval = LivePollInterval };
        _pollTimer.Tick += async (_, _) => await PollLiveDinoAsync();

        _saveTimer = new DispatcherTimer { Interval = SaveDelay };
        _saveTimer.Tick += (_, _) => { _saveTimer.Stop(); Store.Save(); };

        _connection.StateChanged += _ => Dispatcher.UIThread.Post(Refresh);
        Refresh();
    }

    public OverlayLayout Layout(string id) => Store.Get(id);

    public bool IsShown(string id) => _windows.ContainsKey(id);

    // ── user actions ─────────────────────────────────────────────────────────────────────────────

    public void SetEnabled(string id, bool enabled)
    {
        Store.Get(id).Enabled = enabled;
        QueueSave();
        Refresh();
    }

    public void SetScale(string id, double scale)
    {
        var l = Store.Get(id);
        l.Scale = scale;
        l.Normalized();
        if (_windows.TryGetValue(id, out var w)) w.ApplyLayout(l);
        QueueSave();
    }

    public void SetOpacity(string id, double opacity)
    {
        var l = Store.Get(id);
        l.Opacity = opacity;
        l.Normalized();
        if (_windows.TryGetValue(id, out var w)) w.ApplyLayout(l);
        QueueSave();
    }

    public void SetZoom(string id, double zoom)
    {
        var l = Store.Get(id);
        l.Zoom = zoom;
        l.Normalized();
        if (id == OverlayIds.MiniMap) _miniMapVm.Zoom = l.Zoom;
        QueueSave();
    }

    public void ResetPosition(string id)
    {
        var l = Store.Get(id);
        l.HasPosition = false;
        if (_windows.TryGetValue(id, out var w)) w.PlaceDefault();
        QueueSave();
        Changed?.Invoke();
    }

    public void SetInteractive(bool on)
    {
        InteractiveMode = on;
        foreach (var w in _windows.Values) w.SetInteractive(on);
    }

    // ── window lifecycle ─────────────────────────────────────────────────────────────────────────

    /// <summary>Brings the open windows in line with the saved settings and the connection (shown only while connected and switched on).</summary>
    public void Refresh()
    {
        if (_disposed) return;
        // Authenticated, not just Connected: "Connected" is only "TCP up, not yet AUTH'd" - once logged in the state is
        // Authenticated, so testing for Connected would never be true while the player is actually online.
        bool connected = _connection.State == ConnectionState.Authenticated;

        foreach (var id in OverlayIds.All)
        {
            bool want = connected && Store.Get(id).Enabled;
            bool have = _windows.ContainsKey(id);
            if (want && !have) Open(id);
            else if (!want && have) Close(id);
        }

        // The Map panel polls positions slowly while it isn't on screen; a mini-map needs them at the normal pace.
        _map.KeepPollingFast = _windows.ContainsKey(OverlayIds.MiniMap);

        bool needLive = _windows.ContainsKey(OverlayIds.Prime) || _windows.ContainsKey(OverlayIds.Mutations);
        if (needLive && !_pollTimer.IsEnabled) { _pollTimer.Start(); _ = PollLiveDinoAsync(); }
        else if (!needLive && _pollTimer.IsEnabled) _pollTimer.Stop();
    }

    private void Open(string id)
    {
        try
        {
            OverlayWindowBase window = id switch
            {
                OverlayIds.MiniMap => new MiniMapOverlayWindow(_miniMapVm),
                OverlayIds.Prime => new PrimeTrackerOverlayWindow(_primeVm),
                OverlayIds.Mutations => new MutationTrackerOverlayWindow(_mutationVm),
                _ => throw new ArgumentOutOfRangeException(nameof(id)),
            };

            var layout = Store.Get(id);
            if (id == OverlayIds.MiniMap) _miniMapVm.Zoom = layout.Zoom;
            window.ApplyLayout(layout);
            window.SetInteractive(InteractiveMode);
            window.UserMoved += (x, y) => OnUserMoved(id, x, y);
            window.WheelScaled += delta => OnWheel(id, delta);
            _windows[id] = window;
            window.Show();
            AppLogger.Info($"[Overlays] Opened the {id} overlay at {window.Position.X},{window.Position.Y} (scale {layout.Scale:0.##}, opacity {layout.Opacity:0.##}).");
        }
        catch (Exception ex)
        {
            AppLogger.Warn($"[Overlays] Couldn't open the {id} overlay", ex);
            _windows.Remove(id);
        }
    }

    private void Close(string id)
    {
        if (!_windows.Remove(id, out var w)) return;
        AppLogger.Info($"[Overlays] Closed the {id} overlay.");
        try { w.Close(); } catch (Exception ex) { AppLogger.Warn($"[Overlays] Couldn't close the {id} overlay", ex); }
    }

    private void OnUserMoved(string id, int x, int y)
    {
        var l = Store.Get(id);
        l.HasPosition = true;
        l.X = x;
        l.Y = y;
        l.Normalized();
        QueueSave();
    }

    private void OnWheel(string id, double delta)
    {
        if (delta == 0) return;
        SetScale(id, Store.Get(id).Scale + Math.Sign(delta) * WheelStep);
        Changed?.Invoke();                               // the panel's slider follows
    }

    // ── live dino ────────────────────────────────────────────────────────────────────────────────

    private async Task PollLiveDinoAsync()
    {
        if (_polling || _disposed || _connection.State != ConnectionState.Authenticated) return;
        _polling = true;
        try
        {
            var resp = await _connection.GetMyLiveDinoDetailAsync();
            // NO_ACTIVE_DINO (not spawned in) is the normal case, not an error: the trackers just show "No active dino".
            JsonObject? snapshot = resp.Ok ? resp.Data?["snapshot"] as JsonObject : null;
            _primeVm.Update(OverlayData.BuildPrime(snapshot));
            _mutationVm.Update(OverlayData.BuildMutations(snapshot));
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[Overlays] Live dino poll failed", ex);
            _primeVm.Update(PrimeProgress.None);
            _mutationVm.Update(MutationProgress.None);
        }
        finally { _polling = false; }
    }

    // ── saving ───────────────────────────────────────────────────────────────────────────────────

    private void QueueSave()
    {
        _saveTimer.Stop();
        _saveTimer.Start();                              // debounced: a drag or slider produces dozens of changes
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        _pollTimer.Stop();
        _saveTimer.Stop();
        foreach (var id in new List<string>(_windows.Keys)) Close(id);
        _map.KeepPollingFast = false;
        _miniMapVm.Dispose();
        Store.Save();
    }
}
