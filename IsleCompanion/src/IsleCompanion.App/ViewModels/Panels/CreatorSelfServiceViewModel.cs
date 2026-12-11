using System.Collections.Generic;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// a dedicated, otherwise-hidden panel unlocked only when the
/// connected player's SteamID matches an existing affiliate record. Lets
/// a content creator update their own dynamic fields (link, platform,
/// content type) — e.g. a livestream URL that changes per-stream, or a
/// playlist link they update over time — without needing an admin to
/// hand-edit the affiliate file for them every time. Deliberately does
/// NOT expose Affiliate_Status or the point-economy fields
/// (pointsPerHour/pointsMultiplier/skinUnlockWatchHours) — those stay
/// admin-only, same restriction the server's own handleUpdateMyAffiliate
/// enforces (it only ever reads link/platform/contentType off the
/// request, nothing else).
///
/// CreatorOnly = true — see PanelViewModelBase's own remarks for how that
/// gate works (mirrors AdminOnly's shape exactly, independent boolean).
/// Visibility is driven by AccountInfoViewModel.IsContentCreator via
/// MainWindowViewModel's IsCreatorSession, refreshed continuously from
/// GET_ACCOUNT_INFO's periodic poll — an admin adding/removing this
/// player as an affiliate mid-session reveals/hides this panel without
/// requiring a reconnect.
/// </summary>
public sealed partial class CreatorSelfServiceViewModel : PanelViewModelBase
{
    public override string Title => "Creator Self-Service";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "ContentCreators" };
    public override string IconKey => "VideoAccount";
    public override bool CreatorOnly => true;

    // Same fixed vocabularies as the admin CRUD form — instance
    // properties, not static (Avalonia's compiled {Binding} can't resolve
    // a static field/property on the DataContext — see
    // AdminContentCreatorsViewModel's own note on this exact mistake).
    public string[] PlatformOptions { get; } = { "Youtube", "Twitch", "Kick" };
    public string[] ContentTypeOptions { get; } = { "Videos", "Livestreams" };

    private readonly ConnectionService _connection;

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private string? _errorText;
    public bool HasError => !string.IsNullOrEmpty(ErrorText);
    partial void OnErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasError));

    // Read-only context — set from GET_MY_AFFILIATE, never edited here.
    [ObservableProperty] private string _name = string.Empty;
    [ObservableProperty] private string _skin = string.Empty;
    [ObservableProperty] private string _status = string.Empty;
    public bool HasSkin => !string.IsNullOrEmpty(Skin);
    partial void OnSkinChanged(string value) => OnPropertyChanged(nameof(HasSkin));

    // Editable — the only fields UPDATE_MY_AFFILIATE actually accepts.
    [ObservableProperty] private string _link = string.Empty;
    [ObservableProperty] private string _platform = string.Empty;
    [ObservableProperty] private string _contentType = string.Empty;

    [ObservableProperty] private bool _isSaving;
    [ObservableProperty] private string? _saveErrorText;
    [ObservableProperty] private bool _saveSucceeded;
    public bool HasSaveError => !string.IsNullOrEmpty(SaveErrorText);
    partial void OnSaveErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasSaveError));

    public CreatorSelfServiceViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        // Fires even while this panel isn't the currently-selected/visible
        // one — harmless (cheap single-record fetch, same as
        // AdminContentCreatorsViewModel's own RefreshAsync-on-authenticate
        // pattern), and means the fields are already populated the moment
        // a creator actually navigates here rather than showing a loading
        // spinner every time.
        if (state == ConnectionState.Authenticated)
            _ = RefreshAsync();
    }

    [RelayCommand]
    private async Task RefreshAsync()
    {
        IsLoading = true;
        ErrorText = null;
        SaveSucceeded = false;
        try
        {
            var resp = await _connection.GetMyAffiliateAsync();
            if (!resp.Ok || resp.Data is null)
            {
                // NOT_A_CREATOR here almost always means this got called
                // while IsCreatorUnlocked was stale/about to flip false —
                // OnIsCreatorSessionChanged will navigate away shortly;
                // this just avoids leaving a confusing error visible in
                // that brief window.
                ErrorText = resp.Error == "NOT_A_CREATOR"
                    ? null
                    : "Could not load your creator profile.";
                return;
            }

            Name = resp.Data["name"]?.GetValue<string>() ?? string.Empty;
            Skin = resp.Data["skin"]?.GetValue<string>() ?? string.Empty;
            Status = resp.Data["status"]?.GetValue<string>() ?? string.Empty;
            Link = resp.Data["link"]?.GetValue<string>() ?? string.Empty;
            Platform = resp.Data["platform"]?.GetValue<string>() ?? string.Empty;
            ContentType = resp.Data["contentType"]?.GetValue<string>() ?? string.Empty;
        }
        catch
        {
            ErrorText = "Connection dropped while loading your creator profile.";
        }
        finally
        {
            IsLoading = false;
        }
    }

    [RelayCommand(CanExecute = nameof(CanSave))]
    private async Task SaveAsync()
    {
        IsSaving = true;
        SaveErrorText = null;
        SaveSucceeded = false;
        try
        {
            var resp = await _connection.UpdateMyAffiliateAsync(Link.Trim(), Platform.Trim(), ContentType.Trim());
            if (!resp.Ok)
            {
                SaveErrorText = resp.Error switch
                {
                    "NOT_A_CREATOR" => "Server no longer considers this session a content creator.",
                    _ => $"Save failed ({resp.Error ?? "unknown error"}).",
                };
                return;
            }

            SaveSucceeded = true;
        }
        catch
        {
            SaveErrorText = "Connection dropped while saving.";
        }
        finally
        {
            IsSaving = false;
        }
    }

    private bool CanSave() => !IsSaving;
}
