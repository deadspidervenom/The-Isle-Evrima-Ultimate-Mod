using System.Collections.Generic;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// live tail of IsleETUMmod's own log file (ETUM::log::g_logPath),
/// relayed from the server via LogRelayTailer(source="mod") +
/// CompanionTcpServer::PushToAllAdmins. Accepts only "mod"-sourced
/// LOG_LINE pushes.
/// </summary>
public sealed class ModLogViewModel : LogTailViewModelBase
{
    public override string Title => "Mod Log";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "LogRelay" };
    public override string IconKey => "TextBoxOutline";

    public ModLogViewModel(ConnectionService connection)
        : base(connection, new[] { "mod" })
    {
    }
}
