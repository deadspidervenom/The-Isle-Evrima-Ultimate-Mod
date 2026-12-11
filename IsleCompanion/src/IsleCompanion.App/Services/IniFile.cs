using System.Text;

namespace IsleCompanion.App.Services;

/// <summary>
/// Small, dependency-free INI reader/writer. Deliberately mirrors the
/// server-side ETUM::ini::IniReader (mod_ini_reader.h) in spirit: case
/// insensitive section/key lookup, preserves on-disk order for re-saving,
/// atomic write via temp-file + rename.
/// </summary>
public sealed class IniFile
{
    private readonly List<(string Name, List<(string Key, string Value)> Entries)> _sections = new();

    public static IniFile Load(string path)
    {
        var ini = new IniFile();
        if (!File.Exists(path))
            return ini;

        (string Name, List<(string Key, string Value)> Entries)? current = null;

        foreach (var rawLine in File.ReadAllLines(path, Encoding.UTF8))
        {
            var line = rawLine.Trim();
            if (line.Length == 0 || line.StartsWith(';') || line.StartsWith('#'))
                continue;

            if (line.StartsWith('[') && line.EndsWith(']'))
            {
                current = (line[1..^1].Trim(), new List<(string, string)>());
                ini._sections.Add(current.Value);
                continue;
            }

            var eq = line.IndexOf('=');
            if (eq < 0) continue;

            var key = line[..eq].Trim();
            var value = line[(eq + 1)..].Trim();

            current ??= ("", new List<(string, string)>());
            if (!ini._sections.Contains(current.Value))
                ini._sections.Add(current.Value);

            current.Value.Entries.Add((key, value));
        }

        return ini;
    }

    public string GetString(string section, string key, string def)
    {
        foreach (var (name, entries) in _sections)
        {
            if (!string.Equals(name, section, StringComparison.OrdinalIgnoreCase)) continue;
            foreach (var (k, v) in entries)
                if (string.Equals(k, key, StringComparison.OrdinalIgnoreCase))
                    return v;
        }
        return def;
    }

    public int GetInt(string section, string key, int def)
    {
        var s = GetString(section, key, string.Empty);
        return int.TryParse(s, out var v) ? v : def;
    }

    public bool GetBool(string section, string key, bool def)
    {
        var s = GetString(section, key, string.Empty).Trim().ToLowerInvariant();
        return s switch
        {
            "true" or "yes" or "1" or "on" => true,
            "false" or "no" or "0" or "off" => false,
            _ => def,
        };
    }

    public void Set(string section, string key, string value)
    {
        var idx = _sections.FindIndex(s => string.Equals(s.Name, section, StringComparison.OrdinalIgnoreCase));
        List<(string Key, string Value)> entries;
        if (idx < 0)
        {
            entries = new List<(string, string)>();
            _sections.Add((section, entries));
        }
        else
        {
            entries = _sections[idx].Entries;
        }

        var eIdx = entries.FindIndex(e => string.Equals(e.Key, key, StringComparison.OrdinalIgnoreCase));
        if (eIdx < 0)
            entries.Add((key, value));
        else
            entries[eIdx] = (key, value);
    }

    public void Set(string section, string key, int value) => Set(section, key, value.ToString());
    public void Set(string section, string key, bool value) => Set(section, key, value ? "true" : "false");

    /// <summary>Atomic write: temp file + File.Replace, matching the server-side convention.</summary>
    public void Save(string path)
    {
        var dir = Path.GetDirectoryName(path);
        if (!string.IsNullOrEmpty(dir))
            Directory.CreateDirectory(dir);

        var sb = new StringBuilder();
        foreach (var (name, entries) in _sections)
        {
            if (!string.IsNullOrEmpty(name))
                sb.Append('[').Append(name).Append(']').Append('\n');
            foreach (var (k, v) in entries)
                sb.Append(k).Append(" = ").Append(v).Append('\n');
            sb.Append('\n');
        }

        var tmp = path + ".tmp";
        File.WriteAllText(tmp, sb.ToString(), new UTF8Encoding(false));

        if (File.Exists(path))
            File.Replace(tmp, path, null);
        else
            File.Move(tmp, path);
    }
}
