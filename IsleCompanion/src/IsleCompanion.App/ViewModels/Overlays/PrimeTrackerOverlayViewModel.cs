using System.Collections.ObjectModel;
using System.Globalization;
using CommunityToolkit.Mvvm.ComponentModel;
using IsleCompanion.App.Utils;

namespace IsleCompanion.App.ViewModels.Overlays;

public sealed class PrimeRowViewModel
{
    public required string Label { get; init; }
    public required bool Done { get; init; }
    public string Glyph => Done ? "✓" : "○";
    public string GlyphColor => Done ? "#FF8FE388" : "#FF7A7466";
    public string LabelColor => Done ? "#FFEDE7D6" : "#FFA39B87";
}

/// <summary>[Overlays] Feeds the Prime tracker overlay from the live dino snapshot (see OverlayData.BuildPrime).</summary>
public sealed partial class PrimeTrackerOverlayViewModel : ObservableObject
{
    public ObservableCollection<PrimeRowViewModel> Rows { get; } = new();

    [ObservableProperty] private bool _hasDino;
    [ObservableProperty] private string _species = string.Empty;
    [ObservableProperty] private double _growthFraction;
    [ObservableProperty] private string _growthText = string.Empty;
    [ObservableProperty] private string _summaryText = "Waiting for your dino…";
    [ObservableProperty] private string _summaryColor = "#FFA39B87";

    public void Update(PrimeProgress p)
    {
        HasDino = p.HasDino;
        Rows.Clear();
        if (!p.HasDino)
        {
            Species = string.Empty;
            GrowthFraction = 0;
            GrowthText = string.Empty;
            SummaryText = "No active dino";
            SummaryColor = "#FFA39B87";
            return;
        }

        foreach (var c in p.Conditions) Rows.Add(new PrimeRowViewModel { Label = c.Label, Done = c.Done });
        Species = p.Species;
        GrowthFraction = System.Math.Clamp(p.Growth, 0, 1);
        GrowthText = string.Create(CultureInfo.InvariantCulture, $"Growth {p.Growth * 100:0}%");

        if (p.BecamePrime) { SummaryText = "Prime!"; SummaryColor = "#FFFFD27D"; }
        else if (p.IsEligible) { SummaryText = "Prime eligible — keep growing to 75%"; SummaryColor = "#FF8FE388"; }
        else { SummaryText = $"{p.DoneCount} / {p.Conditions.Count} conditions met"; SummaryColor = "#FFEDE7D6"; }
    }
}
