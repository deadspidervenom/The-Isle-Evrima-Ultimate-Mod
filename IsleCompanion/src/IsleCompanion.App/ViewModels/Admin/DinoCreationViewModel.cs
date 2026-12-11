using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Text.Json.Nodes;
using System.Threading.Tasks;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Models;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// compose a dino and either apply it to a player
/// directly or leave it for them as an admin gift.
///
/// A standalone editor: the fields start blank and can be filled in by
/// hand. Import is a convenience, not a prerequisite.
///
/// ── How import and hand-editing coexist ──
///
/// A DinoFullSnapshot has around forty fields: ancestry, the whole
/// customizer, mutations, bleeding damages, mate references. This editor
/// shows the handful worth changing when handing someone a dino, and if it
/// REBUILT the JSON from only those, an imported dino would silently lose
/// its customizer on the way through.
///
/// So an import is kept verbatim as a base and the edited fields are
/// patched onto a clone of it. With no import there is no base, and the
/// snapshot is built from the shown fields alone — which is correct,
/// because there is nothing else to preserve. Same code path either way:
/// patch-onto-base, where the base is `{}` when nothing was imported.
/// </summary>
public sealed partial class DinoCreationViewModel : PanelViewModelBase
{
    public override string Title => "Dino Creation";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "DinoRestore" };
    // Was "EggOutline", which is not in App.axaml's icon dictionary —
    // the key is looked up as "Icon" + IconKey and a miss renders nothing,
    // silently. "Dna" is the key the placeholder used and is defined.
    public override string IconKey => "Dna";
    public override bool AdminOnly => true;

    private readonly ConnectionService _connection;

    /// <summary>
    /// The imported snapshot, kept whole. Edits are applied onto a clone of
    /// this at save time rather than the editor being the source of truth.
    /// </summary>
    private JsonObject? _baseSnapshot;

    public ObservableCollection<KnownPlayerInfo> Players { get; } = new();
    [ObservableProperty] private KnownPlayerInfo? _selectedPlayer;

    [ObservableProperty] private string _importedFrom = string.Empty;

    /// <summary>Only for the "cleared the import" affordance — the editor works without one.</summary>
    public bool HasImport => _baseSnapshot is not null;

    /// <summary>
    /// EVERY field of a DinoFullSnapshot, from the same catalog Dino
    /// Restore uses.
    ///
    /// This panel previously exposed seven hand-picked fields, which
    /// was not parity with Dino Restore and meant most of a dino simply
    /// could not be composed. The catalog was private to the restore panel;
    /// it now lives in Models/SnapshotFieldCatalog.cs and both use it, so
    /// neither can gain a field the other lacks.
    /// </summary>
    public ObservableCollection<EditableSnapshotField> EditableFields { get; } = new();

    /// <summary>
    /// Whether the 125-field editor is realised in the visual tree.
    ///
    /// This is the difference between this panel and every other one
    /// with a player dropdown. AdminDinoRestoreView keeps the identical
    /// field list behind IsVisible="{Binding HasSnapshotLoaded}", so it is
    /// COLLAPSED until a snapshot is picked — and collapsed controls are
    /// never measured or arranged. This panel showed it unconditionally and
    /// filled it in the constructor, so 125 items (17 of them ComboBoxes
    /// bound to a 40-entry mutation list) sat permanently realised in a
    /// non-virtualising WrapPanel, in the same ScrollViewer as the player
    /// dropdown. Opening that dropdown re-runs layout over all of it.
    ///
    /// Starts collapsed, one click to open. The editor is still standalone
    /// — the fields are there, blank and complete, the moment you expand.
    /// </summary>
    [ObservableProperty] private bool _fieldsExpanded;

    public string FieldsHeader => $"All fields ({EditableFields.Count})";

    /// <summary>
    /// The snapshot the fields read from and write back into. Starts as an
    /// empty object so a blank editor is a valid starting point; an import
    /// replaces it wholesale, which is what carries over the fields the
    /// catalog doesn't cover.
    /// </summary>
    private JsonObject _working = new();

    [ObservableProperty] private bool _isBusy;
    [ObservableProperty] private string _statusText =
        "Fill in the fields, or import a snapshot to start from an existing dino.";

    public DinoCreationViewModel(ConnectionService connection)
    {
        _connection = connection;
        _connection.StateChanged += OnConnectionStateChanged;
        // Same gap as AdminDinoRestoreViewModel's
        // "Save as Gift" — "assign" writes into DinoStorage even though
        // this whole panel is gated on DinoRestore; "apply" (direct to
        // live pawn) doesn't touch storage and stays unaffected.
        _connection.FeaturesChanged += OnFeaturesChanged;

        // Blank but complete: every catalog field present, all at their
        // defaults. That is what makes this a standalone editor rather than
        // something that only works after an import.
        ReloadFields();
    }

    private void OnFeaturesChanged()
    {
        OnPropertyChanged(nameof(IsAssignAsGiftVisible));
        AssignAsGiftCommand.NotifyCanExecuteChanged();
    }

    /// <summary>Hides "Assign as Gift" when DinoStorage is off — greying alone isn't
    /// enough since the surrounding explanation text would still be visible.</summary>
    public bool IsAssignAsGiftVisible => !_connection.Features.TryGetValue("DinoStorage", out var v) || v;

    private void OnConnectionStateChanged(ConnectionState state)
    {
        if (state == ConnectionState.Authenticated) _ = RefreshPlayersAsync();
    }

    [RelayCommand]
    private async Task RefreshPlayersAsync()
    {
        if (_connection.State != ConnectionState.Authenticated) return;
        try
        {
            // Same call and same parse as Admin Overrides — ADMIN_LIST_PLAYERS
            // with KnownPlayerInfo.FromJson. There is no ParseList helper; the
            // loop is the convention here.
            var resp = await _connection.AdminListPlayersAsync();
            if (!resp.Ok || resp.Data?["players"]?.AsArray() is not JsonArray arr) return;

            var rows = new List<KnownPlayerInfo>();
            foreach (var node in arr)
                if (node is JsonObject o) rows.Add(KnownPlayerInfo.FromJson(o));

            rows = rows.OrderBy(p => p.DisplayName.Length == 0)
                       .ThenBy(p => p.DisplayName, StringComparer.OrdinalIgnoreCase)
                       .ToList();

            Dispatcher.UIThread.Post(() =>
            {
                // Was Clear() then re-add on every connection state
                // change. That nulls SelectedPlayer and re-fires the whole
                // binding chain each time — and a server that is refusing
                // connections produces a reconnect loop, so it fired
                // repeatedly, potentially with the dropdown open.
                //
                // Nothing to do when the roster is unchanged, which is the
                // normal case on a reconnect.
                if (Players.Count == rows.Count &&
                    Players.Select(p => p.SteamId).SequenceEqual(rows.Select(p => p.SteamId)))
                    return;

                var keep = SelectedPlayer?.SteamId;
                Players.Clear();
                foreach (var p in rows) Players.Add(p);

                // Re-select by SteamId rather than by reference: these are
                // fresh objects from the response, so the old instance is
                // never in the new list.
                if (keep is not null)
                    SelectedPlayer = Players.FirstOrDefault(p => p.SteamId == keep);
            });
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[DinoCreation] Loading players failed", ex);
        }
    }

    /// <summary>
    /// Loads a snapshot .json chosen by the admin. Client-side only — the
    /// server is never asked for it, so any exported or hand-edited
    /// snapshot works as a base.
    /// </summary>
    public void LoadSnapshotJson(string fileName, string json)
    {
        JsonNode? parsed;
        try { parsed = JsonNode.Parse(json); }
        catch (Exception ex)
        {
            AppLogger.Warn($"[DinoCreation] Import of {fileName} failed to parse", ex);
            StatusText = $"{fileName} isn't valid JSON.";
            return;
        }

        if (parsed is not JsonObject obj)
        {
            StatusText = $"{fileName} isn't a snapshot object.";
            return;
        }

        // classPath is the one field nothing can be done without — it's what
        // decides the species, and the server rejects a snapshot missing it.
        var cls = obj["classPath"]?.GetValue<string>() ?? string.Empty;
        if (string.IsNullOrWhiteSpace(cls))
        {
            StatusText = $"{fileName} has no classPath — that isn't a dino snapshot.";
            return;
        }

        _baseSnapshot = obj;
        _working = obj.DeepClone().AsObject();
        ReloadFields();

        ImportedFrom = fileName;
        // Opened on import: an admin who just loaded a dino wants to see it.
        // Left closed on a blank start, where there is nothing to read yet
        // and the cost of realising 125 fields buys nothing.
        FieldsExpanded = true;
        OnPropertyChanged(nameof(HasImport));
        StatusText = $"Imported {fileName}. Fields not shown here are kept as they were.";
    }

    /// <summary>
    /// The imported snapshot with the edited fields written over it.
    ///
    /// A clone, so repeated saves always patch the ORIGINAL import rather
    /// than compounding onto a previous save's output.
    /// </summary>
    /// <summary>Re-reads every catalog field out of the working snapshot.</summary>
    private void ReloadFields()
    {
        // Timed, because "the panel feels slow" and "the panel is hung" look
        // identical from outside and this is the only expensive thing here.
        var sw = System.Diagnostics.Stopwatch.StartNew();

        EditableFields.Clear();
        foreach (var field in SnapshotFieldCatalog.Build())
        {
            field.LoadFrom(_working);
            EditableFields.Add(field);
        }

        AppLogger.Info($"[DinoCreation] Rebuilt {EditableFields.Count} editable field(s) in {sw.ElapsedMilliseconds} ms.");
        OnPropertyChanged(nameof(FieldsHeader));
        OnPropertyChanged(nameof(ClassPath));
        ApplyDirectCommand.NotifyCanExecuteChanged();
        AssignAsGiftCommand.NotifyCanExecuteChanged();
    }

    /// <summary>
    /// classPath, read back out of the fields rather than held separately.
    /// It is the one value the panel needs for its own enablement check,
    /// and duplicating it into a property would give two places for it to
    /// disagree with what will actually be sent.
    /// </summary>
    public string ClassPath =>
        _working["classPath"]?.GetValue<string>() ?? string.Empty;

    private string? BuildSnapshotJson()
    {
        // No import: start from an empty object and let the fields below
        // define the whole snapshot. Same path as the imported case, which
        // is why there is no second builder to keep in step.
        // Every field writes itself back into the working snapshot, so
        // anything the catalog doesn't cover — and anything an import
        // brought along — is still there untouched.
        var o = _working;
        foreach (var field in EditableFields) field.SaveInto(o);

        // The server needs these and an imported snapshot already has them;
        // a hand-built one would not. Set only when absent so an import's
        // own values are never overwritten.
        if (o["capturedAtMs"] is null)
            o["capturedAtMs"] = (long)DateTimeOffset.UtcNow.ToUnixTimeMilliseconds();
        if (o["captureReason"] is null)
            o["captureReason"] = "admin_created";

        return o.ToJsonString();
    }

    /// <summary>
    /// A species and a player are the only hard requirements — everything
    /// else has a defensible zero. The server rejects a snapshot with no
    /// classPath, so checking it here turns a round trip into a disabled
    /// button.
    /// </summary>
    /// <summary>
    /// A player is the hard requirement here. classPath is checked at
    /// SUBMIT time rather than in CanExecute, because it now lives in the
    /// working snapshot and only lands there when the field writes itself
    /// back — a CanExecute reading it would be stale until something else
    /// happened to re-evaluate.
    /// </summary>
    private bool CanSubmit() => !IsBusy && SelectedPlayer is not null;
    private bool CanAssignAsGift() => CanSubmit() && IsAssignAsGiftVisible;

    partial void OnIsBusyChanged(bool value)
    {
        ApplyDirectCommand.NotifyCanExecuteChanged();
        AssignAsGiftCommand.NotifyCanExecuteChanged();
    }

    /// <summary>Drops the imported base so the next save builds from the fields alone.</summary>
    [RelayCommand]
    private void ClearImport()
    {
        _baseSnapshot = null;
        _working = new JsonObject();
        ReloadFields();
        ImportedFrom = string.Empty;
        OnPropertyChanged(nameof(HasImport));
        StatusText = "Import cleared — the snapshot will be built from the fields above.";
    }

    partial void OnSelectedPlayerChanged(KnownPlayerInfo? value)
    {
        // Timed for the same reason. If a selection ever takes a noticeable
        // time again, this says whether the cost is here or in the layout
        // pass the selection triggers — two very different fixes.
        var sw = System.Diagnostics.Stopwatch.StartNew();

        ApplyDirectCommand.NotifyCanExecuteChanged();
        AssignAsGiftCommand.NotifyCanExecuteChanged();

        if (sw.ElapsedMilliseconds > 50)
            AppLogger.Warn($"[DinoCreation] Player selection handler took {sw.ElapsedMilliseconds} ms.");
    }

    /// <summary>Straight onto the player's live pawn. They must be online.</summary>
    [RelayCommand(CanExecute = nameof(CanSubmit))]
    private async Task ApplyDirectAsync() => await SubmitAsync("apply");

    /// <summary>
    /// Into their storage as a gift — no slot consumed, and it waits for
    /// them whether or not they're online.
    /// </summary>
    [RelayCommand(CanExecute = nameof(CanAssignAsGift))]
    private async Task AssignAsGiftAsync() => await SubmitAsync("assign");

    /// <summary>
    /// Deliberately NO ConfigureAwait(false) anywhere in here.
    ///
    /// This is invoked from a RelayCommand, so it starts on the UI thread;
    /// without ConfigureAwait the continuations resume there too, and the
    /// `finally` that clears IsBusy runs on the UI thread as well.
    ///
    /// With ConfigureAwait(false) it resumed on the socket thread, so
    /// IsBusy's setter fired OnIsBusyChanged -> NotifyCanExecuteChanged ->
    /// Button.Command off the UI thread, and Avalonia's VerifyAccess took
    /// the process down. Marshalling each individual assignment would work
    /// too, but staying on the UI thread for a handful of awaits costs
    /// nothing and leaves no assignment that has to remember.
    /// </summary>
    private async Task SubmitAsync(string destination)
    {
        var json = BuildSnapshotJson();
        if (json is null || SelectedPlayer is null) return;

        // Checked here, after the fields have written themselves back. The
        // server rejects a snapshot with no classPath, so this turns a
        // round trip into an immediate, specific message.
        if (string.IsNullOrWhiteSpace(ClassPath))
        {
            StatusText = "Set a species class path before sending this.";
            return;
        }

        IsBusy = true;
        try
        {
            var resp = await _connection.AdminCreateDinoAsync(SelectedPlayer.SteamId, json, destination);

            var msg = resp.Ok
                ? destination == "apply"
                    ? $"Applied to {SelectedPlayer.Label}."
                    : $"Left for {SelectedPlayer.Label} as a gift — it doesn't use one of their slots."
                : resp.Error switch
                {
                    "NOT_ADMIN"              => "Server does not currently consider this session an admin.",
                    "BAD_TARGET"             => "That player's SteamID didn't validate server-side.",
                    "SNAPSHOT_CORRUPT"       => "The server couldn't read that snapshot.",
                    "SNAPSHOT_MISSING_CLASS" => "The snapshot has no species.",
                    "PLAYER_OFFLINE"         => "They need to be in-game to have a dino applied directly. Leave it as a gift instead.",
                    "BAD_DESTINATION"        => "The server didn't recognise that destination.",
                    "CREATE_FAILED"          => "The server couldn't write the stored dino.",
                    // The dino exists but isn't tagged, so it IS using one of
                    // their slots. Worth saying rather than reporting a
                    // generic failure they'd have no reason to investigate.
                    "TAG_FAILED"             => "Created, but it couldn't be marked as a gift — it's using one of their storage slots.",
                    _                        => "The server refused that.",
                };

            StatusText = msg;
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[DinoCreation] Submit failed", ex);
            StatusText = "Something went wrong — check the log.";
        }
        finally { IsBusy = false; }
    }
}
