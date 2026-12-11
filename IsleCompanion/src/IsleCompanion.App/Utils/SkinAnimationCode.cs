using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using Avalonia.Media;

namespace IsleCompanion.App.Utils;

/// <summary>One animated field inside a skin code.</summary>
public sealed class SkinCodeField
{
    public int TypeIndex { get; set; }                    // index into SkinAnimationTypes.All (APPEND-ONLY, see below)
    public int DurationMs { get; set; } = 6000;           // stored in 100 ms steps
    public int PhaseMs { get; set; }                      // stored in 100 ms steps
    public List<Color> Colors { get; set; } = new();
}

/// <summary>Everything a skin code carries: the 10 still colours (by field key) and the animated fields.</summary>
public sealed class SkinCodeData
{
    public Dictionary<string, Color> Still { get; } = new();
    public Dictionary<string, SkinCodeField> Animated { get; } = new();
}

/// <summary>
/// A compact, copy-pasteable code for a whole animated skin: the still colours plus every field's
/// animation (type, loop length, start offset, colours). Think "zip, for a skin".
///
/// How it stays small:
///   1. A shared PALETTE. Every distinct colour is stored once (3 bytes, 8-bit RGB) and everything else
///      refers to it by index. Skins repeat colours a lot — an animated field's still colour IS its first
///      animation colour, and fields often share colours — so most references cost one byte.
///   2. Varints for numbers; times in 100 ms steps; the animation type is one byte.
///   3. DEFLATE over the whole body, but only when it actually makes it shorter (for small skins it
///      usually doesn't — a few bytes of overhead — so it is a flag, not a default).
///   4. base64url, so it is safe to paste anywhere. A 2-byte checksum catches typos and truncation.
///
/// Format (version 1, prefix "A1-"):  base64url( flags | body | crc16 )
///   flags : 1 byte, bit 0 = body is DEFLATE-compressed.
///   body  : palette count (varint), palette (3 bytes each), the 10 still colours (palette index, varint),
///           animated-field mask (2 bytes, bit i = field i), then per animated field in order:
///           type index (1 byte), duration (varint, 100 ms), phase (varint, 100 ms), colour count (1 byte),
///           colour palette indices (varint each).
///   crc16 : CRC-16/CCITT-FALSE over flags+body, 2 bytes, big-endian.
///
/// COMPATIBILITY: field order is the fixed list below and the type index is a position in
/// <see cref="ViewModels.Panels.SkinAnimationTypes.All"/> — add new types only at the END of that list, never
/// reorder or remove, or old codes will decode to the wrong animation. A format change gets a new prefix ("A2-").
///
/// Colours are 8-bit, so a code is a slightly rounded copy of the server's float colours (the difference is
/// invisible; importing a code and saving writes the rounded values).
///
/// This is an app-side feature: the server never sees a code, only the animation the app decodes it into.
/// </summary>
public static class SkinAnimationCode
{
    public const string Prefix = "A1-";

    // Frozen order (matches the server's kSkinFieldKeys). Do not reorder.
    public static readonly string[] FieldOrder =
    {
        "maleDisplayColor", "markingsColor", "bodyColor", "flankColor", "underbellyColor",
        "teethColor", "mouthColor", "clawsColor", "detail1Color", "eyesColor",
    };

    private const int MaxDecodedBytes = 64 * 1024;

    public static bool LooksLikeCode(string? text) =>
        !string.IsNullOrWhiteSpace(text) && text.Trim().StartsWith(Prefix, StringComparison.OrdinalIgnoreCase);

    // ── Encode ──────────────────────────────────────────────────────────────

    public static string Encode(SkinCodeData data)
    {
        var palette = new List<(byte R, byte G, byte B)>();
        int Index(Color c)
        {
            var key = (c.R, c.G, c.B);
            int i = palette.IndexOf(key);
            if (i >= 0) return i;
            palette.Add(key);
            return palette.Count - 1;
        }

        // Build the body twice-over: indices first (so the palette is complete), then bytes.
        var stillIdx = new int[FieldOrder.Length];
        for (int i = 0; i < FieldOrder.Length; i++)
            stillIdx[i] = Index(data.Still.TryGetValue(FieldOrder[i], out var s) ? s : Colors.Black);

        int mask = 0;
        var fieldColorIdx = new Dictionary<int, List<int>>();
        for (int i = 0; i < FieldOrder.Length; i++)
        {
            if (!data.Animated.TryGetValue(FieldOrder[i], out var f) || f.Colors.Count < 2) continue;
            mask |= 1 << i;
            fieldColorIdx[i] = f.Colors.Select(Index).ToList();
        }

        var body = new List<byte>();
        WriteVarint(body, palette.Count);
        foreach (var (r, g, b) in palette) { body.Add(r); body.Add(g); body.Add(b); }
        foreach (int idx in stillIdx) WriteVarint(body, idx);
        body.Add((byte)(mask & 0xFF));
        body.Add((byte)((mask >> 8) & 0xFF));
        for (int i = 0; i < FieldOrder.Length; i++)
        {
            if ((mask & (1 << i)) == 0) continue;
            var f = data.Animated[FieldOrder[i]];
            body.Add((byte)f.TypeIndex);
            WriteVarint(body, Math.Clamp(f.DurationMs / 100, 0, 1_000_000));
            WriteVarint(body, Math.Clamp(f.PhaseMs / 100, 0, 1_000_000));
            body.Add((byte)fieldColorIdx[i].Count);
            foreach (int idx in fieldColorIdx[i]) WriteVarint(body, idx);
        }

        byte[] raw = body.ToArray();
        byte[] stored = raw;
        byte flags = 0;
        byte[] deflated = Deflate(raw);
        if (deflated.Length < raw.Length) { stored = deflated; flags = 1; }

        var payload = new byte[1 + stored.Length + 2];
        payload[0] = flags;
        Buffer.BlockCopy(stored, 0, payload, 1, stored.Length);
        ushort crc = Crc16(payload, 0, 1 + stored.Length);
        payload[^2] = (byte)(crc >> 8);
        payload[^1] = (byte)(crc & 0xFF);
        return Prefix + ToBase64Url(payload);
    }

    // ── Decode ──────────────────────────────────────────────────────────────

    /// <summary>
    /// Decodes a code. <paramref name="maxColors"/> is the caller's per-animation colour limit (a player's, or the
    /// admin bound); a code that needs more is refused rather than silently trimmed. On failure returns false and a
    /// short human-readable reason.
    /// </summary>
    public static bool TryDecode(string? code, int maxColors, out SkinCodeData? data, out string error)
    {
        data = null;
        error = string.Empty;
        try
        {
            if (!LooksLikeCode(code)) { error = "That isn't an animated-skin code (it should start with A1-)."; return false; }
            byte[] payload;
            try { payload = FromBase64Url(code!.Trim().Substring(Prefix.Length)); }
            catch { error = "That code has characters that aren't allowed — check it was copied in full."; return false; }
            if (payload.Length < 4) { error = "That code is too short — check it was copied in full."; return false; }

            ushort want = (ushort)((payload[^2] << 8) | payload[^1]);
            if (Crc16(payload, 0, payload.Length - 2) != want) { error = "That code didn't check out — it looks mistyped or cut short."; return false; }

            byte flags = payload[0];
            if ((flags & ~1) != 0) { error = "That code was made by a newer version of the app."; return false; }
            byte[] body = new byte[payload.Length - 3];
            Buffer.BlockCopy(payload, 1, body, 0, body.Length);
            if ((flags & 1) != 0) body = Inflate(body);

            int pos = 0;
            int palCount = ReadVarint(body, ref pos);
            if (palCount < 0 || palCount > 4096 || pos + palCount * 3 > body.Length) { error = "That code is damaged."; return false; }
            var palette = new Color[palCount];
            for (int i = 0; i < palCount; i++) { palette[i] = Color.FromRgb(body[pos], body[pos + 1], body[pos + 2]); pos += 3; }
            Color Pal(int idx) => idx >= 0 && idx < palCount ? palette[idx] : throw new InvalidDataException();

            var result = new SkinCodeData();
            for (int i = 0; i < FieldOrder.Length; i++) result.Still[FieldOrder[i]] = Pal(ReadVarint(body, ref pos));

            if (pos + 2 > body.Length) throw new InvalidDataException();
            int mask = body[pos] | (body[pos + 1] << 8);
            pos += 2;
            if ((mask & ~0x3FF) != 0) throw new InvalidDataException();

            int typeCount = ViewModels.Panels.SkinAnimationTypes.All.Length;
            for (int i = 0; i < FieldOrder.Length; i++)
            {
                if ((mask & (1 << i)) == 0) continue;
                if (pos >= body.Length) throw new InvalidDataException();
                int type = body[pos++];
                if (type >= typeCount) { error = "That code uses an animation type this version of the app doesn't have."; return false; }
                int dur = ReadVarint(body, ref pos) * 100;
                int phase = ReadVarint(body, ref pos) * 100;
                if (pos >= body.Length) throw new InvalidDataException();
                int n = body[pos++];
                if (n < 2) throw new InvalidDataException();
                if (n > maxColors) { error = $"That code has an animation with {n} colours; your limit is {maxColors} per colour."; return false; }
                var f = new SkinCodeField
                {
                    TypeIndex = type,
                    DurationMs = Math.Clamp(dur, 500, 600_000),
                    PhaseMs = Math.Clamp(phase, 0, 600_000),
                };
                for (int k = 0; k < n; k++) f.Colors.Add(Pal(ReadVarint(body, ref pos)));
                result.Animated[FieldOrder[i]] = f;
            }
            if (pos != body.Length) throw new InvalidDataException();

            data = result;
            return true;
        }
        catch (InvalidDataException) { error = "That code is damaged."; return false; }
        catch (Exception) { error = "That code couldn't be read."; return false; }
    }

    // ── helpers ─────────────────────────────────────────────────────────────

    private static void WriteVarint(List<byte> o, int value)
    {
        uint v = (uint)Math.Max(value, 0);
        while (v >= 0x80) { o.Add((byte)(v | 0x80)); v >>= 7; }
        o.Add((byte)v);
    }

    private static int ReadVarint(byte[] b, ref int pos)
    {
        uint result = 0; int shift = 0;
        while (true)
        {
            if (pos >= b.Length || shift > 28) throw new InvalidDataException();
            byte x = b[pos++];
            result |= (uint)(x & 0x7F) << shift;
            if ((x & 0x80) == 0) break;
            shift += 7;
        }
        return (int)result;
    }

    private static byte[] Deflate(byte[] raw)
    {
        using var ms = new MemoryStream();
        using (var ds = new DeflateStream(ms, CompressionLevel.SmallestSize, leaveOpen: true)) ds.Write(raw, 0, raw.Length);
        return ms.ToArray();
    }

    private static byte[] Inflate(byte[] packed)
    {
        using var input = new MemoryStream(packed);
        using var ds = new DeflateStream(input, CompressionMode.Decompress);
        using var output = new MemoryStream();
        var buf = new byte[4096];
        int n;
        while ((n = ds.Read(buf, 0, buf.Length)) > 0)
        {
            output.Write(buf, 0, n);
            if (output.Length > MaxDecodedBytes) throw new InvalidDataException();   // a "zip bomb" guard
        }
        return output.ToArray();
    }

    private static ushort Crc16(byte[] data, int offset, int count)
    {
        ushort crc = 0xFFFF;
        for (int i = offset; i < offset + count; i++)
        {
            crc ^= (ushort)(data[i] << 8);
            for (int b = 0; b < 8; b++)
                crc = (crc & 0x8000) != 0 ? (ushort)((crc << 1) ^ 0x1021) : (ushort)(crc << 1);
        }
        return crc;
    }

    private static string ToBase64Url(byte[] b) => Convert.ToBase64String(b).TrimEnd('=').Replace('+', '-').Replace('/', '_');

    private static byte[] FromBase64Url(string s)
    {
        s = s.Trim().Replace('-', '+').Replace('_', '/');
        switch (s.Length % 4) { case 2: s += "=="; break; case 3: s += "="; break; case 1: throw new FormatException(); }
        return Convert.FromBase64String(s);
    }
}
