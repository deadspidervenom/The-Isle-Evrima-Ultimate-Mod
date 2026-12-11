using System;
using System.Collections.Generic;

namespace IsleCompanion.App.Utils;

/// <summary>One fully composited animation frame (the whole canvas, RGBA, straight alpha) and how long to show it.</summary>
public sealed class GifFrame
{
    public required byte[] Rgba { get; init; }
    public required int DelayMs { get; init; }
}

public sealed class GifImage
{
    /// <summary>Size of each frame in <see cref="Frames"/> (already divided by <see cref="Scale"/>).</summary>
    public required int Width { get; init; }
    public required int Height { get; init; }
    /// <summary>Integer factor the original canvas was shrunk by (1 = full size).</summary>
    public required int Scale { get; init; }
    public required List<GifFrame> Frames { get; init; }
    public bool IsAnimated => Frames.Count > 1;
}

/// <summary>
/// A small, dependency-free GIF decoder, because Avalonia's Bitmap only ever shows a GIF's first
/// frame. Handles what real-world GIFs use: global/local palettes, LZW, interlacing, transparency, and the three
/// disposal methods, producing one fully composited frame per image so the UI only has to swap pictures on a timer.
///
/// Defensive on purpose: the bytes come off the network. Every size is bounded, every read is range-checked, and a
/// damaged file yields the frames decoded so far (or null if there are none) rather than an exception.
/// </summary>
public static class GifDecoder
{
    private const int MaxCanvasPixels = 4096 * 4096;

    /// <param name="maxOutWidth">Frames are shrunk by an integer factor (nearest-neighbour) until they are at most this wide; use int.MaxValue for exact output.</param>
    /// <param name="maxFrames">Frames beyond this are ignored (the animation just ends earlier).</param>
    /// <param name="maxOutPixels">Frames are also shrunk until they have at most this many pixels, which bounds memory: frames x pixels x 4 bytes.</param>
    public static GifImage? Decode(byte[] data, int maxOutWidth = 480, int maxFrames = 300, int maxOutPixels = int.MaxValue)
    {
        try { return DecodeCore(data, maxOutWidth, maxFrames, maxOutPixels); }
        catch (Exception) { return null; }
    }

    private static GifImage? DecodeCore(byte[] d, int maxOutWidth, int maxFrames, int maxOutPixels)
    {
        if (d.Length < 13) return null;
        if (!(d[0] == 'G' && d[1] == 'I' && d[2] == 'F' && d[3] == '8' && (d[4] == '7' || d[4] == '9') && d[5] == 'a')) return null;

        int pos = 6;
        int width = d[pos] | (d[pos + 1] << 8);
        int height = d[pos + 2] | (d[pos + 3] << 8);
        int packed = d[pos + 4];
        pos += 7;                                                    // width, height, packed, bg index, aspect
        if (width <= 0 || height <= 0 || (long)width * height > MaxCanvasPixels) return null;

        byte[]? globalPalette = null;
        if ((packed & 0x80) != 0)
        {
            int n = 3 * (1 << ((packed & 7) + 1));
            if (pos + n > d.Length) return null;
            globalPalette = new byte[n];
            Buffer.BlockCopy(d, pos, globalPalette, 0, n);
            pos += n;
        }

        int scale = 1;
        while ((maxOutWidth > 0 && (width + scale - 1) / scale > maxOutWidth) ||
               ((long)((width + scale - 1) / scale) * ((height + scale - 1) / scale) > maxOutPixels)) scale++;
        int outW = (width + scale - 1) / scale, outH = (height + scale - 1) / scale;

        var canvas = new byte[width * height * 4];                   // transparent black
        byte[]? previous = null;                                     // canvas saved before a "restore to previous" frame
        var frames = new List<GifFrame>();

        // Graphic Control Extension state, applying to the NEXT image only
        int disposal = 0, delayMs = 100, transparentIndex = -1;
        // How the PREVIOUS frame must be cleaned up before this one draws
        int prevDisposal = 0, prevX = 0, prevY = 0, prevW = 0, prevH = 0;

        while (pos < d.Length)
        {
            byte block = d[pos++];
            if (block == 0x3B) break;                                // trailer
            if (block == 0x21)                                       // extension
            {
                if (pos >= d.Length) break;
                byte label = d[pos++];
                if (label == 0xF9 && pos + 5 < d.Length && d[pos] == 4)          // Graphic Control Extension
                {
                    int flags = d[pos + 1];
                    disposal = (flags >> 2) & 7;
                    int cs = d[pos + 2] | (d[pos + 3] << 8);
                    delayMs = cs <= 1 ? 100 : cs * 10;               // browsers treat 0/1 cs as "too fast" and use 100 ms
                    transparentIndex = (flags & 1) != 0 ? d[pos + 4] : -1;
                }
                pos = SkipSubBlocks(d, label == 0xF9 ? pos + 5 : pos);          // GCE data is a 4-byte block + terminator
                continue;
            }
            if (block != 0x2C) break;                                // anything else: not a GIF we understand

            // ── Image Descriptor ──
            if (pos + 9 > d.Length) break;
            int ix = d[pos] | (d[pos + 1] << 8), iy = d[pos + 2] | (d[pos + 3] << 8);
            int iw = d[pos + 4] | (d[pos + 5] << 8), ih = d[pos + 6] | (d[pos + 7] << 8);
            int ipacked = d[pos + 8];
            pos += 9;

            byte[]? palette = globalPalette;
            if ((ipacked & 0x80) != 0)
            {
                int n = 3 * (1 << ((ipacked & 7) + 1));
                if (pos + n > d.Length) break;
                palette = new byte[n];
                Buffer.BlockCopy(d, pos, palette, 0, n);
                pos += n;
            }
            bool interlaced = (ipacked & 0x40) != 0;
            if (pos >= d.Length) break;
            int minCode = d[pos++];

            // gather the LZW data sub-blocks
            var lzw = new List<byte>();
            while (pos < d.Length)
            {
                int len = d[pos++];
                if (len == 0) break;
                if (pos + len > d.Length) { len = d.Length - pos; }
                for (int i = 0; i < len; i++) lzw.Add(d[pos + i]);
                pos += len;
            }

            if (iw <= 0 || ih <= 0 || (long)iw * ih > MaxCanvasPixels || palette is null || minCode < 1 || minCode > 11)
            { if (frames.Count == 0) return null; break; }

            var indices = LzwDecode(lzw, minCode, iw * ih);

            // 1) clean up after the previous frame
            if (prevDisposal == 2) ClearRect(canvas, width, height, prevX, prevY, prevW, prevH);
            else if (prevDisposal == 3 && previous != null) { Buffer.BlockCopy(previous, 0, canvas, 0, canvas.Length); previous = null; }

            // 2) remember the canvas if THIS frame asks to be undone afterwards
            if (disposal == 3) { previous = new byte[canvas.Length]; Buffer.BlockCopy(canvas, 0, previous, 0, canvas.Length); }

            // 3) draw
            int[] rowMap = interlaced ? InterlaceRows(ih) : IdentityRows(ih);
            for (int row = 0; row < ih; row++)
            {
                int y = iy + rowMap[row];
                if (y < 0 || y >= height) continue;
                for (int col = 0; col < iw; col++)
                {
                    int x = ix + col;
                    if (x < 0 || x >= width) continue;
                    int srcIdx = row * iw + col;
                    if (srcIdx >= indices.Length) continue;
                    int ci = indices[srcIdx];
                    if (ci == transparentIndex) continue;
                    int p = ci * 3;
                    if (p + 2 >= palette.Length) continue;
                    int o = (y * width + x) * 4;
                    canvas[o] = palette[p]; canvas[o + 1] = palette[p + 1]; canvas[o + 2] = palette[p + 2]; canvas[o + 3] = 255;
                }
            }

            // 4) snapshot the composited canvas as this frame
            frames.Add(new GifFrame { Rgba = Snapshot(canvas, width, height, scale, outW, outH), DelayMs = delayMs });

            prevDisposal = disposal; prevX = ix; prevY = iy; prevW = iw; prevH = ih;
            disposal = 0; delayMs = 100; transparentIndex = -1;
            if (frames.Count >= maxFrames) break;
        }

        return frames.Count == 0 ? null : new GifImage { Width = outW, Height = outH, Scale = scale, Frames = frames };
    }

    private static int SkipSubBlocks(byte[] d, int pos)
    {
        while (pos < d.Length)
        {
            int len = d[pos++];
            if (len == 0) break;
            pos += len;
        }
        return Math.Min(pos, d.Length);
    }

    private static void ClearRect(byte[] canvas, int w, int h, int rx, int ry, int rw, int rh)
    {
        for (int y = Math.Max(0, ry); y < Math.Min(h, ry + rh); y++)
            for (int x = Math.Max(0, rx); x < Math.Min(w, rx + rw); x++)
                Array.Clear(canvas, (y * w + x) * 4, 4);
    }

    private static byte[] Snapshot(byte[] canvas, int w, int h, int scale, int ow, int oh)
    {
        if (scale == 1) return (byte[])canvas.Clone();
        var o = new byte[ow * oh * 4];
        for (int y = 0; y < oh; y++)
            for (int x = 0; x < ow; x++)
                Buffer.BlockCopy(canvas, (Math.Min(h - 1, y * scale) * w + Math.Min(w - 1, x * scale)) * 4, o, (y * ow + x) * 4, 4);
        return o;
    }

    private static int[] IdentityRows(int h)
    {
        var r = new int[h];
        for (int i = 0; i < h; i++) r[i] = i;
        return r;
    }

    private static int[] InterlaceRows(int h)
    {
        var r = new int[h];
        int n = 0;
        foreach (var (start, step) in new[] { (0, 8), (4, 8), (2, 4), (1, 2) })
            for (int y = start; y < h; y += step) r[n++] = y;
        return r;
    }

    /// <summary>Standard GIF LZW with variable code size; stops quietly on damaged data, leaving unfilled pixels as index 0.</summary>
    private static byte[] LzwDecode(List<byte> data, int minCodeSize, int pixelCount)
    {
        var output = new byte[pixelCount];
        int clear = 1 << minCodeSize, eoi = clear + 1;
        var prefix = new short[4096];
        var suffix = new byte[4096];
        var stack = new byte[4097];
        int codeSize = minCodeSize + 1, codeMask = (1 << codeSize) - 1, next = eoi + 1;
        int old = -1; byte first = 0;
        int outPos = 0, bits = 0, accum = 0, bytePos = 0;
        for (int i = 0; i < clear; i++) { prefix[i] = -1; suffix[i] = (byte)i; }

        while (outPos < pixelCount)
        {
            while (bits < codeSize)
            {
                if (bytePos >= data.Count) return output;
                accum |= data[bytePos++] << bits;
                bits += 8;
            }
            int code = accum & codeMask;
            accum >>= codeSize; bits -= codeSize;

            if (code == clear) { codeSize = minCodeSize + 1; codeMask = (1 << codeSize) - 1; next = eoi + 1; old = -1; continue; }
            if (code == eoi) break;
            if (old == -1)
            {
                if (code >= clear) return output;                    // first code after a clear must be a literal
                output[outPos++] = suffix[code]; old = code; first = suffix[code];
                continue;
            }

            int cur = code, sp = 0;
            if (code >= next)                                        // the KwKwK case: code not in the table yet
            {
                if (code > next) return output;                      // corrupt
                stack[sp++] = first; cur = old;
            }
            while (cur >= clear)
            {
                if (sp >= stack.Length - 1) return output;
                stack[sp++] = suffix[cur]; cur = prefix[cur];
                if (cur < 0) return output;
            }
            first = suffix[cur];
            stack[sp++] = first;
            while (sp > 0 && outPos < pixelCount) output[outPos++] = stack[--sp];

            if (next < 4096)
            {
                prefix[next] = (short)old; suffix[next] = first; next++;
                if ((next & codeMask) == 0 && codeSize < 12) { codeSize++; codeMask = (1 << codeSize) - 1; }
            }
            old = code;
        }
        return output;
    }
}
