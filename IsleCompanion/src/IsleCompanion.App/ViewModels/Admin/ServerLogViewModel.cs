using System.Collections.Generic;
using IsleCompanion.App.Services;

namespace IsleCompanion.App.ViewModels.Admin;

/// <summary>
/// live tail of TheIsle.log, relayed from the server via
/// LogRelayTailer(source="server") + CompanionTcpServer::PushToAllAdmins.
/// Accepts only "server"-sourced LOG_LINE pushes.
/// </summary>
public sealed class ServerLogViewModel : LogTailViewModelBase
{
    public override string Title => "Server Log";
    // Server feature gate(s) — see PanelViewModelBase.RequiredFeatures.
    public override IReadOnlyList<string> RequiredFeatures => new[] { "LogRelay" };
    public override string IconKey => "TextBoxOutline";

    public ServerLogViewModel(ConnectionService connection)
        : base(connection, new[] { "server" })
    {
    }
}
