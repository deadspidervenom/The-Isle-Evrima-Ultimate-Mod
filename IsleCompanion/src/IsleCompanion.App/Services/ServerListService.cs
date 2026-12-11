using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text.Json;
using System.Text.Json.Nodes;
using IsleCompanion.App.Models;

namespace IsleCompanion.App.Services;

/// <summary>
/// Loads and saves the server chooser's list (config\servers.json).
///
/// JSON rather than INI, unlike settings.ini next to it: this is a list of
/// records, and INI's flat section/key shape only fits that by inventing
/// numbered sections that then have to be renumbered on every delete.
///
/// Only used on builds where
/// <see cref="CompanionEndpoint.UseBakedInServer"/> is false. On a baked-in
/// build nothing constructs this and no file is ever written.
///
/// Never throws. A locked folder, a corrupt file or a hand-edit mistake
/// degrades to an empty (or partial) list — a player who can't read their
/// saved servers can still use Direct Connect, whereas a crash at startup
/// leaves them with nothing at all. <see cref="LastError"/> carries the
/// reason so the chooser can say what happened instead of showing a
/// mysteriously empty list.
/// </summary>
public sealed class ServerListService
{
    private const string ConfigDir = "config";
    private const string FileName = "servers.json";

    private readonly string _path;

    /// <summary>Human-readable reason the last Load or Save failed, or null if it didn't.</summary>
    public string? LastError { get; private set; }

    public ServerListService()
    {
        _path = Path.Combine(AppContext.BaseDirectory, ConfigDir, FileName);
    }

    public List<ServerEntry> Load()
    {
        LastError = null;
        var result = new List<ServerEntry>();

        try
        {
            if (!File.Exists(_path))
            {
                AppLogger.Info($"No saved server list at {_path} — starting empty.");
                return result;
            }

            var text = File.ReadAllText(_path);
            if (JsonNode.Parse(text) is not JsonObject root)
            {
                LastError = "servers.json is not a JSON object.";
                AppLogger.Warn(LastError);
                return result;
            }

            if (root["servers"] is not JsonArray arr) return result;

            int skipped = 0;
            foreach (var node in arr)
            {
                if (node is not JsonObject obj) { skipped++; continue; }
                var entry = ServerEntry.FromJson(obj);
                if (entry is null) { skipped++; continue; }
                result.Add(entry);
            }

            if (skipped > 0)
            {
                // Surfaced rather than silent: a player who added five
                // servers and sees four should be told why, not left to
                // wonder which one they imagined.
                LastError = $"{skipped} saved server(s) were unreadable and were skipped.";
                AppLogger.Warn(LastError);
            }

            AppLogger.Info($"Loaded {result.Count} saved server(s) from {_path}.");
        }
        catch (Exception ex)
        {
            LastError = "Could not read the saved server list.";
            AppLogger.Warn($"ServerListService.Load failed for {_path}", ex);
        }

        return result;
    }

    /// <summary>Returns false on failure; <see cref="LastError"/> says why. The caller keeps the in-memory list either way, so a failed save costs persistence, not the player's current session.</summary>
    public bool Save(IEnumerable<ServerEntry> servers)
    {
        LastError = null;
        try
        {
            var dir = Path.GetDirectoryName(_path);
            if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);

            var root = new JsonObject
            {
                ["servers"] = new JsonArray(servers.Select(s => (JsonNode)s.ToJson()).ToArray()),
            };

            // Temp-then-replace, so an interrupted write can't leave a
            // half-file that Load would then reject wholesale.
            var tmp = _path + ".tmp";
            File.WriteAllText(tmp, root.ToJsonString(new JsonSerializerOptions { WriteIndented = true }));
            File.Move(tmp, _path, overwrite: true);
            return true;
        }
        catch (Exception ex)
        {
            LastError = "Could not save the server list.";
            AppLogger.Warn($"ServerListService.Save failed for {_path}", ex);
            return false;
        }
    }
}
