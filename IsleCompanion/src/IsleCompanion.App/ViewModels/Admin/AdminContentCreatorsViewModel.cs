using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;
using IsleCompanion.App.ViewModels.Panels;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// admin-facing counterpart to the player-facing Content Creators
/// panel. Lets an
/// admin create, edit, and delete entries in the server's `affiliates\`
/// folder without needing direct file-system/RDP access to the box — the
/// app never touches those .ini files itself, it only ever sends
/// ADMIN_LIST/CREATE/UPDATE/DELETE_AFFILIATE and the server (mod_companion_
/// server.cpp / mod_companion_affiliates.cpp) does the actual read/write.
///
/// Sits as its own top-level, admin-only sidebar entry (AdminOnly = true)
/// rather than nested inside the still-undecided "Admin Panel" placeholder
/// container — same precedent as PluginLogStreamViewModel, which is
/// already a standalone admin-only panel for exactly this reason (see
/// The project's tracker: whether the Admin Panel's 13 sub-panels get
/// wired into a single shared shell or a Dock/tabbed layout is still an
/// open question, not blocking this from shipping as its own entry now).
///
/// Uses ADMIN_LIST_AFFILIATES (not LIST_AFFILIATES) to populate the
/// roster — see ConnectionService.AdminListAffiliatesAsync's own remarks
/// for why the player-facing list endpoint alone isn't enough to drive an
/// edit form (it omits SteamId/PointsPerHour/PointsMultiplier and the
/// seeded "example" row).
/// </summary>
public sealed partial class AdminContentCreatorsViewModel : PanelViewModelBase
{
    public override string Title => "Content Creators";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "ContentCreators" };
    public override string IconKey => "VideoAccount";
    public override bool AdminOnly => true;

    // The project's own fixed field vocabularies — combobox sources for the
    // form, matching the table exactly so an admin can't type a
    // platform/content-type/status the server-side .ini format doesn't
    // actually recognize. Instance properties (not static) — Avalonia's
    // compiled {Binding} resolution needs an instance member on the
    // DataContext; a static field/property isn't visible to it (build
    // fails with AVLN2000 "unable to resolve property" otherwise).
    public string[] PlatformOptions { get; } = { "Youtube", "Twitch", "Kick" };
    public string[] ContentTypeOptions { get; } = { "Videos", "Livestreams" };
    // "example" intentionally included — an admin may want to look at or
    // reclaim the seeded template row, not
    // just the four real economy tiers.
    public string[] StatusOptions { get; } = { "dev", "affiliate", "ex_affiliate", "featured_streamer", "example" };

    private readonly ConnectionService _connection;

    public ObservableCollection<AdminAffiliateInfo> Affiliates { get; } = new();

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private string? _errorText;
    public bool HasError => !string.IsNullOrEmpty(ErrorText);
    partial void OnErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasError));

    // ── Editor form state ───────────────────────────────────────────────
    // Null = list-only view; non-null = the create/edit form is open.
    // "creating a brand-new record" vs "editing an existing one" is
    // distinguished by _editingOriginalFileName being null vs set — see
    // EditCreator/NewCreator/SaveAsync below.
    [ObservableProperty] private bool _isEditorOpen;
    private string? _editingOriginalFileName;

    [ObservableProperty] private string _formFileName = string.Empty;
    [ObservableProperty] private string _formName = string.Empty;
    [ObservableProperty] private string _formLink = string.Empty;
    [ObservableProperty] private string _formPlatform = "Youtube";
    [ObservableProperty] private string _formContentType = "Videos";
    [ObservableProperty] private string _formSkin = string.Empty;
    [ObservableProperty] private string _formSteamId = string.Empty;
    [ObservableProperty] private string _formStatus = "affiliate";
    [ObservableProperty] private double _formPointsPerHour = 10.0;
    [ObservableProperty] private double _formPointsMultiplier = 1.0;
    [ObservableProperty] private double _formSkinUnlockWatchHours = 0.0;

    // same shared SkinColorFieldViewModel/
    // SkinFieldCatalog the Skins page's own EditorFields uses (SkinShared.cs),
    // reused directly rather than a second color-editing widget. Only
    // meaningful once FormSkin names an actual skin — same "colors only
    // when there's a skin to attach them to" rule the server itself
    // applies (handleAdminListAffiliates/handleListAffiliates).
    public ObservableCollection<SkinColorFieldViewModel> EditorFields { get; } = new(
        Array.ConvertAll(SkinFieldCatalog.Fields, f => new SkinColorFieldViewModel(f.JsonKey, f.Label)));

    /// <summary>
    /// Per-field animation for this creator's skin. The point: an admin can give a creator a truly
    /// unique skin, because admin-authored animations are not held to the player colour limit (up to the server's
    /// safety bound of 32 colours per field). The colours above are the still look; each animated field's still colour
    /// is its animation's first colour.
    /// </summary>
    public SkinAnimationEditorViewModel Animation { get; }
    /// <summary>Upload-or-paste-a-link control for this creator's skin picture.</summary>
    public ScreenshotPickerViewModel Screenshot { get; }

    // Editing an existing record disables the file-name field — fileName
    // is how the server locates the record to overwrite (AdminUpdate), so
    // changing it here would silently create a second file rather than
    // rename the first one; renaming isn't a supported operation.
    public bool IsFileNameEditable => _editingOriginalFileName is null;

    [ObservableProperty] private bool _isSaving;
    [ObservableProperty] private string? _formErrorText;
    public bool HasFormError => !string.IsNullOrEmpty(FormErrorText);
    partial void OnFormErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasFormError));

    public AdminContentCreatorsViewModel(ConnectionService connection)
    {
        _connection = connection;
        Animation = new SkinAnimationEditorViewModel(EditorFields, maxColors: 32);
        Screenshot = new ScreenshotPickerViewModel(connection);
        _connection.StateChanged += OnConnectionStateChanged;
        // "Delete (keeping skin)" mints a legacy
        // skin preset server-side — Skins functionality riding along on a
        // ContentCreators-gated panel, same class of gap as Admin
        // Restore's "Save as Gift". Plain Delete doesn't need Skins and
        // stays unaffected.
        _connection.FeaturesChanged += OnFeaturesChanged;
    }

    private void OnFeaturesChanged()
    {
        OnPropertyChanged(nameof(CanKeepSkinOnDelete));
        DeleteKeepingSkinCommand.NotifyCanExecuteChanged();
    }

    /// <summary>Whether "Delete (keeping skin)" should be offered — needs Skins, unlike plain Delete.</summary>
    public bool CanKeepSkinOnDelete => !_connection.Features.TryGetValue("Skins", out var v) || v;

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state == ConnectionState.Authenticated)
            _ = RefreshAsync();
        if (state is ConnectionState.Disconnected or ConnectionState.Reconnecting)
            CloseEditor();
    }

    [RelayCommand]
    private async Task RefreshAsync()
    {
        IsLoading = true;
        ErrorText = null;
        try
        {
            var resp = await _connection.AdminListAffiliatesAsync();
            if (!resp.Ok || resp.Data is null)
            {
                // NOT_ADMIN lands here too if admin status hasn't resolved
                // server-side yet — surfaced as a plain
                // error rather than assumed to mean "empty roster".
                ErrorText = resp.Error == "NOT_ADMIN"
                    ? "Server does not currently consider this session an admin."
                    : "Could not load content creators.";
                return;
            }

            var arr = resp.Data["affiliates"]?.AsArray();
            var fetched = new List<AdminAffiliateInfo>();
            if (arr is not null)
            {
                foreach (var node in arr)
                {
                    if (node is System.Text.Json.Nodes.JsonObject obj)
                        fetched.Add(AdminAffiliateInfo.FromJson(obj));
                }
            }

            Affiliates.Clear();
            foreach (var a in fetched.OrderBy(a => a.Name, StringComparer.OrdinalIgnoreCase))
                Affiliates.Add(a);
        }
        catch
        {
            ErrorText = "Connection dropped while loading content creators.";
        }
        finally
        {
            IsLoading = false;
        }
    }

    [RelayCommand]
    private void NewCreator()
    {
        _editingOriginalFileName = null;
        FormFileName = string.Empty;
        FormName = string.Empty;
        FormLink = string.Empty;
        FormPlatform = PlatformOptions[0];
        FormContentType = ContentTypeOptions[0];
        FormSkin = string.Empty;
        FormSteamId = string.Empty;
        FormStatus = StatusOptions[1];
        Screenshot.Clear();
        FormPointsPerHour = 10.0;
        FormPointsMultiplier = 1.0;
        FormSkinUnlockWatchHours = 0.0;
        foreach (var field in EditorFields) field.Color = Avalonia.Media.Colors.Black;
        Animation.Clear();
        FormErrorText = null;
        OnPropertyChanged(nameof(IsFileNameEditable));
        IsEditorOpen = true;
    }

    [RelayCommand]
    private void EditCreator(AdminAffiliateInfo creator)
    {
        _editingOriginalFileName = creator.FileName;
        FormFileName = creator.FileName;
        FormName = creator.Name;
        FormLink = creator.Link;
        FormPlatform = PlatformOptions.Contains(creator.Platform) ? creator.Platform : PlatformOptions[0];
        FormContentType = ContentTypeOptions.Contains(creator.ContentType) ? creator.ContentType : ContentTypeOptions[0];
        FormSkin = creator.Skin;
        FormSteamId = creator.SteamId;
        FormStatus = StatusOptions.Contains(creator.Status) ? creator.Status : StatusOptions[1];
        FormPointsPerHour = creator.PointsPerHour;
        FormPointsMultiplier = creator.PointsMultiplier;
        FormSkinUnlockWatchHours = creator.SkinUnlockWatchHours;
        Screenshot.Load(creator.Screenshot);
        // Colors is only ever sent when the server has a skin name to
        // attach them to (see AdminAffiliateInfo.Colors' own comment) —
        // falling back to black rather than leaving stale colors from a
        // previously edited creator sitting in the shared fields.
        foreach (var field in EditorFields) field.LoadFrom(creator.Colors?[field.JsonKey]);
        Animation.LoadFrom(creator.Animation);
        FormErrorText = null;
        OnPropertyChanged(nameof(IsFileNameEditable));
        IsEditorOpen = true;
    }

    [RelayCommand]
    private void CloseEditor()
    {
        IsEditorOpen = false;
        _editingOriginalFileName = null;
        FormErrorText = null;
    }

    [RelayCommand(CanExecute = nameof(CanSave))]
    private async Task SaveAsync()
    {
        var fileName = (_editingOriginalFileName ?? FormFileName).Trim();
        if (string.IsNullOrEmpty(fileName))
        {
            FormErrorText = "File name is required.";
            return;
        }

        IsSaving = true;
        FormErrorText = null;
        try
        {
            var fields = new AffiliateEditFields
            {
                FileName = fileName,
                Name = FormName.Trim(),
                Link = FormLink.Trim(),
                Platform = FormPlatform,
                ContentType = FormContentType,
                Skin = FormSkin.Trim(),
                SteamId = FormSteamId.Trim(),
                Status = FormStatus,
                PointsPerHour = FormPointsPerHour,
                PointsMultiplier = FormPointsMultiplier,
                SkinUnlockWatchHours = FormSkinUnlockWatchHours,
                ColorsJson = SkinFieldCatalog.BuildColorsJson(EditorFields),
                AnimationJson = Animation.BuildJson(),   // "" removes the creator's animation; always sent so the form is what gets saved
                SkinScreenshot = (Screenshot.Url ?? string.Empty).Trim(),   // "" removes the creator's screenshot; always sent so the form is what gets saved
            };

            var resp = _editingOriginalFileName is null
                ? await _connection.AdminCreateAffiliateAsync(fields)
                : await _connection.AdminUpdateAffiliateAsync(fields);

            if (!resp.Ok)
            {
                FormErrorText = resp.Error switch
                {
                    "CREATE_FAILED" => "Create failed — a file with that name may already exist.",
                    "UPDATE_FAILED" => "Update failed on the server.",
                    "BAD_ANIMATION" or "ANIMATION_FIELD" => "The server couldn't read that animation — try re-adding it.",
                    "ANIMATION_TYPE" => "That animation type isn't known to this server.",
                    "ANIMATION_COLORS" => "An animation needs at least 2 colours (and no more than the server allows).",
                    "ANIMATION_DURATION" => "An animation's loop must be between 0.5 seconds and 10 minutes.",
                    "NOT_ADMIN" => "Server does not currently consider this session an admin.",
                    _ => $"Save failed ({resp.Error ?? "unknown error"}).",
                };
                return;
            }

            IsEditorOpen = false;
            _editingOriginalFileName = null;
            await RefreshAsync();
        }
        catch
        {
            FormErrorText = "Connection dropped while saving.";
        }
        finally
        {
            IsSaving = false;
        }
    }

    private bool CanSave() => !IsSaving;

    /// <summary>
    /// Which row is currently asking "are you sure?". Null when none is.
    ///
    /// There is still no shared modal/dialog service in this app, so the
    /// confirm is inline on the row rather than a popup — which suits a
    /// two-option question better anyway: deleting a creator can either
    /// keep their skin or not, and that is a choice, not an "are you sure".
    /// </summary>
    [ObservableProperty] private AdminAffiliateInfo? _pendingDelete;

    public bool HasPendingDelete => PendingDelete is not null;
    public bool PendingDeleteHasSkin => PendingDelete?.Colors is not null;
    public string PendingDeletePrompt => PendingDelete is null
        ? string.Empty
        : $"Delete {PendingDelete.Name}?";

    partial void OnPendingDeleteChanged(AdminAffiliateInfo? value)
    {
        OnPropertyChanged(nameof(HasPendingDelete));
        OnPropertyChanged(nameof(PendingDeleteHasSkin));
        OnPropertyChanged(nameof(PendingDeletePrompt));
    }

    [RelayCommand]
    private void AskDelete(AdminAffiliateInfo creator) => PendingDelete = creator;

    [RelayCommand]
    private void CancelDelete() => PendingDelete = null;

    /// <summary>Delete, keeping the creator's palette as a legacy preset.</summary>
    [RelayCommand(CanExecute = nameof(CanKeepSkinOnDelete))]
    private async Task DeleteKeepingSkinAsync(AdminAffiliateInfo creator) =>
        await DeleteCoreAsync(creator, preserveSkin: true);

    [RelayCommand]
    private async Task DeleteAsync(AdminAffiliateInfo creator) =>
        await DeleteCoreAsync(creator, preserveSkin: false);

    private async Task DeleteCoreAsync(AdminAffiliateInfo creator, bool preserveSkin)
    {
        ErrorText = null;
        PendingDelete = null;
        try
        {
            var resp = await _connection.AdminDeleteAffiliateAsync(creator.FileName, preserveSkin);
            if (!resp.Ok)
            {
                ErrorText = resp.Error switch
                {
                    "NOT_ADMIN" => "Server does not currently consider this session an admin.",
                    // Deliberately distinct: the creator is still there. The
                    // server refuses to delete when it couldn't save the
                    // skin first, so this is recoverable rather than a
                    // half-finished delete.
                    "SKIN_PRESERVE_FAILED" =>
                        "Couldn't save that creator's skin to legacy presets — nothing was deleted.",
                    _ => "Delete failed on the server.",
                };
                return;
            }

            if (_editingOriginalFileName == creator.FileName)
                CloseEditor();

            await RefreshAsync();
        }
        catch
        {
            ErrorText = "Connection dropped while deleting.";
        }
    }
}
