using System.Collections.ObjectModel;
using System.Linq;
using CommunityToolkit.Mvvm.ComponentModel;
using IsleCompanion.App.Utils;

namespace IsleCompanion.App.ViewModels.Overlays;

public sealed class MutationRowViewModel
{
    public required string Name { get; init; }
    public required string Restriction { get; init; }
    public required string HowToUnlock { get; init; }
    public required bool Unlocked { get; init; }

    public string Glyph => Unlocked ? "✓" : "🔒";
    public string NameColor => Unlocked ? "#FFD9C8FF" : "#FFB8AEC9";
    public string Heading => string.IsNullOrEmpty(Restriction) ? Name : $"{Name}  ·  {Restriction}";
    /// <summary>The how-to line is only worth the space while the mutation is still locked.</summary>
    public bool ShowHow => !Unlocked;
}

/// <summary>[Overlays] Feeds the mutation tracker overlay from the live dino snapshot (see OverlayData.BuildMutations).</summary>
public sealed partial class MutationTrackerOverlayViewModel : ObservableObject
{
    public ObservableCollection<MutationRowViewModel> Rows { get; } = new();

    [ObservableProperty] private bool _hasDino;
    [ObservableProperty] private string _species = string.Empty;
    [ObservableProperty] private string _summaryText = "Waiting for your dino…";
    [ObservableProperty] private string _activeText = string.Empty;
    [ObservableProperty] private bool _hasActive;
    [ObservableProperty] private string _otherText = string.Empty;
    [ObservableProperty] private bool _hasOther;

    public void Update(MutationProgress m)
    {
        HasDino = m.HasDino;
        Rows.Clear();
        if (!m.HasDino)
        {
            Species = string.Empty;
            SummaryText = "No active dino";
            HasActive = false; ActiveText = string.Empty;
            HasOther = false; OtherText = string.Empty;
            return;
        }

        // Locked ones first (those are what the player is working toward), unlocked after.
        foreach (var e in m.Entries.OrderBy(x => x.Unlocked))
            Rows.Add(new MutationRowViewModel { Name = e.Name, Restriction = e.Restriction, HowToUnlock = e.HowToUnlock, Unlocked = e.Unlocked });

        Species = m.Species;
        SummaryText = $"{m.UnlockedCount} / {m.Entries.Count} unlocked";
        HasActive = m.ActiveSlots.Count > 0;
        ActiveText = string.Join("   ", m.ActiveSlots.Select(s => $"{s.Label}: {s.Name}"));
        HasOther = m.OtherUnlocked.Count > 0;
        OtherText = "Also unlocked: " + string.Join(", ", m.OtherUnlocked);
    }
}
