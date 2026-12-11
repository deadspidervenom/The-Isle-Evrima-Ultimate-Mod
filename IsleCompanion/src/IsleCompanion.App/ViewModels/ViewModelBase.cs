using System;
using System.Collections.Generic;
using CommunityToolkit.Mvvm.ComponentModel;

namespace IsleCompanion.App.ViewModels;

/// <summary>
/// Root base class for every ViewModel in the app (panels and otherwise).
/// <see cref="ViewLocator"/> matches on `data is ViewModelBase` to decide
/// whether it should try to resolve a View for something, so this needs to
/// exist even though it currently adds nothing beyond ObservableObject —
/// it's the single point every VM hangs off, in case app-wide VM behavior
/// (e.g. shared logging, a shared dispatcher hop) is ever needed later.
/// </summary>
public abstract class ViewModelBase : ObservableObject
{
}

/// <summary>
/// Base for every panel shown in the main window's sidebar/content area.
/// AdminOnly panels are hidden from the sidebar entirely for non-admin
/// sessions (never just disabled) — matches's "don't disclose"
/// philosophy applied to the UI: a non-admin shouldn't even see that an
/// admin panel exists.
///
/// AdminOnly alone does NOT decide visibility — a prior revision of this
/// app bound the sidebar directly to "!AdminOnly", which meant every
/// admin-only panel was unconditionally hidden for EVERY session,
/// including real admins, since that expression never consulted whether
/// the current session was actually an admin one. <see cref="IsVisible"/>
/// is the corrected, actually-bindable property: MainWindowViewModel sets
/// <see cref="IsAdminUnlocked"/> to true only once the server has
/// confirmed (via AUTH's isAdmin field) that this session belongs to an
/// admin, and false again on disconnect/non-admin sessions.
/// </summary>
public abstract partial class PanelViewModelBase : ViewModelBase
{
    public abstract string Title { get; }
    public abstract string IconKey { get; }
    public virtual bool AdminOnly => false;

    // same shape as AdminOnly/IsAdminUnlocked above, independent
    // gate for the creator self-service panel. No panel is ever both
    // AdminOnly AND CreatorOnly, so combining them with AND in IsVisible
    // below is a no-op for every existing panel (CreatorOnly defaults
    // false everywhere else) and doesn't change any of their behavior.
    public virtual bool CreatorOnly => false;

    // Server FeatureId name(s) (mod_features.h's
    // FeatureName(), e.g. "DinoStorage", "PointShop") this panel needs
    // ALL of to be enabled server-side — see ConnectionService.Features
    // (populated from GET_SESSION_INFO's "features" object,
    // mod_features.h's BuildFeaturesJson) and ApplyFeatureState below.
    // Most panels need exactly one; a few (Skin Shop) need more than one.
    // Empty (the default) means no server feature gate at all — always
    // enabled, same as AdminOnly/CreatorOnly defaulting to false.
    public virtual IReadOnlyList<string> RequiredFeatures => Array.Empty<string>();

    // Used by SidebarGroupViewModel to sort real panels before placeholder
    // ones and draw a separator between them (§ dropdown organization) —
    // not security-relevant, purely a display grouping signal.
    public virtual bool IsPlaceholder => false;

    [ObservableProperty]
    private bool _isAdminUnlocked;

    [ObservableProperty]
    private bool _isCreatorUnlocked;

    // Defaults true so a panel with no RequiredFeatures (the
    // vast majority) is never accidentally hidden before the first
    // ApplyFeatureState call, same "fail open until told otherwise"
    // posture IsAdminUnlocked/IsCreatorUnlocked already have (they
    // default false, but AdminOnly/CreatorOnly also default false, so the
    // net effect for a plain panel is the same: visible from the start).
    [ObservableProperty]
    private bool _isFeatureEnabled = true;

    /// <summary>Whether this panel should currently render in the sidebar.</summary>
    public bool IsVisible => (!AdminOnly || IsAdminUnlocked) && (!CreatorOnly || IsCreatorUnlocked) && IsFeatureEnabled;

    partial void OnIsAdminUnlockedChanged(bool value) => OnPropertyChanged(nameof(IsVisible));
    partial void OnIsCreatorUnlockedChanged(bool value) => OnPropertyChanged(nameof(IsVisible));
    partial void OnIsFeatureEnabledChanged(bool value) => OnPropertyChanged(nameof(IsVisible));

    /// <summary>
    /// Called by MainWindowViewModel whenever a fresh GET_SESSION_INFO
    /// "features" object arrives (on auth and on every session-info
    /// refresh, so a feature toggled mid-session takes effect without
    /// requiring a reconnect). A panel with no RequiredFeatures always
    /// stays enabled. A feature name this app doesn't recognize (e.g. the
    /// app predates a server-side toggle, or is talking to an older
    /// server build that predates this field entirely) defaults to
    /// enabled — fail OPEN, since wrongly hiding a panel is worse than
    /// occasionally showing one whose underlying command comes back
    /// FEATURE_DISABLED if actually tried.
    /// </summary>
    public void ApplyFeatureState(IReadOnlyDictionary<string, bool> features)
    {
        if (RequiredFeatures.Count == 0) { IsFeatureEnabled = true; return; }
        bool all = true;
        foreach (var name in RequiredFeatures)
        {
            if (features.TryGetValue(name, out var enabled) && !enabled) { all = false; break; }
        }
        IsFeatureEnabled = all;
    }
}