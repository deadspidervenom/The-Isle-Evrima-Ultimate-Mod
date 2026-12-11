using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Text.Json.Nodes;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// Admin "MySQL Transfer" page. Moves one data
/// group at a time between the server's raw data\ files and MySQL, in either
/// direction. The app is UI only: it lists the groups, sends
/// ADMIN_TRANSFER_DATA_GROUP / ADMIN_CONFIRM_DELETE_SOURCE and shows what the
/// server reports. Every read, merge and write happens in the mod
/// (mod_data_transfer.cpp and the per-group registries).
///
/// Shape, following the handoff's confirmed requirements:
///  * Never silently overwrites — the server reports each group as
///    moved / merged / identical / skipped / failed, shown here verbatim.
///  * More than one skipped/failed item → the server writes an itemised
///    report file and sends only its path, shown here as selectable
///    text, because the app can't open a file on the server's machine.
///  * Delete-after-transfer is a SEPARATE second step ( option (a)): once a
///    transfer finishes, the server offers to delete the items that are now
///    safely at the destination, and this page asks. A skipped or failed item
///    is never offered for deletion.
///
/// No shared dialog service exists in this app, so the delete question is an
/// inline bar on the group's own card — same precedent as
/// <see cref="AdminContentCreatorsViewModel"/>'s delete confirm.
///
/// One transfer at a time: while any group is running every button is
/// disabled (the server serialises transfers anyway, so a second click could
/// only queue behind the first with no visible reason).
///
/// Delete-prompt persistence: the server keeps an unanswered prompt until the
/// next transfer of that group, but this page does NOT remember one across an
/// app restart or reconnect. Re-running the same transfer brings it back —
/// items already at the destination come back as "identical", and identical
/// items are deletable too — so nothing is ever stranded.
/// </summary>
public sealed partial class AdminDataTransferViewModel : PanelViewModelBase
{
    public override string Title => "MySQL Transfer";
    // The server gates all three ADMIN_*_DATA_* commands on this feature —
    // see mod_companion_server.cpp's kCommandFeatures. Meaningless without a
    // MySQL side to move to or from.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "MySQLMirroring" };
    public override string IconKey => "ArchiveOutline";
    public override bool AdminOnly => true;

    private const string DirToMysql = "file_to_mysql";
    private const string DirToFiles = "mysql_to_file";

    private readonly ConnectionService _connection;

    public ObservableCollection<DataGroupRowViewModel> Groups { get; } = new();

    [ObservableProperty] private bool _isLoading;
    [ObservableProperty] private bool _isBusy;
    [ObservableProperty] private string? _errorText;
    public bool HasError => !string.IsNullOrEmpty(ErrorText);
    partial void OnErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasError));

    public AdminDataTransferViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;
    }

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state == ConnectionState.Authenticated)
            _ = RefreshAsync();
    }

    private void SetBusy(bool busy)
    {
        IsBusy = busy;
        foreach (var g in Groups) g.CanAct = !busy;
        RefreshCommand.NotifyCanExecuteChanged();
    }

    // ── Listing ─────────────────────────────────────────────────────────

    private bool CanRefresh() => !IsBusy && !IsLoading;

    [RelayCommand(CanExecute = nameof(CanRefresh))]
    private async Task RefreshAsync()
    {
        IsLoading = true;
        ErrorText = null;
        RefreshCommand.NotifyCanExecuteChanged();
        try
        {
            var resp = await _connection.AdminListDataGroupsAsync();
            if (!resp.Ok || resp.Data is null)
            {
                ErrorText = DescribeError(resp, "Could not load the data groups.");
                return;
            }
            MergeGroups(resp.Data["groups"]?.AsArray());
        }
        catch
        {
            ErrorText = "Connection dropped while loading the data groups.";
        }
        finally
        {
            IsLoading = false;
            RefreshCommand.NotifyCanExecuteChanged();
        }
    }

    /// <summary>
    /// Updates counts in place rather than rebuilding the list, so a finished
    /// transfer's summary, report path and delete prompt survive the refresh
    /// that follows it.
    /// </summary>
    private void MergeGroups(JsonArray? arr)
    {
        var seen = new HashSet<string>();
        if (arr is not null)
        {
            foreach (var node in arr)
            {
                if (node is not JsonObject obj) continue;
                var id = (string?)obj["id"];
                if (string.IsNullOrEmpty(id)) continue;
                seen.Add(id);

                var row = Groups.FirstOrDefault(g => g.Id == id);
                if (row is null)
                {
                    row = new DataGroupRowViewModel(id) { CanAct = !IsBusy };
                    Groups.Add(row);
                }
                row.Label = (string?)obj["label"] ?? id;
                row.Description = (string?)obj["description"] ?? string.Empty;
                row.FileCount = (long?)obj["fileCount"] ?? -1;
                row.MysqlCount = (long?)obj["mysqlCount"] ?? -1;
            }
        }
        for (int i = Groups.Count - 1; i >= 0; i--)
            if (!seen.Contains(Groups[i].Id)) Groups.RemoveAt(i);
    }

    // ── Transfer ────────────────────────────────────────────────────────

    [RelayCommand]
    private Task TransferToMysqlAsync(DataGroupRowViewModel? row) => RunTransferAsync(row, DirToMysql);

    [RelayCommand]
    private Task TransferToFilesAsync(DataGroupRowViewModel? row) => RunTransferAsync(row, DirToFiles);

    private async Task RunTransferAsync(DataGroupRowViewModel? row, string direction)
    {
        if (row is null || IsBusy) return;

        SetBusy(true);
        row.ClearResult();
        row.IsRunning = true;
        try
        {
            var resp = await _connection.AdminTransferDataGroupAsync(row.Id, direction);
            if (!resp.Ok || resp.Data is null)
            {
                row.ErrorText = DescribeError(resp, "The transfer failed on the server.");
                return;
            }

            var d = resp.Data;
            int moved = (int?)d["moved"] ?? 0;
            int merged = (int?)d["merged"] ?? 0;
            int identical = (int?)d["identical"] ?? 0;
            int skipped = (int?)d["skipped"] ?? 0;
            int failed = (int?)d["failed"] ?? 0;
            int deletable = (int?)d["deletableCount"] ?? 0;
            bool deletePending = (bool?)d["deletePending"] ?? false;
            string reportPath = (string?)d["reportPath"] ?? string.Empty;
            string singleDetail = (string?)d["singleDetail"] ?? string.Empty;

            var summary = $"Moved {moved:N0} · Merged {merged:N0} · Identical {identical:N0} · " +
                          $"Skipped {skipped:N0} · Failed {failed:N0}";
            if (skipped + failed > 0)
                summary += "\nSkipped and failed items were left exactly as they were.";
            if (moved + merged + identical == 0 && skipped + failed == 0)
                summary = "Nothing to transfer — the source side has no data for this group.";
            // More than one skipped/failed item → the server wrote an itemised report and sent its path.
            // Exactly one → no file; the server sends that one item's description instead.
            if (!string.IsNullOrEmpty(reportPath))
                row.ReportPath = reportPath;
            else if (!string.IsNullOrEmpty(singleDetail))
                summary += "\n" + singleDetail;

            row.SummaryText = summary;

            if (deletePending && deletable > 0)
            {
                var source = direction == DirToMysql ? "the files" : "MySQL";
                row.PendingDeletePrompt =
                    $"Delete the {deletable:N0} item(s) that are now safely at the destination from {source}? " +
                    "Skipped or failed items are never deleted.";
                row.HasPendingDelete = true;
            }
        }
        catch
        {
            // SendAsync throws on a dropped connection AND on timing out. The
            // server may well still be working, so don't claim it failed.
            row.ErrorText = "No response from the server — the transfer may still be running. " +
                            "Wait a moment, then Refresh to see the new counts.";
        }
        finally
        {
            row.IsRunning = false;
            SetBusy(false);
        }

        await RefreshAsync();
    }

    // ── Delete the source (second step) ─────────────────────────────────

    [RelayCommand]
    private Task DeleteSourceAsync(DataGroupRowViewModel? row) => ResolveDeleteAsync(row, confirm: true);

    [RelayCommand]
    private Task KeepSourceAsync(DataGroupRowViewModel? row) => ResolveDeleteAsync(row, confirm: false);

    private async Task ResolveDeleteAsync(DataGroupRowViewModel? row, bool confirm)
    {
        if (row is null || IsBusy) return;

        SetBusy(true);
        row.IsRunning = true;
        row.ErrorText = null;
        try
        {
            var resp = await _connection.AdminConfirmDeleteSourceAsync(row.Id, confirm);
            if (!resp.Ok)
            {
                if (resp.Error == "NOTHING_PENDING")
                {
                    row.HasPendingDelete = false;
                    row.ErrorText = "That delete question is no longer pending on the server. " +
                                    "Run the transfer again to get it back.";
                }
                else
                {
                    row.ErrorText = DescribeError(resp, "The delete failed on the server.");
                }
                return;
            }

            row.HasPendingDelete = false;
            if (confirm)
            {
                int deleted = (int?)resp.Data?["deleted"] ?? 0;
                int pending = (int?)resp.Data?["pending"] ?? 0;
                row.SummaryText = (row.SummaryText ?? string.Empty) +
                    $"\nDeleted {deleted:N0} of {pending:N0} item(s) from the source." +
                    (deleted < pending ? " The rest could not be removed and are still there." : string.Empty);
            }
            else
            {
                row.SummaryText = (row.SummaryText ?? string.Empty) + "\nSource left in place.";
            }
        }
        catch
        {
            row.ErrorText = "No response from the server — the delete may or may not have happened. " +
                            "Refresh to see the current counts.";
        }
        finally
        {
            row.IsRunning = false;
            SetBusy(false);
        }

        await RefreshAsync();
    }

    // ── Errors ──────────────────────────────────────────────────────────

    private static string DescribeError(CompanionResponse resp, string fallback)
    {
        var serverMessage = (string?)resp.Data?["message"];
        return resp.Error switch
        {
            "NOT_ADMIN" => "Server does not currently consider this session an admin.",
            "FEATURE_DISABLED" => "MySQL mirroring is turned off on the server.",
            "BAD_REQUEST" => "The server did not recognise that group or direction — try Refresh.",
            // The server states the concrete reason (MySQL unreachable, mirroring
            // off, a table it couldn't read…). Nothing was changed in that case.
            "TRANSFER_FAILED" => string.IsNullOrEmpty(serverMessage)
                ? "The transfer failed on the server. Nothing was changed."
                : serverMessage + " Nothing was changed.",
            _ => fallback,
        };
    }
}

/// <summary>
/// One card on the Transfer page — one data group, plus the outcome of its
/// most recent transfer. Plain observable state; all commands live on
/// <see cref="AdminDataTransferViewModel"/> and receive this as their parameter.
/// </summary>
public sealed partial class DataGroupRowViewModel : ObservableObject
{
    public DataGroupRowViewModel(string id) { Id = id; _label = id; }

    public string Id { get; }

    [ObservableProperty] private string _label;
    [ObservableProperty] private string _description = string.Empty;

    // -1 = the server couldn't determine it (e.g. MySQL unreachable) — shown as "—", never as 0.
    [ObservableProperty] private long _fileCount = -1;
    [ObservableProperty] private long _mysqlCount = -1;
    public string CountsText =>
        $"Files: {(FileCount < 0 ? "—" : FileCount.ToString("N0"))}   ·   MySQL: {(MysqlCount < 0 ? "—" : MysqlCount.ToString("N0"))}";
    partial void OnFileCountChanged(long value) => OnPropertyChanged(nameof(CountsText));
    partial void OnMysqlCountChanged(long value) => OnPropertyChanged(nameof(CountsText));

    // False while ANY group is busy (set by the panel) — disables every transfer/delete button.
    [ObservableProperty] private bool _canAct = true;
    // True only for the group actually running, to show its "working…" line.
    [ObservableProperty] private bool _isRunning;

    [ObservableProperty] private string? _summaryText;
    public bool HasSummary => !string.IsNullOrEmpty(SummaryText);
    partial void OnSummaryTextChanged(string? value) => OnPropertyChanged(nameof(HasSummary));

    [ObservableProperty] private string? _reportPath;
    public bool HasReport => !string.IsNullOrEmpty(ReportPath);
    partial void OnReportPathChanged(string? value) => OnPropertyChanged(nameof(HasReport));

    [ObservableProperty] private string? _errorText;
    public bool HasError => !string.IsNullOrEmpty(ErrorText);
    partial void OnErrorTextChanged(string? value) => OnPropertyChanged(nameof(HasError));

    [ObservableProperty] private bool _hasPendingDelete;
    [ObservableProperty] private string _pendingDeletePrompt = string.Empty;

    public void ClearResult()
    {
        SummaryText = null;
        ReportPath = null;
        ErrorText = null;
        HasPendingDelete = false;
        PendingDeletePrompt = string.Empty;
    }
}
