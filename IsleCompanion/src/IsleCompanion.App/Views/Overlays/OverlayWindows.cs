using IsleCompanion.App.Models;
using IsleCompanion.App.ViewModels.Overlays;

namespace IsleCompanion.App.Views.Overlays;

// [Overlays] Three separate windows, each with its OWN content - they share only the
// behaviour in OverlayWindowBase. The design size is what the content is laid out at; the user's scale multiplies it.

/// <summary>Mini-map: a 260 x 260 map tile, top-right by default.</summary>
public sealed class MiniMapOverlayWindow : OverlayWindowBase
{
    public MiniMapOverlayWindow(MiniMapOverlayViewModel vm)
        : base(OverlayIds.MiniMap, 260, 260, OverlayAnchor.TopRight, new MiniMapControl { DataContext = vm }) { }
}

/// <summary>Prime tracker: a gold checklist card, left side by default.</summary>
public sealed class PrimeTrackerOverlayWindow : OverlayWindowBase
{
    public PrimeTrackerOverlayWindow(PrimeTrackerOverlayViewModel vm)
        : base(OverlayIds.Prime, 300, 390, OverlayAnchor.MiddleLeft, new PrimeTrackerOverlayView { DataContext = vm }) { }
}

/// <summary>Mutation tracker: a purple panel, lower-left by default.</summary>
public sealed class MutationTrackerOverlayWindow : OverlayWindowBase
{
    public MutationTrackerOverlayWindow(MutationTrackerOverlayViewModel vm)
        : base(OverlayIds.Mutations, 380, 560, OverlayAnchor.LowerLeft, new MutationTrackerOverlayView { DataContext = vm }) { }
}
