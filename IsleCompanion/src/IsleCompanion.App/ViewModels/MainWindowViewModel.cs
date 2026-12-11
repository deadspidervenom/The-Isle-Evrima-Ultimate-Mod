using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;
using IsleCompanion.App.ViewModels.Admin;
using IsleCompanion.App.ViewModels.Panels;

namespace IsleCompanion.App.ViewModels;

/// <summary>
/// Application shell: sidebar of panels + connection status strip. Panel
/// list includes every panel the Companion App has, so the shell's
/// navigation surface doesn't need reshaping as each one is added.
///
/// Owns the link/auth sequencing described ("IP link
/// -> trade credentials -> AUTH"):
///   1. If we don't have a resolved SteamID yet (fresh install / never
///      linked), call GET_MY_HASH — this is the ONLY command that can
///      succeed with nothing but our own machine hash and an IP the
///      presence registry can match against a live game session. The
///      server bootstraps a credential record from this and hands back
///      our steamId, mumbleHash (if any), and which hash source it
///      considers authoritative.
///   2. Only once a SteamID is known do we ever call AUTH — calling AUTH
///      blind with an empty/unresolved SteamID cannot succeed server-side
///      (mem::isValidSteamId rejects it outright) and was the original
///      bug: this app used to call AUTH directly off whatever was in
///      credentials.ini, which for a brand-new install is nothing.
///   3. If GET_MY_HASH can't resolve an identity yet (player hasn't
///      connected to the game server from this machine yet), retry on a
///      short timer rather than giving up — the whole point of this
///      command is that it may take a few tries after the app first
///      launches.
///   4. If AUTH is ever rejected, rotate the credential file and
///      go back to step 1 rather than retrying the same now-untrusted
///      values forever.
/// </summary>
public sealed partial class MainWindowViewModel : ViewModelBase
{
    private static readonly TimeSpan IdentifyRetryDelay = TimeSpan.FromSeconds(5);
    private static readonly TimeSpan AuthRejectedRetryDelay = TimeSpan.FromSeconds(5);

    private readonly ConnectionService _connection;
    private readonly CredentialService _credentials;

    private CancellationTokenSource? _linkCts;

    // Fallback target whenever a panel selection has to be rejected/undone
    // (see OnSelectedPanelChanged / OnIsAdminSessionChanged below). Always
    // points at the most recently, legitimately selected non-admin panel —
    // initialized to Account Info in the constructor, which is never
    // AdminOnly, so this is always a safe panel to land on.
    private PanelViewModelBase _lastSafePanel = null!;

    public ObservableCollection<PanelViewModelBase> Panels { get; } = new();

    /// <summary>
    /// Presentation-only 2-level grouping of <see cref="Panels"/> for the
    /// sidebar (§ panel organization) — see <see cref="SidebarGroupViewModel"/>'s
    /// own remarks for why this is deliberately NOT part of the security-
    /// authoritative model.
    /// </summary>
    public ObservableCollection<SidebarGroupViewModel> Groups { get; } = new();

    /// <summary>
    /// Raised by the Log Out panel. App.axaml.cs tears
    /// this session down and shows the chooser again. Never raised on a
    /// baked-in build, where the panel isn't constructed at all.
    /// </summary>
    public event Action? LogoutToMenuRequested;

    /// <summary>Raised by the Log Out panel's "Quit to desktop".</summary>
    public event Action? QuitToDesktopRequested;

    /// <summary>
    /// Lets the (now nested, multi-ListBox) sidebar select a panel from any
    /// group without each group's XAML needing its own two-way SelectedItem
    /// binding plumbed back up through varying nesting depth — every route
    /// still ends up at the SAME <see cref="SelectedPanel"/> setter, so
    /// <see cref="OnSelectedPanelChanged"/>'s AdminOnly guard applies
    /// exactly as before regardless of which group's list raised this.
    /// </summary>
    [RelayCommand]
    private void SelectPanel(PanelViewModelBase panel) => SelectedPanel = panel;

    /// <summary>
    /// Called once, from App.axaml.cs's ShutdownRequested handler, so any
    /// panel holding background resources (timers, local HTTP listeners,
    /// etc.) gets a chance to clean them up before the process actually
    /// exits. [Fix — app lingering as an invisible background process,
    /// take 2] A Content Creator viewer left open when the app closes was
    /// never told to stop its heartbeat loop or its local wrapper HTTP
    /// listener (ContentCreatorViewerViewModel.Close(), via
    /// ContentCreatorsViewModel.CloseViewerCommand) — that's exactly the
    /// kind of thing that can leave a process alive in the background with
    /// no visible window and no tray icon, since nothing was actually
    /// asking it to stop. See App.axaml.cs's own ShutdownRequested handler
    /// for the (also new) Environment.Exit(0) hard-guarantee on top of
    /// this — belt and suspenders, since this is a documented recurring
    /// risk area in this codebase (see the OTHER ""
    /// comment already in App.axaml.cs for the ConnectionService.Stop()
    /// deadlock this doesn't repeat).
    /// </summary>
    private readonly OverlayManager _overlayManager;

    public void Shutdown()
    {
        _overlayManager.Dispose();
        foreach (var panel in Panels)
        {
            if (panel is ContentCreatorsViewModel contentCreators)
                contentCreators.CloseViewerCommand.Execute(null);
        }
    }

    [ObservableProperty] private PanelViewModelBase? _selectedPanel;
    [ObservableProperty] private string _connectionStatusText = "Disconnected";
    [ObservableProperty] private bool _isAdminSession;
    // same purpose as IsAdminSession above (drives CreatorOnly
    // panel visibility), but with no AUTH-time fast-path set: AUTH's own
    // response never carried creator status (only GET_ACCOUNT_INFO does),
    // so this starts false and becomes true after the first account-info
    // poll completes (see the subscription below) — a brief, harmless
    // delay before a real creator's self-service panel appears at app
    // startup, not a security-relevant gap the way a stale IsAdminSession
    // would be.
    [ObservableProperty] private bool _isCreatorSession;

    public MainWindowViewModel(
        ConnectionService connection,
        CredentialService credentials,
        SettingsService settings,
        PluginLogControlService pluginLogControl,
        OAuthSessionService oauthSession,
        TwitchChatService twitchChat,
        YoutubeChatService youtubeChat)
    {
        _connection = connection;
        _credentials = credentials;

        var accountInfo = new AccountInfoViewModel(connection, credentials, oauthSession);
        var creatorSelfService = new CreatorSelfServiceViewModel(connection);
        var settingsPanel = new SettingsViewModel(settings);

        // IsAdminSession (this class) and AccountInfoViewModel.IsAdmin used
        // to be two completely independent values: this one was set ONCE
        // from the initial AUTH response and never touched again, while
        // AccountInfoViewModel.IsAdmin gets refreshed continuously via its
        // own GET_ACCOUNT_INFO poll/push. That
        // meant the flag actually gating the Admin Panel/Plugin Log Stream
        // sidebar entries could go stale in EITHER direction independent of
        // whatever the Account Info panel displayed: a real admin whose
        // admin status resolved server-side shortly after AUTH (SetAdminCred
        // completing its check a moment late) would never see the sidebar
        // entries unlock, and there was no mechanism to ever correct a
        // wrong value the other way either. Subscribing here means
        // IsAdminSession is never more than one refresh cycle behind
        // whatever the server currently reports — the initial AUTH-time set
        // below still fires first (fast path, before the first poll
        // completes), this just keeps it live afterward.
        accountInfo.PropertyChanged += (_, e) =>
        {
            // These braces were missing. The `if` guarded only the
            // first line, so _connection.IsAdminSession was reassigned on
            // EVERY property change of the account-info panel — every
            // points refresh, every status string. It happened to assign
            // the same value each time, so nothing visibly broke, which is
            // precisely why it survived. Scoped properly now.
            if (e.PropertyName == nameof(AccountInfoViewModel.IsAdmin))
            {
                IsAdminSession = accountInfo.IsAdmin;
                _connection.IsAdminSession = accountInfo.IsAdmin;
            }
            if (e.PropertyName == nameof(AccountInfoViewModel.IsContentCreator))
                IsCreatorSession = accountInfo.IsContentCreator;
        };

        // Order follows the "All Users" table, then the Admin
        // container, then admin-only sub-panels that already have a real
        // implementation (Plugin Log Stream). Every panel in the table now has
        // at least a sidebar entry.
        //
        // Panels stays flat and is still the ONLY list any security-
        // relevant logic in this class touches (Shutdown, the
        // OnSelectedPanelChanged AdminOnly guard, OnIsAdminSessionChanged's
        // unlock loop) — none of that changed for the grouping below.
        // Groups (built further down) is a purely presentational wrapper
        // around these same instances for the sidebar's 2-level layout.
        var dinoStorage = new DinoStorageViewModel(connection);
        // Apply-only (owned presets + custom
        // skin slot editor with Avalonia.Controls.ColorPicker). Buying
        // anything skin-related moved entirely to the new SkinShopViewModel
        // below — see SkinsViewModel's own doc comment.
        var skins = new SkinsViewModel(connection);
        var deadDinos = new DeadDinosViewModel(connection);

        // Polling start/stop is
        // wired below (near the other cross-panel event wiring), not here
        // — it needs SelectedPanel, which doesn't exist until Groups/Panels
        // are fully built.
        var map = new MapViewModel(connection);

        // [Overlays] In-game overlay windows (mini-map, Prime tracker, mutation tracker) + their settings panel. Client-only:
        // separate windows in this process, fed by the same connection; nothing touches the game.
        _overlayManager = new OverlayManager(connection, map, OverlayLayoutStore.ForAppDirectory());
        var overlays = new OverlaysViewModel(_overlayManager);

        // Only the first real item (buy a Dino Storage slot with points,
        // BUY_STORAGE_SLOT) is wired inline; Skins/Content Creator Skins
        // are real navigation cards to their own dedicated pages (below)
        // rather than inline shop rows — see PointShopViewModel's own doc
        // comment for why this isn't a generic multi-item shop yet.
        var pointShop = new PointShopViewModel(connection);
        var contentCreators = new ContentCreatorsViewModel(connection, oauthSession, twitchChat, youtubeChat);
        // Buy-only (presets + extra custom skin
        // slots) — see SkinShopViewModel's own doc comment for why buying
        // and applying are now two separate pages. No sidebar entry of its
        // own — reached only via the Point Shop's "Skins" card, same
        // pattern contentCreatorSkins already established below.
        var skinShop = new SkinShopViewModel(connection);
        // Shows full swatch previews (it used to show Locked/Unlocked text
        // only). View-only; real data
        // (LIST_AFFILIATES' skin/colors fields + GET_MY_CREATOR_STATS'
        // skinUnlocked) — see its own doc comment. No sidebar entry of its
        // own — reached only via the Point Shop's "Content Creator Skins"
        // card (see Groups.Add("Points", ...) below).
        var contentCreatorSkins = new ContentCreatorSkinsViewModel(connection);

        var adminContentCreators = new AdminContentCreatorsViewModel(connection);
        var adminDataTransfer = new AdminDataTransferViewModel(connection);
        var adminPlayerManagement = new AdminPlayerManagementViewModel(connection);
        var dinoRestore = new AdminDinoRestoreViewModel(connection);
        var pluginLogStream = new PluginLogStreamViewModel(pluginLogControl);

        // Chat Logs, RCON, Server Log, Mod Log and Mixed Log were once listed as
        // implemented, but the command dispatch table (mod_companion_server.cpp)
        // had no server-side command for any of them. They are all real panels now.
        // Server-side
        // relay (BuildChatLinePush in mod_chat_hook.cpp + PushToAllAdmins)
        // now exists, so this is a real live-tail panel, same graduation
        // serverLog/modLog/mixedLog got below.
        var chatLogs = new ChatLogsViewModel(connection);
        var rcon = new RconViewModel(connection);
        // Server-side
        // relay (mod_log_relay.h/.cpp + PushToAllAdmins) now exists, so
        // these are real live-tail panels. Mixed Log is new — not part of
        // the original table; added on request.
        var serverLog = new ServerLogViewModel(connection);
        var modLog = new ModLogViewModel(connection);
        var mixedLog = new MixedLogViewModel(connection);
        // landing page for the five log panels above
        // (chatLogs/serverLog/modLog/mixedLog/pluginLogStream); see
        // AdminLogsViewModel's own doc comment. All five keep their
        // existing Panels.Add below — only their Groups.Add entry moves.
        var adminLogs = new AdminLogsViewModel();
        // Admin Overrides is now the Points
        // Management panel, extended with free grants. Two pages for "give
        // a player something they didn't pay for" was one page too many.
        // no longer a placeholder. The registry CRUD
        // it drives (SkinPresetRegistry::AdminCreate/Update/Delete) was
        // always there; only the command surface was missing.
        var shopEditor = new ShopEditorViewModel(connection);
        // real now. Composes from an imported
        // snapshot rather than from nothing, so nothing the editor doesn't
        // model gets silently dropped.
        var dinoCreation = new DinoCreationViewModel(connection);
        // Admin griefer lookup — reads the server-wide kill
        // log. Distinct from the player-facing Dead Dinos panel, which can
        // only ever answer "how did MY dino die"; see
        // AdminKillfeedViewModel's own remarks for why a killer-indexed
        // source has to exist separately.
        var adminKillfeed = new AdminKillfeedViewModel(connection);

        // Reads back points_ledger.ndjson, which the server has been
        // writing since the point system shipped and nothing has ever read.
        var pointsHistory = new PointsHistoryViewModel(connection);

        var setup = new SetupViewModel(new SetupService());

        // Only exists when this build lets the player pick
        // a server — see LogoutViewModel's own remarks for why it is not
        // constructed-and-hidden on a baked-in build. Nullable rather than
        // always-present so the Groups entry below can leave it out
        // entirely.
        LogoutViewModel? logout = null;
        if (!CompanionEndpoint.UseBakedInServer)
        {
            logout = new LogoutViewModel();
            logout.LogoutToMenuRequested += () => LogoutToMenuRequested?.Invoke();
            logout.QuitToDesktopRequested += () => QuitToDesktopRequested?.Invoke();
        }

        Panels.Add(accountInfo);
        Panels.Add(creatorSelfService);
        Panels.Add(dinoStorage);
        Panels.Add(skins);
        Panels.Add(deadDinos);
        Panels.Add(map);
        Panels.Add(pointShop);
        Panels.Add(contentCreators);
        Panels.Add(skinShop);
        Panels.Add(contentCreatorSkins);
        Panels.Add(setup);
        Panels.Add(settingsPanel);
        Panels.Add(overlays);
        Panels.Add(adminContentCreators);
        Panels.Add(adminDataTransfer);
        Panels.Add(adminPlayerManagement);
        Panels.Add(dinoRestore);
        Panels.Add(chatLogs);
        Panels.Add(rcon);
        Panels.Add(serverLog);
        Panels.Add(modLog);
        Panels.Add(mixedLog);
        Panels.Add(pluginLogStream);
        Panels.Add(adminLogs);
        Panels.Add(shopEditor);
        Panels.Add(dinoCreation);
        Panels.Add(pointsHistory);
        Panels.Add(adminKillfeed);
        if (logout is not null) Panels.Add(logout);

        // Presentation-only grouping (see SidebarGroupViewModel's own
        // remarks) — 6 top-level sidebar entries. "Admin"'s own visibility
        // needs no AdminOnly flag of its own here: both its children are
        // already AdminOnly, so the group's derived IsVisible (any child
        // visible) naturally hides the whole category for a non-admin
        // session with zero duplicated gating logic.
        Groups.Add(new SidebarGroupViewModel("Account Info", "AccountCircle", isLeaf: true, new[] { (PanelViewModelBase)accountInfo }));
        // own top-level leaf entry, same shape as Account Info
        // above. Hidden for a non-creator session with no extra logic
        // needed here: SidebarGroupViewModel.IsVisible is already derived
        // from its child's own IsVisible, and CreatorSelfServiceViewModel.
        // IsVisible is already false until IsCreatorUnlocked flips true
        // (PanelViewModelBase's CreatorOnly/IsCreatorUnlocked gate) — same
        // "no separate gating logic to duplicate or drift out of sync"
        // property the Admin group already relies on.
        Groups.Add(new SidebarGroupViewModel("Creator Self-Service", "VideoAccount", isLeaf: true, new[] { (PanelViewModelBase)creatorSelfService }));
        // Icon strings here are IconKey resource-key names (see
        // Converters/IconKeyToGeometryConverter.cs and App.axaml's
        // Application.Resources "Icon"+key StreamGeometry entries) — not
        // font glyphs. The whole app moved off TextBlock+FontFamily="Segoe
        // Fluent Icons" after that font turned out to not be installed on
        // this machine (Windows 11 22H2+ only), which rendered every icon
        // as a blank tofu box regardless of codepoint. Vector Path
        // geometry has no such dependency.
        Groups.Add(new SidebarGroupViewModel("Dino Stuff", "HomeOutline", isLeaf: false, new PanelViewModelBase[] { dinoStorage, skins, deadDinos, map, overlays }));
        // skinShop/contentCreatorSkins deliberately have NO sidebar entry
        // of their own — reached only via the Point Shop's "Skins"/
        // "Content Creator Skins" cards (OpenSkinsRequested/
        // OpenContentCreatorSkinsRequested below). Both still live in
        // Panels (so SelectedPanel-based navigation and the AdminOnly/
        // CreatorOnly guards in this class still see them), just not in
        // any Groups list — a per-panel sidebar entry is optional, not
        // implied by membership in Panels; nothing else here assumes
        // every panel has one.
        Groups.Add(new SidebarGroupViewModel("Points", "CurrencyUsd", isLeaf: false, new PanelViewModelBase[] { pointShop, pointsHistory, contentCreators }));
        Groups.Add(new SidebarGroupViewModel("Admin", "ShieldAccountOutline", isLeaf: false, new PanelViewModelBase[] {
            dinoRestore, adminLogs, adminPlayerManagement, adminKillfeed, rcon,
            shopEditor, dinoCreation, adminContentCreators, adminDataTransfer
        }));
        // Settings' children are built as a list because the Log Out entry
        // is conditional — see above. Log Out goes last: it is the one
        // entry in this group that ends the session rather than changing
        // something about it.
        var settingsChildren = new List<PanelViewModelBase> { setup, settingsPanel };
        if (logout is not null) settingsChildren.Add(logout);
        Groups.Add(new SidebarGroupViewModel("Settings", "CogOutline", isLeaf: false, settingsChildren));

        _lastSafePanel = accountInfo;
        SelectedPanel = accountInfo;

        // Point Shop cross-panel wiring, composition-root style (same
        // "plain event, subscribed where the panels are actually
        // constructed" shape as the AdminOnly/CreatorOnly unlock logic
        // further down): a purchase shouldn't require a manual Refresh
        // click on Dino Storage to see the new slot, and the Skins/
        // Content Creator Skins cards need SOME way to switch
        // SelectedPanel without PointShopViewModel holding a direct
        // reference to either page's view model.
        // Point Shop cross-panel wiring, composition-root style (same
        // "plain event, subscribed where the panels are actually
        // constructed" shape as the AdminOnly/CreatorOnly unlock logic
        // further down): a purchase shouldn't require a manual Refresh
        // click on Dino Storage/Skins to see the new slot, and the Skins/
        // Content Creator Skins cards need SOME way to switch
        // SelectedPanel without PointShopViewModel holding a direct
        // reference to either page's view model.
        pointShop.StorageSlotPurchased += () => dinoStorage.RefreshCommand.Execute(null);
        // The Point Shop's "Skins" card now opens the
        // buy-only SkinShopViewModel, not the apply-only SkinsViewModel
        // directly (see both classes' own doc comments for why they split).
        pointShop.OpenSkinsRequested += () => SelectedPanel = skinShop;
        pointShop.OpenContentCreatorSkinsRequested += () => SelectedPanel = contentCreatorSkins;
        // A completed unlock only matters on the Skins page (where it'd
        // otherwise need a manual Refresh to show the new slots) — same
        // "cross-panel notification via a plain event" shape as
        // pointShop.StorageSlotPurchased above.
        skinShop.UnlockCompleted += () => skins.RefreshCommand.Execute(null);
        skinShop.ExtraSlotPurchased += () => skins.RefreshCommand.Execute(null);
        // Both reached ONLY via the Point Shop's cards — Back just
        // returns to it, same "plain event, wired at the composition
        // root" shape as everything else on this page.
        // skins itself has its own permanent "Dino Stuff" sidebar
        // entry and was never reached via the Point Shop, so it never
        // needed a Back button; that was wired here by mistake.
        // Moved to skinShop, which IS Point-Shop-only.
        skinShop.BackRequested += () => SelectedPanel = pointShop;
        contentCreatorSkins.BackRequested += () => SelectedPanel = pointShop;

        // Admin Logs landing page, same
        // "plain event, wired at the composition root" navigation shape as
        // the Point Shop wiring just above. Each card opens its existing
        // log view model; each log view model's own BackRequested
        // returns here.
        adminLogs.OpenChatLogsRequested += () => SelectedPanel = chatLogs;
        adminLogs.OpenServerLogRequested += () => SelectedPanel = serverLog;
        adminLogs.OpenModLogRequested += () => SelectedPanel = modLog;
        adminLogs.OpenMixedLogRequested += () => SelectedPanel = mixedLog;
        adminLogs.OpenPluginLogStreamRequested += () => SelectedPanel = pluginLogStream;
        chatLogs.BackRequested += () => SelectedPanel = adminLogs;
        serverLog.BackRequested += () => SelectedPanel = adminLogs;
        modLog.BackRequested += () => SelectedPanel = adminLogs;
        mixedLog.BackRequested += () => SelectedPanel = adminLogs;
        pluginLogStream.BackRequested += () => SelectedPanel = adminLogs;

        // Used to fully start/stop the
        // whole poll loop on every panel navigation (StartPolling/
        // StopPolling) — now the loop runs continuously from here on
        // (started once, right below), and navigation only throttles it
        // via IsActive. See MapViewModel's own header comment for why:
        // trail recording no longer has gaps when the Map panel isn't
        // open, and opening it no longer pays a cold-start lag.
        PropertyChanged += (_, e) => {
            if (e.PropertyName != nameof(SelectedPanel)) return;
            map.IsActive = SelectedPanel == map;
        };
        map.StartPolling();

        _connection.StateChanged += OnConnectionStateChanged;
        _connection.Pushed += OnPushed;
        // Server feature toggles -> panel visibility. Its own
        // subscription rather than piggybacking on the accountInfo.IsAdmin
        // PropertyChanged handler above — see ConnectionService.FeaturesChanged's
        // own comment for why that event wouldn't reliably refire here.
        _connection.FeaturesChanged += () =>
        {
            foreach (var panel in Panels)
                panel.ApplyFeatureState(_connection.Features);
        };

        _connection.Start();
    }

    /// <summary>
    /// Defense-in-depth gate for the content pane: <see cref="SelectedPanel"/>
    /// is what <c>ContentControl.Content</c> in MainWindow.axaml binds to
    /// directly, with no admin check of its own on that side at all — the
    /// ONLY thing standing between "session isn't an authenticated admin"
    /// and "admin panel's content is on screen" is this guard plus the
    /// sidebar's own container-visibility fix (see MainWindow.axaml). Both
    /// must independently hold for an AdminOnly panel to ever be
    /// unreachable — this one is authoritative regardless of how
    /// <see cref="SelectedPanel"/> ends up changing (mouse, keyboard,
    /// programmatic, or any future code path), so a bug in the view layer
    /// alone can never be enough to leak an admin panel's content again.
    /// </summary>
    partial void OnSelectedPanelChanged(PanelViewModelBase? value)
    {
        if (value is null) return;

        if (value.AdminOnly && !value.IsAdminUnlocked)
        {
            AppLogger.Warn($"Blocked selecting admin-only panel '{value.Title}' — " +
                            "current session is not a confirmed admin. Reverting selection.");
            SelectedPanel = _lastSafePanel;
            return;
        }

        if (value.CreatorOnly && !value.IsCreatorUnlocked)
        {
            AppLogger.Warn($"Blocked selecting creator-only panel '{value.Title}' — " +
                            "current session is not a confirmed content creator. Reverting selection.");
            SelectedPanel = _lastSafePanel;
            return;
        }

        _lastSafePanel = value;
    }

    partial void OnIsAdminSessionChanged(bool value)
    {
        foreach (var panel in Panels)
            if (panel.AdminOnly)
                panel.IsAdminUnlocked = value;

        // If admin status just dropped (AUTH came back non-admin, or the
        // session disconnected — see OnConnectionStateChanged below) while
        // an admin-only panel happened to be the active one, don't leave
        // its stale content sitting in the content pane: the panel just
        // vanished from the sidebar, but nothing else would otherwise force
        // SelectedPanel off of it.
        if (!value && SelectedPanel is { AdminOnly: true })
        {
            AppLogger.Info("Admin session ended while an admin-only panel was active — switching to Account Info.");
            SelectedPanel = _lastSafePanel;
        }
    }

    partial void OnIsCreatorSessionChanged(bool value)
    {
        foreach (var panel in Panels)
            if (panel.CreatorOnly)
                panel.IsCreatorUnlocked = value;

        // Same reasoning as OnIsAdminSessionChanged's own fallback above —
        // an admin removing this player as an affiliate mid-session
        // shouldn't leave the self-service panel's stale content visible.
        if (!value && SelectedPanel is { CreatorOnly: true })
        {
            AppLogger.Info("Creator session ended while the self-service panel was active — switching to Account Info.");
            SelectedPanel = _lastSafePanel;
        }
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        ConnectionStatusText = state switch
        {
            ConnectionState.Disconnected => "Disconnected",
            ConnectionState.Connecting => "Connecting…",
            ConnectionState.Connected => "Connected — linking…",
            ConnectionState.Authenticating => "Authenticating…",
            ConnectionState.Authenticated => "Connected",
            ConnectionState.AuthRejected => "Authentication rejected",
            ConnectionState.Reconnecting => "Reconnecting…",
            _ => ConnectionStatusText,
        };

        switch (state)
        {
            case ConnectionState.Connected:
                _linkCts?.Cancel();
                _linkCts = new CancellationTokenSource();
                _ = MaintainLinkAsync(_linkCts.Token);
                break;

            case ConnectionState.Disconnected:
            case ConnectionState.Reconnecting:
                _linkCts?.Cancel();
                IsAdminSession = false;
                _connection.IsAdminSession = false;
                IsCreatorSession = false;
                break;
        }
    }

    /// <summary>
    /// Drives the full link/auth sequence described in this class's own
    /// summary above. Runs until it either succeeds (AUTH returns ok=true)
    /// or the connection drops/is cancelled — a fresh call is started from
    /// <see cref="OnConnectionStateChanged"/> the next time the socket
    /// reaches Connected.
    /// </summary>
    private async Task MaintainLinkAsync(CancellationToken ct)
    {
        while (!ct.IsCancellationRequested)
        {
            if (!_credentials.Current.HasLinkedOnce)
            {
                bool identified;
                try
                {
                    identified = await TryIdentifyAsync(ct);
                }
                catch (OperationCanceledException)
                {
                    return;
                }

                if (!identified)
                {
                    AppLogger.Info("GET_MY_HASH: identity not resolvable yet (no matching game-server session found) — retrying shortly.");
                    try { await Task.Delay(IdentifyRetryDelay, ct); }
                    catch (OperationCanceledException) { return; }
                    continue;
                }
            }

            var cred = _credentials.Current;
            try
            {
                var resp = await _connection.AuthAsync(cred.SteamId64, cred.MumbleHash, cred.MachineHash, ct);
                if (resp.Ok)
                {
                    var isAdmin = resp.Data?["isAdmin"]?.GetValue<bool>() ?? false;
                    var hashSourceStr = resp.Data?["hashSource"]?.GetValue<string>();
                    if (!string.IsNullOrEmpty(hashSourceStr))
                    {
                        var hs = hashSourceStr.Equals("mumble", StringComparison.OrdinalIgnoreCase)
                            ? HashSource.Mumble
                            : HashSource.Machine;
                        _credentials.UpdateFromServer(cred.SteamId64, mumbleHash: null, hs);
                    }

                    IsAdminSession = isAdmin;
                    _connection.IsAdminSession = isAdmin;
                    AppLogger.Info($"Link sequence complete — authenticated, isAdmin={isAdmin}.");
                    return; // linked and authenticated — nothing further to do
                }

                // rejected. The record we had (or just bootstrapped)
                // is no longer trusted by the server; rotate and start
                // fresh rather than hammering the same rejected values.
                AppLogger.Warn("AUTH rejected — rotating credentials.ini and starting fresh.");
                _credentials.RotateAndStartFresh();
                try { await Task.Delay(AuthRejectedRetryDelay, ct); }
                catch (OperationCanceledException) { return; }
            }
            catch (OperationCanceledException)
            {
                return;
            }
            catch (Exception ex)
            {
                // Connection dropped mid-request — OnConnectionStateChanged
                // will cancel this token and a fresh attempt starts on the
                // next Connected transition.
                AppLogger.Warn("Link sequence interrupted (connection likely dropped mid-request)", ex);
                return;
            }
        }
    }

    /// <summary>
    /// Step 1 of the link sequence: GET_MY_HASH with our machine hash. On
    /// success (a SteamID actually resolved), persists steamId + mumbleHash
    /// + hashSource into credentials.ini and returns true. Returns false
    /// (not an error — just "not resolvable yet") when the presence
    /// registry can't match our IP to a live game session.
    /// </summary>
    private async Task<bool> TryIdentifyAsync(CancellationToken ct)
    {
        try
        {
            var resp = await _connection.GetMyHashAsync(_credentials.Current.MachineHash, ct);
            if (!resp.Ok || resp.Data is null) return false;

            var steamId = resp.Data["steamId"]?.GetValue<string>() ?? string.Empty;
            if (string.IsNullOrWhiteSpace(steamId)) return false;

            var mumbleHash = resp.Data["mumbleHash"]?.GetValue<string>();
            var hashSourceStr = resp.Data["hashSource"]?.GetValue<string>() ?? "machine";
            var hashSource = hashSourceStr.Equals("mumble", StringComparison.OrdinalIgnoreCase)
                ? HashSource.Mumble
                : HashSource.Machine;

            _credentials.UpdateFromServer(steamId, mumbleHash, hashSource);
            return true;
        }
        catch (OperationCanceledException)
        {
            throw;
        }
        catch
        {
            return false;
        }
    }

    private void OnPushed(CompanionPush push)
    {
        // No push-consuming panel exists yet (live plugin-log
        // tailing is still a TODO on PluginLogStreamViewModel). Intentionally
        // a no-op until that lands — kept here so the subscription/dispatch
        // point is already in place.
    }
}
