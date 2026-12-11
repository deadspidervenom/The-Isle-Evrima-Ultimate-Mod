using System.Security.Cryptography;
using System.Text;
using IsleCompanion.App.Models;
using Microsoft.Win32;

namespace IsleCompanion.App.Services;

/// <summary>
/// Owns config\credentials.ini — identity only, no ip/port fields.
/// File creation is unconditional on first boot; no connection to the
/// server is required to create it, since the machine hash
/// is computable entirely locally.
///
/// Machine-hash source (open question at spec time, §"OPEN QUESTIONS"):
/// this implementation uses Windows registry MachineGuid
/// (HKLM\SOFTWARE\Microsoft\Cryptography\MachineGuid) — stable across
/// reboots/reinstalls of this app, not trivially spoofable by copying a
/// single file, and already the de-facto "stable machine identifier"
/// convention for Windows desktop apps. SHA-256'd with a static app-salt so
/// the raw MachineGuid itself never leaves the machine in any protocol
/// message. Revisit if a cross-platform (Linux/macOS) build is ever
/// pursued — this path is Windows-only today.
/// </summary>
public sealed class CredentialService
{
    private const string ConfigDir = "config";
    private const string CredentialsFileName = "credentials.ini";
    private const string CredentialsOldFileName = "credentials_old.ini";

    // Static, non-secret salt — this is not a security boundary (the
    // machine hash's job is stable identification, not secrecy), just
    // domain-separation so the hash isn't literally the raw MachineGuid.
    private const string MachineHashSalt = "IsleCompanion.MachineHash.v1";

    private readonly string _credentialsPath;
    private readonly string _credentialsOldPath;

    // Guards Save() below. The link sequence in MainWindowViewModel can call
    // UpdateFromServer() twice within a millisecond of each other — once
    // after GET_MY_HASH resolves a SteamID, again once AUTH's response
    // includes a hashSource — and each independently calls Save(), which
    // does a temp-file-write-then-replace against the SAME path with no
    // synchronization. Without this lock, two Save() calls racing on that
    // temp file produce a Win32 sharing violation on whichever one loses
    // (observed live: "credentials.ini.tmp ... being used by another
    // process" — despite the message, both callers are this same process;
    // it's a self-collision, not an external process). The failing call's
    // write is then silently dropped (Save()'s own catch just logs a
    // warning and keeps the in-memory Current, per this class's existing
    // "never crash on a persistence failure" contract) — serializing here
    // means both writes complete in some order instead of one vanishing.
    private readonly object _saveLock = new();

    public CredentialFile Current { get; private set; }

    public CredentialService()
    {
        var baseDir = AppContext.BaseDirectory;
        _credentialsPath = Path.Combine(baseDir, ConfigDir, CredentialsFileName);
        _credentialsOldPath = Path.Combine(baseDir, ConfigDir, CredentialsOldFileName);

        Current = LoadOrCreate();
    }

    /// <summary>
    /// Runs from the composition root in App.axaml.cs, before any window
    /// exists — same exposure as SettingsService.Load(). Any unguarded
    /// exception here (locked/read-only config folder, corrupt file, etc.)
    /// would kill the whole process before a window is ever shown, so this
    /// never throws: every failure falls back to an in-memory-only
    /// credential file for the rest of this session rather than crashing.
    /// </summary>
    private CredentialFile LoadOrCreate()
    {
        try
        {
            if (File.Exists(_credentialsPath))
            {
                var ini = IniFile.Load(_credentialsPath);
                var cred = new CredentialFile
                {
                    SteamId64 = ini.GetString("identity", "steam_id64", string.Empty),
                    MachineHash = ini.GetString("hashes", "machine_hash", string.Empty),
                    MumbleHash = ini.GetString("hashes", "mumble_hash", string.Empty),
                    HashSource = ini.GetString("hashes", "hash_source", "machine")
                        .Equals("mumble", StringComparison.OrdinalIgnoreCase)
                        ? HashSource.Mumble
                        : HashSource.Machine,
                };

                // Machine hash is unconditional — if somehow missing (hand-edited
                // file, upgrade from an older schema), (re)compute it now rather
                // than leaving the always-available fallback empty.
                if (string.IsNullOrWhiteSpace(cred.MachineHash))
                {
                    cred.MachineHash = ComputeMachineHash();
                    Save(cred);
                }

                AppLogger.Info($"Loaded credentials.ini — hashSource={cred.HashSource}, steamId64={(string.IsNullOrEmpty(cred.SteamId64) ? "(none yet)" : cred.SteamId64)}");
                return cred;
            }

            // First boot — create unconditionally, no server round trip needed.
            var fresh = new CredentialFile
            {
                MachineHash = ComputeMachineHash(),
                HashSource = HashSource.Machine,
            };
            Save(fresh);
            AppLogger.Info("First boot — created a fresh credentials.ini (machine hash only, waiting to link).");
            return fresh;
        }
        catch (Exception ex)
        {
            // Disk I/O failed somewhere above (Save() swallows its own
            // errors below, so this really means the *read*/File.Exists
            // path itself faulted). Fall back to a fresh, in-memory-only
            // identity so the app still boots — it just won't persist
            // across restarts until whatever's blocking config\ is fixed.
            AppLogger.Warn("CredentialService.LoadOrCreate failed — using an in-memory-only identity this session", ex);
            return new CredentialFile
            {
                MachineHash = ComputeMachineHash(),
                HashSource = HashSource.Machine,
            };
        }
    }

    /// <summary>
    /// Best-effort persistence only — mirrors SettingsService.Save()'s
    /// reasoning. A write failure must never crash the app; <see cref="Current"/>
    /// is always updated in memory regardless of whether the write succeeded.
    /// </summary>
    public void Save(CredentialFile cred)
    {
        lock (_saveLock)
        {
            try
            {
                var ini = new IniFile();
                ini.Set("identity", "steam_id64", cred.SteamId64);
                ini.Set("hashes", "machine_hash", cred.MachineHash);
                ini.Set("hashes", "mumble_hash", cred.MumbleHash);
                ini.Set("hashes", "hash_source", cred.HashSource == HashSource.Mumble ? "mumble" : "machine");
                ini.Save(_credentialsPath);
            }
            catch (Exception ex)
            {
                // Swallowed — see method comment above.
                AppLogger.Warn("CredentialService.Save failed", ex);
            }
            finally
            {
                Current = cred;
            }
        }
    }

    /// <summary>
    /// Called once the server tells us (via GET_MY_HASH / AUTH's session
    /// info) which SteamID we resolved to and which hash source is active.
    /// Persists immediately so the next launch presents the same identity.
    /// </summary>
    public void UpdateFromServer(string steamId64, string? mumbleHash, HashSource hashSource)
    {
        AppLogger.Info($"Identity resolved by server — steamId64={steamId64}, hashSource={hashSource}");
        var cred = Current;
        cred.SteamId64 = steamId64;
        if (!string.IsNullOrWhiteSpace(mumbleHash))
            cred.MumbleHash = mumbleHash;
        cred.HashSource = hashSource;
        Save(cred);
    }

    /// <summary>
    /// rotates the current (now-rejected/stale) credentials file to
    /// credentials_old.ini and starts fresh, rather than silently
    /// overwriting in place. Leaves a paper trail for admin investigation
    /// alongside the suspicious-activity logging. Safe to call
    /// repeatedly — each rotation overwrites the single _old slot, matching
    /// "prior values available for comparison" rather than an unbounded
    /// history.
    /// </summary>
    public void RotateAndStartFresh()
    {
        try
        {
            if (File.Exists(_credentialsPath))
            {
                Directory.CreateDirectory(Path.GetDirectoryName(_credentialsOldPath)!);
                File.Copy(_credentialsPath, _credentialsOldPath, overwrite: true);
            }
        }
        catch (Exception ex)
        {
            // Best-effort paper trail only — failing to preserve the old
            // file must not block starting fresh below.
            AppLogger.Warn("CredentialService.RotateAndStartFresh: could not preserve credentials_old.ini", ex);
        }

        var fresh = new CredentialFile
        {
            MachineHash = ComputeMachineHash(),
            HashSource = HashSource.Machine,
        };
        Save(fresh);
    }

    private static string ComputeMachineHash()
    {
        string machineGuid;
        try
        {
            using var key = Registry.LocalMachine.OpenSubKey(@"SOFTWARE\Microsoft\Cryptography");
            machineGuid = key?.GetValue("MachineGuid") as string ?? Environment.MachineName;
        }
        catch (Exception ex)
        {
            // Registry access can fail under odd sandboxing; fall back to
            // something at least stable-per-machine-name rather than crash
            // credential-file creation.
            AppLogger.Warn("CredentialService.ComputeMachineHash: MachineGuid registry read failed — falling back to machine name", ex);
            machineGuid = Environment.MachineName;
        }

        var bytes = Encoding.UTF8.GetBytes(MachineHashSalt + ":" + machineGuid);
        var hash = SHA256.HashData(bytes);
        return Convert.ToHexString(hash).ToLowerInvariant();
    }
}
