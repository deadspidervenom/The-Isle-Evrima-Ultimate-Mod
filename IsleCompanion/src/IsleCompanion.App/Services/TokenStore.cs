using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using IsleCompanion.App.Models;

namespace IsleCompanion.App.Services;

/// <summary>
/// Owns config\tokens.dat — one encrypted blob per OAuthProvider, holding
/// only what's needed to silently restore a session on next launch
/// (RefreshToken + AccountId). Never stores an access token here; access
/// tokens are short-lived and are always re-derived via a refresh-token
/// exchange at startup instead (see OAuthLoginService.TryRestoreSessionAsync).
///
/// Why DPAPI, not plaintext ini. credentials.ini's fields (steam id,
/// machine hash) are stable identifiers, not secrets — fine in plaintext.
/// A refresh token is a long-lived bearer credential for someone's actual
/// Twitch/Google account, so it gets Windows CryptProtectData (DPAPI,
/// CurrentUser scope) instead: the ciphertext is only decryptable by the
/// same Windows user account on the same machine, with no key of our own
/// to manage or leak. Same "best-effort, never throws, in-memory fallback
/// on failure" contract as CredentialService — a broken token store must
/// never crash the app or block it from starting; it just means the user
/// gets an interactive login prompt again instead of a silent restore.
/// </summary>
public sealed class TokenStore
{
    private const string ConfigDir = "config";
    private const string TokensFileName = "tokens.dat";

    private readonly string _path;
    private readonly object _ioLock = new();

    public TokenStore()
    {
        _path = Path.Combine(AppContext.BaseDirectory, ConfigDir, TokensFileName);
    }

    private sealed class StoredEntry
    {
        public string RefreshToken { get; set; } = string.Empty;
        public string? AccountId { get; set; }
    }

    public void Save(OAuthProvider provider, string refreshToken, string? accountId)
    {
        lock (_ioLock)
        {
            try
            {
                var all = LoadAllUnlocked();
                all[provider.ToString()] = new StoredEntry { RefreshToken = refreshToken, AccountId = accountId };
                WriteAllUnlocked(all);
            }
            catch (Exception ex)
            {
                AppLogger.Warn("TokenStore.Save failed — this provider's session won't survive a restart", ex);
            }
        }
    }

    public (string RefreshToken, string? AccountId)? TryLoad(OAuthProvider provider)
    {
        lock (_ioLock)
        {
            try
            {
                var all = LoadAllUnlocked();
                if (all.TryGetValue(provider.ToString(), out var entry) && !string.IsNullOrEmpty(entry.RefreshToken))
                    return (entry.RefreshToken, entry.AccountId);
            }
            catch (Exception ex)
            {
                AppLogger.Warn("TokenStore.TryLoad failed — falling back to an interactive login", ex);
            }
            return null;
        }
    }

    public void Clear(OAuthProvider provider)
    {
        lock (_ioLock)
        {
            try
            {
                var all = LoadAllUnlocked();
                if (all.Remove(provider.ToString()))
                    WriteAllUnlocked(all);
            }
            catch (Exception ex)
            {
                AppLogger.Warn("TokenStore.Clear failed", ex);
            }
        }
    }

    private Dictionary<string, StoredEntry> LoadAllUnlocked()
    {
        if (!File.Exists(_path)) return new();

        byte[] cipherBytes = File.ReadAllBytes(_path);
        if (cipherBytes.Length == 0) return new();

        byte[] plainBytes = ProtectedData.Unprotect(cipherBytes, optionalEntropy: null, DataProtectionScope.CurrentUser);
        string json = Encoding.UTF8.GetString(plainBytes);
        return JsonSerializer.Deserialize<Dictionary<string, StoredEntry>>(json) ?? new();
    }

    private void WriteAllUnlocked(Dictionary<string, StoredEntry> all)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(_path)!);

        byte[] plainBytes = Encoding.UTF8.GetBytes(JsonSerializer.Serialize(all));
        byte[] cipherBytes = ProtectedData.Protect(plainBytes, optionalEntropy: null, DataProtectionScope.CurrentUser);

        // Same temp-write-then-replace pattern CredentialService/SettingsService
        // use elsewhere in this app, so a crash mid-write can't corrupt the
        // real file — replace only happens once the temp write fully succeeds.
        string tempPath = _path + ".tmp";
        File.WriteAllBytes(tempPath, cipherBytes);
        File.Move(tempPath, _path, overwrite: true);
    }
}
