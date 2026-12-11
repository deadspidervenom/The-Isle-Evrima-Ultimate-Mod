using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>One calibration reading in the Map panel's point list: where it was, how well it fits, and on/off + remove.</summary>
public sealed partial class CalibrationPointRowViewModel : ObservableObject
{
    private readonly MapViewModel _owner;
    private readonly bool _building = true;        // true while the constructor runs: setting the initial value must not call back into the owner

    public int Index { get; }
    public string Number { get; }
    public string WorldText { get; }
    public string PixelText { get; }
    public string ErrorText { get; }
    public string NoteText { get; }
    public bool HasNote => NoteText.Length > 0;
    public bool Suspect { get; }

    /// <summary>True for the reading with the highest error when none is a clear misclick but one still stands out.</summary>
    public bool IsWorst { get; }

    [ObservableProperty] private bool _enabled;

    /// <summary>Amber for the point most likely to be a misclick, dim for a point that is switched off, normal otherwise.</summary>
    public string ErrorColor => (Suspect || IsWorst) ? "#FFE5A04B" : (Enabled ? "#FFD2DCDA" : "#FF7A8584");

    public CalibrationPointRowViewModel(MapViewModel owner, int index, MapCalPoint point, MapCalPointResult? result, double meterPerUnitDivisor = 100.0, bool isWorst = false)
    {
        _owner = owner;
        Index = index;
        Number = (index + 1).ToString();
        Enabled = point.Enabled;                        // guarded by _building: the initial value must not call back into the owner

        // Unreal units are centimetres; show metres.
        WorldText = $"{point.Wx / meterPerUnitDivisor:N0} m, {point.Wy / meterPerUnitDivisor:N0} m";
        PixelText = $"{point.Px:N0}, {point.Py:N0}";
        ErrorText = result is null ? "—" : $"{result.ErrorMeters:F1} m";
        Suspect = result?.Suspect ?? false;
        IsWorst = isWorst && !Suspect && point.Enabled;

        if (Suspect)
            NoteText = $"⚠ Check this one — the fit is {result!.ImprovementIfRemoved:F0}× tighter without it. Misclick? Re-take it, or switch it off.";
        else if (IsWorst)
            NoteText = $"Highest error in the list ({result!.ErrorMeters:F1} m). If you remember clicking this one loosely, re-take it (✕, then click again) or switch it off and see whether the fit tightens.";
        else if (!point.Enabled)
            NoteText = result is null ? "Switched off." : $"Switched off — would be {result.ErrorMeters:F1} m out.";
        else
            NoteText = string.Empty;

        _building = false;
    }

    partial void OnEnabledChanged(bool value)
    {
        OnPropertyChanged(nameof(ErrorColor));
        if (!_building) _owner.SetCalibrationPointEnabled(Index, value);
    }

    [RelayCommand]
    private void Remove() => _owner.RemoveCalibrationPoint(Index);
}
