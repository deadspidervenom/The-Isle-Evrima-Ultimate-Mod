namespace IsleCompanion.App.Models;

/// <summary>
/// Mirrors the states a Companion session can be in from the client's
/// point of view. Distinct from the server-side "waiting to link" concept
/// that's a credential-file state (<see cref="CredentialFile.HasLinkedOnce"/>),
/// this is a wire-connection state.
/// </summary>
public enum ConnectionState
{
    Disconnected,
    Connecting,
    Connected,          // TCP up, not yet AUTH'd
    Authenticating,
    Authenticated,       // AUTH ok=true
    AuthRejected,        // AUTH ok=false, error="1337" — deliberately terse
    Reconnecting,
}
