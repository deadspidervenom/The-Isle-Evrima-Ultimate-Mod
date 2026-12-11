using System.Text.Json.Nodes;
using CommunityToolkit.Mvvm.ComponentModel;

namespace IsleCompanion.App.Models;

public enum EditableFieldKind { Number, Dropdown, Checkbox, Text }

/// <summary>
/// One admin-editable field on the Dino Restore edit form. Backed by
/// a path into the raw snapshot JsonObject fetched via
/// ADMIN_GET_DINO_SNAPSHOT — reading/writing through Path means every
/// field NOT on this list passes through completely untouched,
/// round-tripping exactly as fetched — there's no risk of the edit form
/// "forgetting" a field the server needs, since it never holds a full
/// typed copy of the snapshot, just this raw JsonObject plus a handful of
/// edit points into it.
///
/// Only steamId is truly non-editable (redirecting a restore to a
/// different player) — the server enforces that itself regardless of what
/// the client sends (see mod_companion_server.cpp's handleAdminRestoreDino).
/// Everything else that's a real gameplay/stat field is on this list. See
/// AdminDinoRestoreViewModel.BuildFieldDefinitions for the exact set.
/// </summary>
public sealed partial class EditableSnapshotField : ObservableObject
{
    public required string Label { get; init; }
    public required EditableFieldKind Kind { get; init; }

    /// <summary>Path into the snapshot JsonObject, e.g. ["growth"] or ["nutrients","carbValue"].</summary>
    public required string[] Path { get; init; }

    public bool IsNumber => Kind == EditableFieldKind.Number;
    public bool IsDropdown => Kind == EditableFieldKind.Dropdown;
    public bool IsCheckbox => Kind == EditableFieldKind.Checkbox;
    public bool IsText => Kind == EditableFieldKind.Text;

    /// <summary>Dropdown only — "" (None) is always the first option, then the known mutation names.</summary>
    public IReadOnlyList<string>? DropdownOptions { get; init; }

    [ObservableProperty] private string _stringValue = string.Empty;
    [ObservableProperty] private bool _boolValue;

    /// <summary>Walks Path into `root` and sets StringValue/BoolValue from whatever's there.</summary>
    public void LoadFrom(JsonObject root)
    {
        JsonNode? node = root;
        foreach (var seg in Path)
        {
            if (node is not JsonObject o) { node = null; break; }
            node = o[seg];
        }

        if (Kind == EditableFieldKind.Checkbox)
        {
            BoolValue = node?.GetValue<bool>() ?? false;
            return;
        }

        StringValue = Kind == EditableFieldKind.Number
            ? (node?.GetValue<double>().ToString("0.######") ?? "0")
            : (node?.GetValue<string>() ?? string.Empty);
    }

    /// <summary>Walks Path into `root`, creating intermediate objects as needed, and writes the current value back.</summary>
    public void SaveInto(JsonObject root)
    {
        JsonObject cur = root;
        for (int i = 0; i < Path.Length - 1; i++)
        {
            var seg = Path[i];
            if (cur[seg] is not JsonObject next)
            {
                next = new JsonObject();
                cur[seg] = next;
            }
            cur = next;
        }
        var leaf = Path[^1];

        switch (Kind)
        {
            case EditableFieldKind.Number:
                cur[leaf] = double.TryParse(StringValue, out var d) ? d : 0.0;
                break;
            case EditableFieldKind.Checkbox:
                cur[leaf] = BoolValue;
                break;
            default: // Dropdown / Text — "" is a legitimate value (e.g. "no mutation in this slot"), sent as a literal blank string, never omitted or replaced
                cur[leaf] = StringValue;
                break;
        }
    }
}
