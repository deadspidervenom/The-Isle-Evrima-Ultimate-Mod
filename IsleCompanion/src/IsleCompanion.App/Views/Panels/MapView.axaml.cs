using System;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Input;
using Avalonia.Media;
using Avalonia.Media.Imaging;
using Avalonia.Platform;
using Avalonia.Threading;
using IsleCompanion.App.Services;
using IsleCompanion.App.ViewModels.Panels;
using IsleCompanion.App.Views;

namespace IsleCompanion.App.Views.Panels;

/// <summary>
/// Pan/zoom for MapView's Canvas — pure UI interaction state, deliberately
/// kept here in code-behind rather than in MapViewModel (see that class's
/// own doc comment). Drag to pan, scroll wheel to zoom, zoom centered on
/// the cursor. First-pass implementation — no
/// inertia/momentum, no min/max zoom tuned against real playtesting yet,
/// same "ship real working numbers now, calibrate after playtesting"
/// posture as MapViewModel's own coordinate bounds.
/// </summary>
public partial class MapView : UserControl
{
    // Starts zoomed out enough to see most of the 7800x7817 image in a
    // typical panel-sized viewport. Adjust once this is actually running
    // against a real window size.
    private double _zoom = 0.11;
    private double _panX;
    private double _panY;

    private bool _isDragging;
    private Point _dragStartPointerPos;
    private double _dragStartPanX;
    private double _dragStartPanY;

    private const double MinZoom = 0.03;
    private const double MaxZoom = 2.0;
    private const double ZoomStep = 1.15;

    // Was using Loaded to trigger CenterView(), but
    // in this app's panel-switching setup Loaded can fire before Viewport
    // has been through a real layout pass — Viewport.Bounds is still 0x0
    // at that point, so the old code computed _panX/_panY from a 0-sized
    // viewport (roughly -430,-430 at the default zoom) and shoved the
    // entire map off-screen, leaving only the Border's black background
    // visible. SizeChanged fires with Viewport's ACTUAL laid-out size
    // (including the first real one), and _hasCenteredOnce means this
    // only auto-centers once rather than re-fighting the user's own
    // pan/zoom on every later resize.
    private bool _hasCenteredOnce;

    public MapView()
    {
        InitializeComponent();
        if (Viewport is not null)
        {
            Viewport.SizeChanged += Viewport_SizeChanged;
            // Belt-and-suspenders: if
            // SizeChanged genuinely never fires in this app's panel-hosting
            // setup (unlikely, but this whole saga has been three "should
            // definitely work" theories in a row), fall back to centering
            // on Loaded using whatever real Bounds exist by then. Guarded
            // by the same "only if we haven't already centered, and only
            // with a genuinely nonzero size" checks as the SizeChanged
            // path, so this can't reintroduce the original 0x0-Bounds bug
            // — it's strictly an additional chance to center correctly,
            // never a chance to center incorrectly.
            Loaded += (_, _) =>
            {
                if (_hasCenteredOnce) return;
                var size = Viewport.Bounds.Size;
                if (size.Width <= 0 || size.Height <= 0) return;
                _hasCenteredOnce = true;
                CenterView(size);
            };
        }

        // The view model raises these rather than reaching into the visual
        // tree itself: centring needs the live viewport size and current
        // zoom, and the death-time capture needs to render a control to a
        // bitmap — both are view concerns.
        DataContextChanged += (_, _) =>
        {
            if (_boundVm is not null)
            {
                _boundVm.CenterRequested -= OnCenterRequested;
                _boundVm.CaptureTrailRequested -= OnCaptureTrailRequested;
                _boundVm.ZoneColorEditorRequested -= OnZoneColorEditorRequested;
            }
            _boundVm = DataContext as MapViewModel;
            if (_boundVm is not null)
            {
                _boundVm.CenterRequested += OnCenterRequested;
                _boundVm.CaptureTrailRequested += OnCaptureTrailRequested;
                _boundVm.ZoneColorEditorRequested += OnZoneColorEditorRequested;
            }
        };

        // Smooth-follow ticker. Follow re-centres continuously rather than
        // snapping once per poll: at a 250ms refresh, jumping the viewport
        // four times a second is disorienting and makes the map hard to
        // read while moving. Running on its own ~60fps timer also
        // decouples the visual smoothness from the network cadence, so
        // follow stays fluid even if a poll is slow or dropped.
        _followTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(16) };
        _followTimer.Tick += FollowTick;
        _followTimer.Start();
        Unloaded += (_, _) => _followTimer?.Stop();

        LoadMapImage();
    }

    private DispatcherTimer? _followTimer;

    /// <summary>
    /// Fraction of the remaining distance closed per tick. An exponential
    /// ease rather than a fixed speed: it converges quickly when the
    /// marker is far off-centre and settles gently, with no need to track
    /// animation duration or a start position that a mid-flight position
    /// update would invalidate anyway.
    /// </summary>
    private const double FollowEase = 0.18;

    /// <summary>Below this many pixels the pan is snapped, so it can't creep forever at sub-pixel steps.</summary>
    private const double FollowSnapPx = 0.5;

    private void FollowTick(object? sender, EventArgs e)
    {
        if (_boundVm is null || !_boundVm.FollowSelf) return;
        if (_isDragging) return; // never fight the user's own pan
        if (Viewport is null) return;

        var self = _boundVm.SelfPixel;
        if (self is null) return;

        var size = Viewport.Bounds.Size;
        if (size.Width <= 0 || size.Height <= 0) return;

        double targetPanX = size.Width / 2.0 - self.Value.X * _zoom;
        double targetPanY = size.Height / 2.0 - self.Value.Y * _zoom;

        double dx = targetPanX - _panX;
        double dy = targetPanY - _panY;
        if (Math.Abs(dx) < FollowSnapPx && Math.Abs(dy) < FollowSnapPx)
        {
            if (dx == 0 && dy == 0) return; // already there — don't churn the transform
            _panX = targetPanX;
            _panY = targetPanY;
        }
        else
        {
            _panX += dx * FollowEase;
            _panY += dy * FollowEase;
        }
        ApplyTransform();
    }

    /// <summary>
    /// Tracked so the handlers can be detached when the DataContext is
    /// replaced. Without this the panel leaks a subscription per rebind,
    /// and an old view model keeps driving this view's centring.
    /// </summary>
    private MapViewModel? _boundVm;

    // Native pixel dimensions of Assets/gateway-map.webp. Kept as
    // constants rather than read back off the decoded Bitmap so
    // CenterView's math doesn't depend on the image having finished
    // loading, and so they stay in lockstep with the identical literals
    // on the Canvas element in MapView.axaml.
    private const double MapPixelWidth = 7800;
    private const double MapPixelHeight = 7817;

    // Back to the original single full-size WebP, replacing both the
    // JPEG conversion and the 16-tile mosaic. Both of those were
    // introduced to chase the black-screen bug, and neither was ever the
    // cause — that was MapCanvas being arranged off-screen by Stretch
    // alignment (see the Canvas element's comment in MapView.axaml). With
    // the real cause fixed, the two workarounds are pure cost:
    //   - The "WebP doesn't decode" conclusion was a false read. Nothing
    //     rendered at the time no matter what the source format was, so
    //     WebP was never actually ruled out. Avalonia decodes through
    //     Skia, which has libwebp built in.
    //   - Tiling bought nothing either: 7817px is under the 8192 texture
    //     cap on essentially any GPU this app runs on, and D3D11 feature
    //     level 11_0 guarantees 16384.
    // The WebP is also half the JPEG's size on disk (6.4MB vs 12.8MB) at
    // the same 7800x7817 and without JPEG's generational recompression,
    // so this is the better source in its own right, independent of the
    // bug history. Decoded footprint is ~244MB of RGBA either way — that
    // is a property of the pixel count, not the container, and was
    // identical across all three approaches.
    // ── Zoom-dependent detail levels ─────────────────────────────────────
    // The cause is that
    // the further out you zoom, the MORE source pixels Skia has to touch
    // per frame: drawing the full 7800x7817 image scaled to fit an ~870px
    // viewport means resampling ~61 megapixels down to under a megapixel,
    // every frame, with no mip chain to help. Panning re-runs that on
    // every pointer-move event, which is why dragging specifically is
    // where it shows up. Zoomed IN feels fine because the visible crop is
    // small, so most of those 61 megapixels are clipped away before they
    // cost anything.
    //
    // Fix is a two-level mip chain, chosen because there is no detail to
    // gain from the full-resolution image below the point where one
    // source pixel maps to one screen pixel. The overview is decoded to
    // OverviewWidth and used whenever zoom is under OverviewZoomThreshold
    // (= OverviewWidth / MapPixelWidth, so the swap happens exactly at
    // 1:1 and never discards visible detail). Above it, the full image.
    //
    // The full-resolution decode is also now LAZY: it costs ~244MB of RGBA
    // and the map opens zoomed out, so an admin who never zooms in never
    // pays for it. The overview is ~17MB.
    private const int OverviewWidth = 2048;
    private static readonly double OverviewZoomThreshold = OverviewWidth / MapPixelWidth;

    private Image? _mapImage;

    // This app's
    // panel-hosting ContentControl recreates MapView (and runs its whole
    // constructor, including LoadMapImage below) every time SelectedPanel
    // switches back to the map — MapViewModel staying alive and polling
    // continuously in the background never changed that; only the DATA
    // was already warm, not the VIEW. These were per-instance fields, so
    // every single navigation re-decoded the 2048px overview from scratch
    // — real, synchronous, UI-thread decode work — and, worse, the full
    // 7800x7817 (~244MB RGBA) resolution too if the admin had ever zoomed
    // in on a previous visit. STATIC makes both a one-time cost for the
    // app's whole lifetime: a Bitmap isn't tied to the Image control it
    // was first assigned to, so every later MapView instance just reuses
    // whatever's already decoded instead of decoding it again.
    private static Bitmap? s_overviewBitmap;
    private static Bitmap? s_fullBitmap;
    private static bool s_fullDecodeFailed;
    private bool _usingFullBitmap;

    private void LoadMapImage()
    {
        if (MapCanvas is null) return;

        const string uriString = "avares://IsleCompanion/Assets/gateway-map.webp";

        try
        {
            if (s_overviewBitmap is null)
            {
                var uri = new Uri(uriString);
                if (!AssetLoader.Exists(uri))
                {
                    ShowMapLoadError($"Map asset not found at {uriString} — check Assets\\gateway-map.webp is present and the project was rebuilt (not just re-run) after adding it.");
                    AppLogger.Warn($"[Map] Asset missing: {uriString}");
                    return;
                }

                // DecodeToWidth downsamples during decode, so the full-size
                // surface is never allocated for the overview level.
                using var stream = AssetLoader.Open(uri);
                s_overviewBitmap = Bitmap.DecodeToWidth(stream, OverviewWidth);
            }

            var bitmap = s_overviewBitmap;

            var image = new Image
            {
                Source = bitmap,
                Width = MapPixelWidth,
                Height = MapPixelHeight,
            };
            // Downscaling a big bitmap is exactly where interpolation cost
            // lands, and at these ratios the cheap filter is visually
            // indistinguishable.
            RenderOptions.SetBitmapInterpolationMode(image, BitmapInterpolationMode.LowQuality);
            _mapImage = image;
            Canvas.SetLeft(image, 0);
            Canvas.SetTop(image, 0);
            // Insert (not Add) so the map stays behind the dots and the
            // error text already declared in XAML.
            MapCanvas.Children.Insert(0, image);

            AppLogger.Info($"[Map] Loaded {uriString} overview at {bitmap.PixelSize.Width}x{bitmap.PixelSize.Height}; full resolution decodes on demand above zoom {OverviewZoomThreshold:0.###}. MapCanvas.Children.Count={MapCanvas.Children.Count}");


            // Aspect check rather than an exact-size check now that the
            // overview is deliberately downscaled. Dots are positioned in
            // the 7800x7817 space and the Image is stretched to it, so
            // only a MISMATCHED ASPECT would misalign them — a smaller but
            // proportional decode is fine by construction.
            double expectedAspect = MapPixelWidth / MapPixelHeight;
            double actualAspect = (double)bitmap.PixelSize.Width / bitmap.PixelSize.Height;
            if (Math.Abs(expectedAspect - actualAspect) > 0.01)
            {
                AppLogger.Warn($"[Map] Decoded aspect {actualAspect:0.####} != expected {expectedAspect:0.####} ({bitmap.PixelSize.Width}x{bitmap.PixelSize.Height}) — dot positions will be misaligned until the constants or the asset are brought back in sync.");
            }
        }
        catch (Exception ex)
        {
            ShowMapLoadError($"Failed to decode {uriString}: {ex.GetType().Name}: {ex.Message}");
            AppLogger.Warn("[Map] Failed to load map image", ex);
        }
    }

    private void ShowMapLoadError(string message)
    {
        if (MapLoadErrorText is null) return;
        MapLoadErrorText.Text = message;
        MapLoadErrorText.IsVisible = true;
    }

    private void Viewport_SizeChanged(object? sender, SizeChangedEventArgs e)
    {
        if (_hasCenteredOnce) return;
        if (e.NewSize.Width <= 0 || e.NewSize.Height <= 0) return; // still not really laid out yet
        _hasCenteredOnce = true;
        CenterView(e.NewSize);
    }

    // CenterView used to re-read
    // Viewport.Bounds.Width/Height instead of taking the size the
    // triggering SizeChanged event actually reported. Bounds is not
    // guaranteed to already reflect the just-changed size at the exact
    // moment the event fires — it can lag a layout pass behind — so this
    // could still compute _panX/_panY from a stale (possibly still 0x0)
    // size even after switching away from Loaded. e.NewSize is the one
    // value guaranteed correct at this exact point, so it's passed in
    // directly instead of re-derived.
    private void CenterView(Size viewportSize)
    {
        if (MapCanvas is null) return;
        // Centers the (still-zoomed-out) map in whatever viewport size we
        // actually got, rather than opening on the image's top-left
        // corner. Uses the MapPixelWidth/Height constants rather than
        // reading MapCanvas.Width/Height back off the control, so this
        // can't be affected by the control's own layout state.
        _panX = (viewportSize.Width - MapPixelWidth * _zoom) / 2.0;
        _panY = (viewportSize.Height - MapPixelHeight * _zoom) / 2.0;
        ApplyTransform();
    }

    private void ApplyTransform()
    {
        if (MapCanvas is null) return;
        // Defensive backstop: if _zoom/_panX/_panY ever end
        // up non-finite for any reason, skip installing a transform at
        // all rather than silently blacking out the whole canvas the way
        // a NaN/Infinity RenderTransform does. Logged so a future report
        // of "still black" comes with an immediate, unambiguous answer
        // instead of another round of guessing.
        if (!double.IsFinite(_zoom) || !double.IsFinite(_panX) || !double.IsFinite(_panY))
        {
            AppLogger.Warn($"[Map] ApplyTransform got non-finite value(s) — zoom={_zoom} panX={_panX} panY={_panY}. Skipping transform application.");
            return;
        }
        // [Removed, twice] An Info line here logged zoom, pan and
        // MapCanvas.Bounds on every transform. It earned its keep once — it
        // proved layout was placing the canvas off-screen at roughly
        // (-3460, -3480) — but ApplyTransform runs on every pan and zoom
        // frame, so once that was fixed it was 91% of the client log.
        //
        // It came back because a later change re-copied this file from the
        // pre-fix version instead of editing the fixed one. If this file
        // ever needs wholesale replacing again, check for this line first.
        //
        // The non-finite guard above still logs; that one is rare and worth
        // keeping.
        UpdateDetailLevel();

        // Markers live in map-pixel space and are scaled by the canvas
        // transform along with everything else, so they need the inverse
        // applied to hold a constant on-screen size.
        if (DataContext is MapViewModel vmScale && _zoom > 0)
            vmScale.SetMarkerScale(1.0 / _zoom);
        MapCanvas.RenderTransformOrigin = new RelativePoint(0, 0, RelativeUnit.Absolute);
        MapCanvas.RenderTransform = new TransformGroup
        {
            Children =
            {
                new ScaleTransform(_zoom, _zoom),
                new TranslateTransform(_panX, _panY),
            }
        };
    }

    // Swaps between the overview and full-resolution bitmaps as zoom
    // crosses the 1:1 threshold. Called from ApplyTransform, so it runs on
    // every pan as well — hence the _usingFullBitmap guard, which makes the
    // common case (no level change) a single bool comparison rather than
    // repeated Source assignments that would each invalidate the visual.
    private void UpdateDetailLevel()
    {
        if (_mapImage is null || s_overviewBitmap is null) return;

        bool wantFull = _zoom >= OverviewZoomThreshold;
        if (wantFull == _usingFullBitmap) return;

        if (wantFull)
        {
            if (s_fullBitmap is null && !s_fullDecodeFailed)
            {
                try
                {
                    var uri = new Uri("avares://IsleCompanion/Assets/gateway-map.webp");
                    using var stream = AssetLoader.Open(uri);
                    s_fullBitmap = new Bitmap(stream);
                    AppLogger.Info($"[Map] Decoded full-resolution map on demand ({s_fullBitmap.PixelSize.Width}x{s_fullBitmap.PixelSize.Height}).");
                }
                catch (Exception ex)
                {
                    // Stay on the overview rather than failing the panel —
                    // a soft-looking map beats a broken one, and the only
                    // realistic cause is memory pressure from the ~244MB
                    // decode. Latched (now for the app's whole lifetime,
                    // not just this MapView instance — see the static
                    // fields' own comment) so this isn't retried on every
                    // pan, or on every future navigation to this panel.
                    s_fullDecodeFailed = true;
                    AppLogger.Warn("[Map] Full-resolution decode failed — staying on the overview bitmap.", ex);
                    return;
                }
            }
            if (s_fullBitmap is null) return;
            _mapImage.Source = s_fullBitmap;
            RenderOptions.SetBitmapInterpolationMode(_mapImage, BitmapInterpolationMode.HighQuality);
            _usingFullBitmap = true;
        }
        else
        {
            _mapImage.Source = s_overviewBitmap;
            RenderOptions.SetBitmapInterpolationMode(_mapImage, BitmapInterpolationMode.LowQuality);
            _usingFullBitmap = false;
        }
    }

    /// <summary>
    /// Centres the viewport on the local player's marker, or on the middle
    /// of the map when no position is known — see MapViewModel.CenterOnSelf
    /// for why that fallback beats disabling the button.
    /// </summary>
    private void OnCenterRequested()
    {
        if (Viewport is null || _boundVm is null) return;
        var size = Viewport.Bounds.Size;
        if (size.Width <= 0 || size.Height <= 0) return;

        var target = _boundVm.SelfPixel ?? new Point(MapPixelWidth / 2.0, MapPixelHeight / 2.0);

        // Same relationship ApplyTransform uses: a map pixel lands at
        // (pixel * zoom + pan), so putting `target` at the viewport centre
        // means pan = centre - target * zoom.
        _panX = size.Width / 2.0 - target.X * _zoom;
        _panY = size.Height / 2.0 - target.Y * _zoom;
        ApplyTransform();
    }

    /// <summary>
    /// Renders the map viewport to a PNG at the moment the trail is about
    /// to be discarded. Rendered at the viewport's own size and current
    /// zoom, i.e. exactly what the player is looking at — capturing the
    /// whole 7800x7817 canvas instead would be a ~244MB surface and would
    /// show the trail as a few hair-thin pixels.
    /// </summary>
    private void OnCaptureTrailRequested()
    {
        if (Viewport is null) return;

        try
        {
            var size = Viewport.Bounds.Size;
            if (size.Width <= 0 || size.Height <= 0) return;

            var dir = System.IO.Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.MyPictures),
                "IsleCompanion", "Trails");
            System.IO.Directory.CreateDirectory(dir);

            var path = System.IO.Path.Combine(dir,
                $"trail_{DateTime.Now:yyyy-MM-dd_HH-mm-ss}.png");

            var pixelSize = new PixelSize((int)size.Width, (int)size.Height);
            using (var rtb = new RenderTargetBitmap(pixelSize, new Vector(96, 96)))
            {
                rtb.Render(Viewport);
                rtb.Save(path);
            }

            AppLogger.Info($"[Map] Saved trail capture to {path}");
            if (_boundVm is not null)
                _boundVm.WaypointStatus = $"Trail saved to {path}";
        }
        catch (Exception ex)
        {
            // Never let a failed screenshot take the panel down — the trail
            // is being discarded either way, and a lost capture is a much
            // smaller problem than a crash at the moment the player died.
            AppLogger.Warn("[Map] Trail capture failed", ex);
        }
    }

    private ZoneColorWindow? _zoneColorWindow;

    /// <summary>
    /// Opens the zone colour editor, non-modal and owned by this window so
    /// the map stays visible and live underneath — watching the change is
    /// the reason it exists. Re-activates the existing one rather than
    /// stacking duplicates.
    /// </summary>
    private void OnZoneColorEditorRequested()
    {
        if (_boundVm is null) return;

        if (_zoneColorWindow is not null)
        {
            _zoneColorWindow.Activate();
            return;
        }

        var owner = TopLevel.GetTopLevel(this) as Window;
        _zoneColorWindow = new ZoneColorWindow(_boundVm.ZoneStyle);
        _zoneColorWindow.Closed += (_, _) => _zoneColorWindow = null;

        if (owner is not null) _zoneColorWindow.Show(owner);
        else _zoneColorWindow.Show();
    }

    private void Viewport_PointerWheelChanged(object? sender, PointerWheelEventArgs e)
    {
        if (Viewport is null) return;
        var cursor = e.GetPosition(Viewport);

        double oldZoom = _zoom;
        double factor = e.Delta.Y > 0 ? ZoomStep : 1.0 / ZoomStep;
        double newZoom = Math.Clamp(oldZoom * factor, MinZoom, MaxZoom);
        if (newZoom == oldZoom) return;

        // Keep the point under the cursor fixed on screen while zooming —
        // standard "zoom toward cursor" math: the world point under the
        // cursor before and after the zoom must map to the same screen
        // point.
        double worldX = (cursor.X - _panX) / oldZoom;
        double worldY = (cursor.Y - _panY) / oldZoom;
        _panX = cursor.X - worldX * newZoom;
        _panY = cursor.Y - worldY * newZoom;
        _zoom = newZoom;

        ApplyTransform();
        e.Handled = true;
    }

    private void Viewport_PointerPressed(object? sender, PointerPressedEventArgs e)
    {
        if (!e.GetCurrentPoint(Viewport).Properties.IsLeftButtonPressed) return;
        _isDragging = true;
        _dragStartPointerPos = e.GetPosition(Viewport);
        _dragStartPanX = _panX;
        _dragStartPanY = _panY;
        e.Pointer.Capture(Viewport);
    }

    private void Viewport_PointerMoved(object? sender, PointerEventArgs e)
    {
        if (Viewport is null) return;
        var pos = e.GetPosition(Viewport);

        UpdateCursorWorldReadout(pos);

        if (!_isDragging) return;
        _panX = _dragStartPanX + (pos.X - _dragStartPointerPos.X);
        _panY = _dragStartPanY + (pos.Y - _dragStartPointerPos.Y);
        ApplyTransform();
    }

    // Calibration aid — see MapViewModel.ScreenToWorld. Undoes the pan/zoom
    // to get the map's own pixel coordinate under the pointer, then maps
    // that back to raw world units. Shows the pixel coordinate too, since
    // that's what's needed if the bounds turn out to be right but the
    // image crop is off.
    private void UpdateCursorWorldReadout(Point viewportPos)
    {
        if (DataContext is not MapViewModel vm) return;
        if (!double.IsFinite(_zoom) || _zoom <= 0) return;

        double pixelX = (viewportPos.X - _panX) / _zoom;
        double pixelY = (viewportPos.Y - _panY) / _zoom;

        if (pixelX < 0 || pixelY < 0 || pixelX > MapPixelWidth || pixelY > MapPixelHeight)
        {
            vm.CursorWorldText = null; // pointer is off the map itself
            return;
        }

        var (wx, wy) = vm.ScreenToWorld(pixelX, pixelY);
        vm.CursorWorldText = $"cursor  world X {wx:N0}  Y {wy:N0}   |   image px {pixelX:F0}, {pixelY:F0}   |   zoom {_zoom:0.###}";
    }

    private void Viewport_PointerExited(object? sender, PointerEventArgs e)
    {
        if (DataContext is MapViewModel vm) vm.CursorWorldText = null;
    }

    private void Viewport_PointerReleased(object? sender, PointerReleasedEventArgs e)
    {
        // Right-click places a waypoint. Handled on RELEASE rather than
        // press so it can't fire mid-gesture, and checked against
        // InitialPressMouseButton so a left-drag that happens to end while
        // the right button is down doesn't drop a marker.
        //
        // Panning is left-button only (see Viewport_PointerPressed), so
        // right-click has no competing meaning here and needs no drag-
        // distance threshold.
        // Calibration capture: a left-click that wasn't a drag, while
        // calibration mode is on. Panning is left-drag, so the drag-distance
        // test is what separates "I clicked here" from "I dragged the map" —
        // without it every pan would end by recording a bogus point.
        if (e.InitialPressMouseButton == MouseButton.Left && Viewport is not null &&
            DataContext is MapViewModel vmCal && vmCal.CalibrationMode)
        {
            var pos = e.GetPosition(Viewport);
            double moved = Math.Abs(pos.X - _dragStartPointerPos.X) + Math.Abs(pos.Y - _dragStartPointerPos.Y);
            if (moved < 4 && double.IsFinite(_zoom) && _zoom > 0)
            {
                double pixelX = (pos.X - _panX) / _zoom;
                double pixelY = (pos.Y - _panY) / _zoom;
                if (pixelX >= 0 && pixelY >= 0 && pixelX <= MapPixelWidth && pixelY <= MapPixelHeight)
                    vmCal.CaptureCalibrationPoint(pixelX, pixelY, _zoom, _usingFullBitmap);
            }
        }

        if (e.InitialPressMouseButton == MouseButton.Right && Viewport is not null)
        {
            var pos = e.GetPosition(Viewport);
            if (double.IsFinite(_zoom) && _zoom > 0 && DataContext is MapViewModel vmWp)
            {
                double pixelX = (pos.X - _panX) / _zoom;
                double pixelY = (pos.Y - _panY) / _zoom;

                // Silently ignored off the map itself: a waypoint out there
                // would resolve to a world coordinate outside the island and
                // render off-image for everyone in the party.
                if (pixelX >= 0 && pixelY >= 0 && pixelX <= MapPixelWidth && pixelY <= MapPixelHeight)
                {
                    // In custom-zone edit mode a right-click edits zones instead.
                    // Ctrl moves the selected zone, plain adds a new one.
                    if (vmWp.EditCustomZones)
                    {
                        if (e.KeyModifiers.HasFlag(KeyModifiers.Control)) vmWp.MoveSelectedCustomZoneToPixel(pixelX, pixelY);
                        else vmWp.AddCustomZoneAtPixel(pixelX, pixelY);
                    }
                    else
                    {
                        _ = vmWp.AddWaypointAtPixelAsync(pixelX, pixelY);
                    }
                }
            }
        }

        if (!_isDragging) return;
        _isDragging = false;
        e.Pointer.Capture(null);
    }
}
