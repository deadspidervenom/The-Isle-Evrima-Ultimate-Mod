using System;
using System.Collections.Generic;

namespace IsleCompanion.App.Utils;

/// <summary>An animation colour — red/green/blue in 0..1, the same unit the server stores. Alpha is not animated: a dino's skin fields are always fully opaque.</summary>
public readonly record struct AnimRgb(double R, double G, double B);

/// <summary>
/// The animated-skin maths, ported from the server's mod_skin_animation.h so the app's previews show
/// exactly what the dino will do. THE TWO MUST MATCH: if a type is added or changed there, change it
/// here too (and in SkinAnimationTypes). The server is authoritative; this is only ever a preview.
///
/// Every function takes the loop position t in [0,1) and 2+ colours, and is stateless — the colour at
/// any moment depends only on the clock, so there is no per-preview state to keep.
/// </summary>
public static class SkinAnimationMath
{
    private static double Clamp01(double x) => x < 0 ? 0 : (x > 1 ? 1 : x);
    private static double EaseCos(double x) { x = Clamp01(x); return 0.5 - 0.5 * Math.Cos(Math.PI * x); }   // slow-fast-slow
    private static double EaseOut(double x) { x = Clamp01(x); return 1 - (1 - x) * (1 - x); }               // fast, then settling
    private static AnimRgb Lerp(AnimRgb a, AnimRgb b, double t) =>
        new(a.R + (b.R - a.R) * t, a.G + (b.G - a.G) * t, a.B + (b.B - a.B) * t);

    /// <summary>The colour at wall-clock time <paramref name="nowMs"/>. Unknown types fall back to "fade", same as the server.</summary>
    public static AnimRgb Evaluate(string type, IReadOnlyList<AnimRgb> c, long nowMs, long durationMs, long phaseMs)
    {
        if (c.Count == 0) return default;
        if (c.Count < 2) return c[0];
        long dur = Math.Max(durationMs, 1);
        double t = (double)(((nowMs + phaseMs) % dur + dur) % dur) / dur;
        return type switch
        {
            "sway"    => Sway(c, t),
            "breathe" => Breathe(c, t),
            "pulse"   => Pulse(c, t),
            "step"    => Step(c, t),
            "blink"   => Blink(c, t),
            "heartbeat" => Heartbeat(c, t),
            "bounce"  => Bounce(c, t),
            "flicker" => Flicker(c, t),
            "spectrum" => Spectrum(c, t),
            "ramp"    => Ramp(c, t),
            "strobe"  => Strobe(c, t),
            "twinkle" => Twinkle(c, t),
            _         => Fade(c, t),
        };
    }

    // fade: constant-speed crossfade c0 -> c1 -> ... -> c(n-1) -> back to c0.
    private static AnimRgb Fade(IReadOnlyList<AnimRgb> c, double t)
    {
        int n = c.Count;
        double pos = t * n;
        int leg = Math.Min((int)pos, n - 1);
        return Lerp(c[leg], c[(leg + 1) % n], pos - leg);
    }

    // sway: fade with every leg eased — lingers on each colour.
    private static AnimRgb Sway(IReadOnlyList<AnimRgb> c, double t)
    {
        int n = c.Count;
        double pos = t * n;
        int leg = Math.Min((int)pos, n - 1);
        return Lerp(c[leg], c[(leg + 1) % n], EaseCos(pos - leg));
    }

    // breathe: up through the colours and back down (ping-pong, no wrap jump), eased, with a rest at each end.
    private static AnimRgb Breathe(IReadOnlyList<AnimRgb> c, double t)
    {
        int n = c.Count;
        int legs = 2 * (n - 1);
        double pos = t * legs;
        int leg = Math.Min((int)pos, legs - 1);
        double x = pos - leg;
        x = Clamp01((x - 0.1) / 0.8);
        double e = EaseCos(x);
        int from = leg < n - 1 ? leg : legs - leg;
        int to   = leg < n - 1 ? leg + 1 : legs - leg - 1;
        return Lerp(c[from], c[to], e);
    }

    // pulse: a heartbeat. c0 rests; the loop has (n-1) beats, beat k flashing to c(k+1): fast rise, slow settle.
    private static AnimRgb Pulse(IReadOnlyList<AnimRgb> c, double t)
    {
        int beats = c.Count - 1;
        double pos = t * beats;
        int k = Math.Min((int)pos, beats - 1);
        double x = pos - k;
        double amt = x < 0.15 ? EaseOut(x / 0.15) : 1 - EaseCos((x - 0.15) / 0.85);
        return Lerp(c[0], c[k + 1], amt);
    }

    // step: hard cuts, equal time on each colour.
    private static AnimRgb Step(IReadOnlyList<AnimRgb> c, double t) => c[Math.Min((int)(t * c.Count), c.Count - 1)];

    // ── added (more variety) ────────────────────────────────────────

    // Deterministic "randomness" for flicker / twinkle: a pure function of (cell, seed) in integer maths, so the
    // server and this preview produce the SAME flicker and the loop repeats exactly.
    private static uint Hash32(uint x)
    {
        unchecked
        {
            x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
            return x;
        }
    }
    private static double Hash01(uint cell, uint seed) { unchecked { return (Hash32(cell * 0x9E3779B1U + seed) >> 8) / 16777216.0; } }
    private static double Smooth(double x) { x = Clamp01(x); return x * x * (3 - 2 * x); }

    // heartbeat: lub-dub. c0 rests; each beat is a strong flash then a softer one, then a pause. (n-1) beats per loop.
    private static AnimRgb Heartbeat(IReadOnlyList<AnimRgb> c, double t)
    {
        int beats = c.Count - 1;
        double pos = t * beats;
        int k = Math.Min((int)pos, beats - 1);
        double x = pos - k;
        static double Bump(double y) { double s = Math.Sin(Math.PI * Clamp01(y)); return s * s; }
        double amt = 0;
        if (x < 0.18) amt = Bump(x / 0.18);
        else if (x < 0.36) amt = 0.65 * Bump((x - 0.18) / 0.18);
        return Lerp(c[0], c[k + 1], amt);
    }

    // bounce: ping-pong through the colours at constant speed — breathe without the easing or the rests.
    private static AnimRgb Bounce(IReadOnlyList<AnimRgb> c, double t)
    {
        int n = c.Count;
        int legs = 2 * (n - 1);
        double pos = t * legs;
        int leg = Math.Min((int)pos, legs - 1);
        double x = pos - leg;
        int from = leg < n - 1 ? leg : legs - leg;
        int to   = leg < n - 1 ? leg + 1 : legs - leg - 1;
        return Lerp(c[from], c[to], x);
    }

    // ramp: climbs steadily c0 -> c(n-1), then snaps back to c0 (a sawtooth).
    private static AnimRgb Ramp(IReadOnlyList<AnimRgb> c, double t)
    {
        int n = c.Count;
        double pos = t * (n - 1);
        int leg = Math.Min((int)pos, n - 2);
        return Lerp(c[leg], c[leg + 1], pos - leg);
    }

    // strobe: rapid hard flashes cycling through the colours, 6 times per loop.
    private const int StrobeRepeats = 6;
    private static AnimRgb Strobe(IReadOnlyList<AnimRgb> c, double t) => c[(int)(t * (c.Count * StrobeRepeats)) % c.Count];

    // flicker: wanders erratically between the colours; 24 random targets per loop, smoothly joined, wrapping.
    private const uint FlickerCells = 24;
    private static AnimRgb Flicker(IReadOnlyList<AnimRgb> c, double t)
    {
        int n = c.Count;
        double pos = t * FlickerCells;
        uint i = Math.Min((uint)pos, FlickerCells - 1);
        double a = Hash01(i, 101u), b = Hash01((i + 1) % FlickerCells, 101u);
        double v = a + (b - a) * Smooth(pos - i);
        double p = Clamp01(v) * (n - 1);
        int leg = Math.Min((int)p, n - 2);
        return Lerp(c[leg], c[leg + 1], p - leg);
    }

    // twinkle: rests on c0 with brief random sparkles of the other colours; 32 slots per loop.
    private const uint TwinkleCells = 32;
    private static AnimRgb Twinkle(IReadOnlyList<AnimRgb> c, double t)
    {
        int n = c.Count;
        double pos = t * TwinkleCells;
        uint i = Math.Min((uint)pos, TwinkleCells - 1);
        double x = pos - i;
        if (Hash01(i, 7u) < 0.33 && x > 0.2 && x < 0.8)
        {
            int k = 1 + Math.Min((int)(Hash01(i, 13u) * (n - 1)), n - 2);
            return c[k];
        }
        return c[0];
    }

    // spectrum: rotates the FIRST colour's hue once round the colour wheel per loop, keeping its strength
    // (saturation/brightness floored so a grey or near-black first colour still shows colour). Other colours unused.
    private static AnimRgb Spectrum(IReadOnlyList<AnimRgb> c, double t)
    {
        RgbToHsv(c[0], out double h, out double s, out double v);
        return HsvToRgb(h + t, Math.Max(s, 0.55), Math.Max(v, 0.4));
    }

    private static void RgbToHsv(AnimRgb c, out double h, out double s, out double v)
    {
        double mx = Math.Max(c.R, Math.Max(c.G, c.B)), mn = Math.Min(c.R, Math.Min(c.G, c.B)), d = mx - mn;
        v = mx;
        s = mx <= 0 ? 0 : d / mx;
        if (d <= 0) { h = 0; return; }
        if (mx == c.R)      h = ((c.G - c.B) / d) % 6.0;
        else if (mx == c.G) h = (c.B - c.R) / d + 2.0;
        else                h = (c.R - c.G) / d + 4.0;
        h /= 6.0;
        if (h < 0) h += 1.0;
    }

    private static AnimRgb HsvToRgb(double h, double s, double v)
    {
        h -= Math.Floor(h);
        double c = v * s, x = c * (1 - Math.Abs((h * 6.0) % 2.0 - 1)), m = v - c;
        double r = 0, g = 0, b = 0;
        switch ((int)(h * 6.0))
        {
            case 0: r = c; g = x; break;
            case 1: r = x; g = c; break;
            case 2: g = c; b = x; break;
            case 3: g = x; b = c; break;
            case 4: r = x; b = c; break;
            default: r = c; b = x; break;
        }
        return new AnimRgb(r + m, g + m, b + m);
    }

    // blink: sits on c0, then snaps to each other colour in turn for a moment and back.
    private static AnimRgb Blink(IReadOnlyList<AnimRgb> c, double t)
    {
        if (t < 0.7) return c[0];
        double x = (t - 0.7) / 0.3;
        int k = 1 + Math.Min((int)(x * (c.Count - 1)), c.Count - 2);
        return c[k];
    }
}
