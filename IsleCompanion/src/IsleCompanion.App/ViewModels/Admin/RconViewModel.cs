using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Globalization;
using System.Linq;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// RCON — Game sub-panel. Relays through ADMIN_RCON_* companion
/// commands (mod_companion_server.cpp), which themselves relay to the
/// actual game server RCON via mod_rcon_client.h/.cpp. RconPassword never
/// reaches this app — see that file's own header notes.
///
/// Deliberately does NOT implement the Mumble/Ice sub-panel described
/// alongside this one — that's still blocked on
/// mod_ice_client.h being a stub, tracked
/// separately.
///
/// One-click design: each row in <see cref="Players"/> carries its own
/// Kick/Ban commands directly (rather than routing every action through a
/// single shared "selected player" field the way
/// AdminPlayerManagementViewModel's point-adjust panel (displayed as
/// "Points Management") does) — kick/ban
/// are single, final actions, so a per-row button reads faster than
/// select-then-fill-a-form-then-submit for the two most common actions.
/// Everything else (every other opcode, including a native-RCON Ban with
/// a real duration field) lives in the generic command runner further
/// down — <see cref="Commands"/>/<see cref="SelectedCommand"/>/
/// <see cref="ExecuteCommandCommand"/> — which routes through the raw
/// ADMIN_RCON_EXEC passthrough rather than a bespoke handler per opcode.
/// </summary>
public sealed partial class RconViewModel : PanelViewModelBase
{
    public override string Title => "RCON";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "RCON" };
    public override string IconKey => "WrenchOutline";
    public override bool AdminOnly => true;

    private readonly ConnectionService _connection;

    public ObservableCollection<RconPlayerInfo> Players { get; } = new();
    public ObservableCollection<BanRecordInfo> Bans { get; } = new();
    public ObservableCollection<RconCommandDef> Commands { get; } = new(RconCommandCatalog.All);

    [ObservableProperty] private bool _isLoadingPlayers;
    [ObservableProperty] private string? _playersErrorText;
    public bool HasPlayersError => !string.IsNullOrEmpty(PlayersErrorText);
    partial void OnPlayersErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasPlayersError));

    [ObservableProperty] private bool _isLoadingBans;
    [ObservableProperty] private string? _bansErrorText;
    public bool HasBansError => !string.IsNullOrEmpty(BansErrorText);
    partial void OnBansErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasBansError));

    /// <summary>Result of the most recent per-row Kick/Ban click — separate from PlayersErrorText (which is specifically for list-LOADING failures) so a successful ban/kick shows positive confirmation too, not just silence-on-success/error-on-failure.</summary>
    [ObservableProperty] private string? _playerActionStatusText;
    [ObservableProperty] private bool? _playerActionSucceeded;
    public bool ShowPlayerActionSuccess => PlayerActionSucceeded == true;
    public bool ShowPlayerActionFailure => PlayerActionSucceeded == false;
    partial void OnPlayerActionSucceededChanged(bool? value)
    {
        OnPropertyChanged(nameof(ShowPlayerActionSuccess));
        OnPropertyChanged(nameof(ShowPlayerActionFailure));
    }

    // ── Ban form (used together with whichever player row's Ban button was clicked) ──
    [ObservableProperty] private string _banReason = string.Empty;
    [ObservableProperty] private long _banDurationMinutes; // 0 = permanent

    // ── Announce ─────────────────────────────────────────────────────────
    [ObservableProperty] private string _announceMessage = string.Empty;
    [ObservableProperty] private bool _isAnnouncing;
    [ObservableProperty] private string? _announceStatusText;

    // ── Generic command runner — covers every opcode in RconCommandCatalog,
    // including ones (Announce/Kick/Ban/GetPlayerList/GetQueueStatus) that
    // already have nicer dedicated controls above; this is the "every rcon
    // command" catch-all. Routes through the existing raw ADMIN_RCON_EXEC
    // passthrough (mod_companion_server.cpp) — no new server-side command
    // was needed for this. ──────────────────────────────────────────────
    [ObservableProperty] private RconCommandDef? _selectedCommand = RconCommandCatalog.All.FirstOrDefault();
    [ObservableProperty] private RconPlayerInfo? _selectedCommandPlayer;
    [ObservableProperty] private string _commandFieldText = string.Empty;
    [ObservableProperty] private double _commandFieldNumber = 1;
    [ObservableProperty] private bool _isExecutingCommand;

    /// <summary>
    /// Result of the most recently executed generic command — this is the
    /// project owner's explicit ask ("I'd like ... to know it was successful"):
    /// every ExecuteCommand/PermaBan call updates this, success or
    /// failure, with the raw server response text included so e.g. a
    /// native Ban's actual RCON reply is visible, not just a checkmark.
    /// </summary>
    [ObservableProperty] private string? _lastCommandResultText;
    [ObservableProperty] private bool? _lastCommandSucceeded; // null = nothing run yet
    public bool ShowCommandResultSuccess => LastCommandSucceeded == true;
    public bool ShowCommandResultFailure => LastCommandSucceeded == false;
    partial void OnLastCommandSucceededChanged(bool? value)
    {
        OnPropertyChanged(nameof(ShowCommandResultSuccess));
        OnPropertyChanged(nameof(ShowCommandResultFailure));
    }

    partial void OnSelectedCommandChanged(RconCommandDef? value)
    {
        CommandFieldText = string.Empty;
        // Ban defaults to 1 second (a deliberately near-harmless default —
        // the project's own request, so a stray click of "Execute" doesn't
        // silently permaban someone; PermaBanCommand is the explicit,
        // separate action for duration 0).
        CommandFieldNumber = value?.IsBan == true ? 1 : 0;
        SelectedCommandPlayer = null;
        LastCommandResultText = null;
        LastCommandSucceeded = null;
        ExecuteCommandCommand.NotifyCanExecuteChanged();
        PermaBanCommand.NotifyCanExecuteChanged();
    }

    partial void OnSelectedCommandPlayerChanged(RconPlayerInfo? value)
    {
        ExecuteCommandCommand.NotifyCanExecuteChanged();
        PermaBanCommand.NotifyCanExecuteChanged();
    }

    partial void OnIsExecutingCommandChanged(bool value)
    {
        ExecuteCommandCommand.NotifyCanExecuteChanged();
        PermaBanCommand.NotifyCanExecuteChanged();
    }

    public RconViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state == ConnectionState.Authenticated)
        {
            _ = RefreshPlayersAsync();
            _ = RefreshBansAsync();
        }
    }

    [RelayCommand]
    private async Task RefreshPlayersAsync()
    {
        IsLoadingPlayers = true;
        PlayersErrorText = null;
        try
        {
            var resp = await _connection.AdminRconGetPlayerListAsync();
            if (!resp.Ok || resp.Data is null)
            {
                PlayersErrorText = resp.Error switch
                {
                    "NOT_ADMIN" => "Server does not currently consider this session an admin.",
                    "RCON_NOT_CONFIGURED" => "RCON is not configured on the server (bRconEnabled/RconPort/RconPassword in Game.ini).",
                    _ => $"Could not load the player list ({resp.Error ?? "unknown error"}).",
                };
                return;
            }

            var arr = resp.Data["players"]?.AsArray();
            var fetched = new List<RconPlayerInfo>();
            if (arr is not null)
            {
                foreach (var node in arr)
                {
                    if (node is System.Text.Json.Nodes.JsonObject obj)
                        fetched.Add(RconPlayerInfo.FromJson(obj));
                }
            }

            Players.Clear();
            foreach (var p in fetched.OrderBy(p => p.DisplayName, StringComparer.OrdinalIgnoreCase))
                Players.Add(p);
        }
        catch
        {
            PlayersErrorText = "Connection dropped while loading the player list.";
        }
        finally
        {
            IsLoadingPlayers = false;
        }
    }

    [RelayCommand]
    private async Task RefreshBansAsync()
    {
        IsLoadingBans = true;
        BansErrorText = null;
        try
        {
            var resp = await _connection.AdminRconListBansAsync();
            if (!resp.Ok || resp.Data is null)
            {
                BansErrorText = resp.Error == "NOT_ADMIN"
                    ? "Server does not currently consider this session an admin."
                    : $"Could not load the ban list ({resp.Error ?? "unknown error"}).";
                return;
            }

            var arr = resp.Data["bans"]?.AsArray();
            var fetched = new List<BanRecordInfo>();
            if (arr is not null)
            {
                foreach (var node in arr)
                {
                    if (node is System.Text.Json.Nodes.JsonObject obj)
                        fetched.Add(BanRecordInfo.FromJson(obj));
                }
            }

            Bans.Clear();
            foreach (var b in fetched) Bans.Add(b);
        }
        catch
        {
            BansErrorText = "Connection dropped while loading the ban list.";
        }
        finally
        {
            IsLoadingBans = false;
        }
    }

    /// <summary>One-click kick — no confirmation dialog by design; IsBusy on the row gives immediate feedback and prevents a double-click double-submit.</summary>
    [RelayCommand]
    private async Task KickAsync(RconPlayerInfo? player)
    {
        if (player is null || player.IsBusy) return;
        player.IsBusy = true;
        PlayerActionStatusText = null;
        PlayerActionSucceeded = null;
        try
        {
            var resp = await _connection.AdminRconKickPlayerAsync(player.SteamId, "Kicked via companion app");
            if (resp.Ok)
            {
                PlayerActionSucceeded = true;
                PlayerActionStatusText = $"Kicked {player.DisplayName}.";
                await RefreshPlayersAsync();
            }
            else
            {
                PlayerActionSucceeded = false;
                PlayerActionStatusText = $"Kick failed for {player.DisplayName}: {resp.Error ?? "unknown error"}";
            }
        }
        catch
        {
            PlayerActionSucceeded = false;
            PlayerActionStatusText = "Connection dropped while kicking.";
        }
        finally
        {
            player.IsBusy = false;
        }
    }

    /// <summary>Ban + immediate kick. Uses whatever's currently in BanReason/BanDurationMinutes — set those before clicking a row's Ban button (the view's per-row Ban button binds to this same command; the reason/duration fields sit above the list, shared across rows, since typing a fresh reason per click is the normal flow anyway).</summary>
    [RelayCommand]
    private async Task BanAsync(RconPlayerInfo? player)
    {
        if (player is null || player.IsBusy) return;
        player.IsBusy = true;
        PlayerActionStatusText = null;
        PlayerActionSucceeded = null;
        try
        {
            var reason = string.IsNullOrWhiteSpace(BanReason) ? "Banned via companion app" : BanReason.Trim();
            var resp = await _connection.AdminRconBanPlayerAsync(player.SteamId, reason, BanDurationMinutes);
            if (resp.Ok)
            {
                var kicked = resp.Data?["kicked"]?.GetValue<bool>() ?? false;
                PlayerActionSucceeded = true;
                PlayerActionStatusText = kicked
                    ? $"Banned and kicked {player.DisplayName}."
                    : $"Ban saved for {player.DisplayName} (they weren't online to kick — will be enforced on reconnect).";
                BanReason = string.Empty;
                BanDurationMinutes = 0;
                await RefreshPlayersAsync();
                await RefreshBansAsync();
            }
            else
            {
                PlayerActionSucceeded = false;
                PlayerActionStatusText = $"Ban failed for {player.DisplayName}: {resp.Error ?? "unknown error"}";
            }
        }
        catch
        {
            PlayerActionSucceeded = false;
            PlayerActionStatusText = "Connection dropped while banning.";
        }
        finally
        {
            player.IsBusy = false;
        }
    }

    [RelayCommand]
    private async Task UnbanAsync(BanRecordInfo? ban)
    {
        if (ban is null) return;
        try
        {
            var resp = await _connection.AdminRconUnbanPlayerAsync(ban.SteamId);
            if (resp.Ok)
                await RefreshBansAsync();
            else
                BansErrorText = $"Unban failed: {resp.Error ?? "unknown error"}";
        }
        catch
        {
            BansErrorText = "Connection dropped while unbanning.";
        }
    }

    private bool CanAnnounce() => !IsAnnouncing && !string.IsNullOrWhiteSpace(AnnounceMessage);

    [RelayCommand(CanExecute = nameof(CanAnnounce))]
    private async Task AnnounceAsync()
    {
        IsAnnouncing = true;
        AnnounceStatusText = null;
        try
        {
            var resp = await _connection.AdminRconAnnounceAsync(AnnounceMessage.Trim());
            if (resp.Ok)
            {
                AnnounceStatusText = "Sent.";
                AnnounceMessage = string.Empty;
            }
            else
            {
                AnnounceStatusText = $"Failed: {resp.Error ?? "unknown error"}";
            }
        }
        catch
        {
            AnnounceStatusText = "Connection dropped while sending.";
        }
        finally
        {
            IsAnnouncing = false;
        }
    }

    partial void OnAnnounceMessageChanged(string value) => AnnounceCommand.NotifyCanExecuteChanged();

    private bool CanExecuteCommand() =>
        !IsExecutingCommand && SelectedCommand is not null &&
        (!SelectedCommand.PlayerRequired || SelectedCommandPlayer is not null);

    [RelayCommand(CanExecute = nameof(CanExecuteCommand))]
    private Task ExecuteCommandAsync() => RunCommandAsync(durationOverride: null);

    private bool CanPermaBan() => CanExecuteCommand() && SelectedCommand?.IsBan == true;

    /// <summary>Same as ExecuteCommand but forces duration=0 regardless of what's in the number field — the project's requested dedicated "perma ban" action, separate from the default-to-1-second normal Ban click.</summary>
    [RelayCommand(CanExecute = nameof(CanPermaBan))]
    private Task PermaBanAsync() => RunCommandAsync(durationOverride: 0);

    private async Task RunCommandAsync(double? durationOverride)
    {
        var cmd = SelectedCommand;
        if (cmd is null) return;
        if (cmd.PlayerRequired && SelectedCommandPlayer is null) return;

        string args = cmd.Shape switch
        {
            RconArgShape.None => string.Empty,
            RconArgShape.Text => CommandFieldText.Trim(),
            RconArgShape.OptionalText => CommandFieldText.Trim(),
            RconArgShape.Number => CommandFieldNumber.ToString(CultureInfo.InvariantCulture),
            RconArgShape.PlayerOnly => SelectedCommandPlayer?.SteamId ?? string.Empty,
            RconArgShape.PlayerOptional => SelectedCommandPlayer?.SteamId ?? string.Empty,
            RconArgShape.PlayerReason => $"{SelectedCommandPlayer!.SteamId},{CommandFieldText.Trim()}",
            RconArgShape.PlayerReasonDuration =>
                $"{SelectedCommandPlayer!.SteamId},{CommandFieldText.Trim()}," +
                (durationOverride ?? CommandFieldNumber).ToString(CultureInfo.InvariantCulture),
            RconArgShape.PlayerMessage => $"{SelectedCommandPlayer!.SteamId},{CommandFieldText.Trim()}",
            _ => string.Empty,
        };

        IsExecutingCommand = true;
        LastCommandResultText = null;
        LastCommandSucceeded = null;
        try
        {
            var resp = await _connection.AdminRconExecAsync(cmd.Opcode, args);
            if (resp.Ok)
            {
                var raw = resp.Data?["raw"]?.GetValue<string>();
                LastCommandSucceeded = true;
                LastCommandResultText = string.IsNullOrEmpty(raw)
                    ? $"{cmd.Name} — sent successfully (server returned no response body)."
                    : $"{cmd.Name} — sent successfully:\n{raw}";

                // Player-affecting or list-affecting commands: refresh so
                // the panel reflects the change right away. A native Ban
                // here won't show in the Bans card (that's BanRegistry-only,
                // see mod_companion_bans.h) but IS worth a player-list
                // refresh since it likely disconnected them.
                if (cmd.UsesPlayer || cmd.Opcode == 0x40)
                    await RefreshPlayersAsync();
            }
            else
            {
                LastCommandSucceeded = false;
                LastCommandResultText = $"{cmd.Name} — failed: {resp.Error ?? "unknown error"}";
            }
        }
        catch
        {
            LastCommandSucceeded = false;
            LastCommandResultText = $"{cmd.Name} — connection dropped while sending.";
        }
        finally
        {
            IsExecutingCommand = false;
        }
    }
}
