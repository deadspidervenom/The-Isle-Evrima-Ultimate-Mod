using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Linq;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;

namespace IsleCompanion.App.ViewModels;

/// <summary>
/// Pure presentation grouping for the sidebar's 2-level layout (6 top-level
/// categories, most with sub-panels). Deliberately NOT part of the
/// security-authoritative panel model: <see cref="MainWindowViewModel.Panels"/>
/// (the flat <c>ObservableCollection&lt;PanelViewModelBase&gt;</c>) is
/// completely unchanged by this class's existence — <c>Shutdown()</c>,
/// <c>OnSelectedPanelChanged</c>'s AdminOnly/IsAdminUnlocked guard, and
/// <c>OnIsAdminSessionChanged</c>'s per-panel unlock loop all still iterate
/// that flat list exactly as before. This class only wraps references to
/// those same panel instances for display, and its own
/// <see cref="IsVisible"/> is DERIVED from — never overrides — each child's
/// already-authoritative <c>PanelViewModelBase.IsVisible</c>. That means an
/// AdminOnly panel hiding itself (session not confirmed admin) correctly
/// hides/collapses the whole group around it (e.g. the "Admin" category)
/// with no separate gating logic of its own to keep in sync or get wrong.
/// </summary>
public sealed partial class SidebarGroupViewModel : ViewModelBase
{
    public string Title { get; }
    public string IconKey { get; }

    /// <summary>
    /// True for a single-panel top-level entry (Account Info) — rendered as
    /// a plain flat row with no header/chevron/indentation, the same as
    /// every panel looked before this grouping existed. False for a real
    /// category (General, Trackers, Points, Admin, Settings) — rendered as
    /// an expandable header over an indented <see cref="Children"/> list.
    /// Either way <see cref="Children"/> is populated (with exactly one
    /// entry for a leaf) so the view can bind the same ListBox/ItemTemplate
    /// machinery — including the security-relevant per-item
    /// IsVisible/IsEnabled/Focusable style — uniformly in both cases rather
    /// than needing two separate selection-binding code paths.
    /// </summary>
    public bool IsLeaf { get; }

    public ObservableCollection<PanelViewModelBase> Children { get; } = new();

    // § dropdown organization — functioning panels shown first, a
    // separator, then TBA/placeholder ones. Split from the same input
    // list Children already holds (preserving relative order within each
    // group), purely for display — Children itself stays the full,
    // unsplit list since that's what IsVisible's aggregation and every
    // security-relevant lookup elsewhere already depends on.
    public ObservableCollection<PanelViewModelBase> RealChildren { get; } = new();
    public ObservableCollection<PanelViewModelBase> PlaceholderChildren { get; } = new();
    public bool HasBothKinds => RealChildren.Count > 0 && PlaceholderChildren.Count > 0;

    [ObservableProperty] private bool _isExpanded = false;

    [ObservableProperty] private bool _isVisible;

    public SidebarGroupViewModel(string title, string iconKey, bool isLeaf, IEnumerable<PanelViewModelBase> children)
    {
        Title = title;
        IconKey = iconKey;
        IsLeaf = isLeaf;

        foreach (var child in children)
        {
            Children.Add(child);
            (child.IsPlaceholder ? PlaceholderChildren : RealChildren).Add(child);
            child.PropertyChanged += OnChildPropertyChanged;
        }

        RecomputeVisible();
    }

    private void OnChildPropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName == nameof(PanelViewModelBase.IsVisible))
            RecomputeVisible();
    }

    private void RecomputeVisible() => IsVisible = Children.Any(c => c.IsVisible);

    [RelayCommand]
    private void ToggleExpanded() => IsExpanded = !IsExpanded;
}
