using System.Collections.Generic;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// Interleaved view of both Server Log and Mod Log, each line prefixed
/// with [SERVER]/[MOD] (LogTailViewModelBase auto-prefixes whenever more
/// than one source is accepted). Added on request, after the original
/// panel table was drawn up.
/// </summary>
public sealed class MixedLogViewModel : LogTailViewModelBase
{
    public override string Title => "Mixed Log";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "LogRelay" };
    public override string IconKey => "TextBoxOutline";

    public MixedLogViewModel(ConnectionService connection)
        : base(connection, new[] { "server", "mod" })
    {
    }
}
