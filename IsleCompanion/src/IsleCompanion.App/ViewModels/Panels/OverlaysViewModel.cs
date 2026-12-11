using System.Collections.Generic;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>One overlay's row in the Overlays panel: on/off, opacity, size (and zoom for the mini-map), reset position.</summary>
public sealed partial class OverlaySettingRowViewModel : ObservableObject
{
    private readonly OverlayManager _manager;
    private bool _syncing;

    public string Id { get; }
    public string Name { get; }
    public string Description { get; }
    public bool IsMiniMap => Id == OverlayIds.MiniMap;

    [ObservableProperty] private bool _enabled;
    [ObservableProperty] private double _opacityPercent;
    [ObservableProperty] private double _sizePercent;
    [ObservableProperty] private double _zoomPercent;

    public double MinOpacityPercent => OverlayLayout.MinOpacity * 100;
    public double MaxOpacityPercent => OverlayLayout.MaxOpacity * 100;
    public double MinSizePercent => OverlayLayout.MinScale * 100;
    public double MaxSizePercent => OverlayLayout.MaxScale * 100;
    public double MinZoomPercent => OverlayLayout.MinZoom * 100;
    public double MaxZoomPercent => OverlayLayout.MaxZoom * 100;

    public OverlaySettingRowViewModel(OverlayManager manager, string id, string name, string description)
    {
        _manager = manager;
        Id = id;
        Name = name;
        Description = description;
        SyncFromManager();
    }

    /// <summary>Pulls the saved values in (without writing them straight back).</summary>
    public void SyncFromManager()
    {
        _syncing = true;
        try
        {
            var l = _manager.Layout(Id);
            Enabled = l.Enabled;
            OpacityPercent = l.Opacity * 100;
            SizePercent = l.Scale * 100;
            ZoomPercent = l.Zoom * 100;
        }
        finally { _syncing = false; }
    }

    partial void OnEnabledChanged(bool value) { if (!_syncing) _manager.SetEnabled(Id, value); }
    partial void OnOpacityPercentChanged(double value) { if (!_syncing) _manager.SetOpacity(Id, value / 100); }
    partial void OnSizePercentChanged(double value) { if (!_syncing) _manager.SetScale(Id, value / 100); }
    partial void OnZoomPercentChanged(double value) { if (!_syncing) _manager.SetZoom(Id, value / 100); }

    [RelayCommand]
    private void ResetPosition() => _manager.ResetPosition(Id);
}

/// <summary>
/// [Overlays] Settings panel for the in-game overlays. Local to this app: nothing here is sent to the server, and the
/// overlays never touch the game (they are separate windows in this process). Needs the game in borderless-windowed mode.
/// </summary>
public sealed partial class OverlaysViewModel : PanelViewModelBase
{
    public override string Title => "Overlays";
    public override string IconKey => "Monitor";

    private readonly OverlayManager _manager;

    public List<OverlaySettingRowViewModel> Rows { get; }

    [ObservableProperty] private bool _moveMode;

    public OverlaysViewModel(OverlayManager manager)
    {
        _manager = manager;
        Rows = new List<OverlaySettingRowViewModel>
        {
            new(manager, OverlayIds.MiniMap, "Mini-map",
                "Your position and facing, with other players, on a small map that follows you."),
            new(manager, OverlayIds.Prime, "Prime tracker",
                "The ten Prime-eligibility conditions for your current dino, with growth."),
            new(manager, OverlayIds.Mutations, "Mutation tracker",
                "Which unlockable mutations you've earned and how to unlock the rest."),
        };
        _manager.Changed += () => { foreach (var r in Rows) r.SyncFromManager(); };
    }

    partial void OnMoveModeChanged(bool value) => _manager.SetInteractive(value);
}
