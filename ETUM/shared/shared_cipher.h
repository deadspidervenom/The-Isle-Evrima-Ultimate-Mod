#pragma once
// shared_cipher.h — IsleETUM root-channel payload obfuscation cipher
// Header-only, consistent with shared_types.h / shared_protocol.h in this same folder.
// Used by:
//   - IceBot (IsleETUMIceBot)  — EncodeServerBlob() when publishing the root
//     channel description (see icebot_host_publish.h).
//   - MumblePlugin (plugin_isle_positional.dll) — DecodeServerBlob() when
//     parsing the root channel description on mumble_onServerSynchronized
//     (see plg_host_discovery.h).
//
// This is obfuscation, NOT encryption, by design.
//         Every input to every step is either public (the blob's length) or
//         recovered in-band (the Key, pulled out of the first stage's own
//         decoded output). There is nothing here a reader needs to already
//         know to reverse it besides the algorithm itself. Do not represent
//         this to users/operators as an access-control or security boundary.
//
// Layered UNDER's per-character black/white <span> color
//         wrapping — wraps whatever string EncodeServerBlob() below
//         produces; DecodeServerBlob() runs AFTER's <span> tags have
//         already been stripped back out. See icebot_obfuscation.h /
//         plg_host_discovery.h for that layer.
//
// Both EncodeServerBlob()/DecodeServerBlob() must stay byte-for-byte
//         identical between the IceBot and MumblePlugin builds — this file
//         existing in Shared/ (rather than being duplicated per-project) is
//         specifically so the two sides can never drift out of lockstep.
//         Do not fork/edit a copy of this file per project.
//
// STATUS wired up and live — mod_ice_
//         host_publish.cpp calls EncodeServerBlob() on publish,
//         plg_host_discovery.cpp calls DecodeServerBlob() on decode. The
//         "not yet wired up" note that used to sit here was stale. Had a
//         real bug (since fixed, see EncodeServerBlob/
//         DecodeServerBlob's own comments below) that broke discovery
//         for specific host/port/server_id + Key combinations.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace ETUM::cipher {

    // ── 1.11.1 — Character-to-Number Reduction ────────────────────────────────

    // Maps any printable character to 1-26, matching the "letters=1-26" rule
    // an admin thinks in when picking a Key, while still accepting digits
    // and punctuation without crashing or refusing the key.
    inline int CharVal(unsigned char c)
    {
        if (c >= 'a' && c <= 'z') return (c - 'a') + 1;
        if (c >= 'A' && c <= 'Z') return (c - 'A') + 1;
        if (c >= '0' && c <= '9') return (c - '0');       // digits: 0-9
        return (static_cast<int>(c) % 26) + 1;            // anything else: folded into 1-26
    }

    // Reduces an arbitrary-length Key string to a single seed in [1, 1000].
    // The clamp is intentional and load-bearing: it keeps the resulting PRNG
    // seed space small and fixed regardless of how long an admin's chosen Key
    // is, and both server and client compute this the same way from the same
    // recovered Key string, so no separate transmission of the numeric value
    // is ever needed.
    inline int KeyValue(const std::string& key)
    {
        long long sum = 0;
        for (unsigned char c : key) sum += CharVal(c);
        if (sum <= 0) sum = 1;                            // guard: empty/degenerate key
        return static_cast<int>(((sum - 1) % 1000) + 1);  // 1..1000 inclusive
    }

    // ── 1.11.2 — Keyed Byte-Stream Generator ───────────────────────────────────

    // Deterministic keystream: same seed + same length always produces the
    // same byte sequence on both the Ice bot and the plugin. Not
    // cryptographically secure — deliberately so, per the "obfuscation, not
    // encryption" framing above.
    inline std::vector<uint8_t> KeyStream(uint32_t seed, size_t len)
    {
        std::vector<uint8_t> out;
        out.reserve(len);
        uint32_t state = seed ? seed : 0x9E3779B9u;  // avoid a zero seed locking the LCG
        for (size_t i = 0; i < len; ++i)
        {
            // Standard Numerical-Recipes-style LCG constants — fine here since
            // this only needs to be repeatable, not unpredictable.
            state = state * 1664525u + 1013904223u;
            out.push_back(static_cast<uint8_t>((state >> 16) & 0xFF));
        }
        return out;
    }

    // Additive shift over the printable ASCII range [0x20, 0x7E], wrapping
    // within that range so the output is always safely embeddable in the
    // channel description's HTML and can never itself produce '<', '>',
    // '[', or ']' bytes that could be mistaken for markup or for the
    // [isle-ETUM]/[/isle-ETUM] delimiter tags. Symmetric: calling this a
    // second time with the same keystream undoes the first call.
    inline std::string ShiftText(const std::string& in, const std::vector<uint8_t>& stream)
    {
        constexpr int kLo = 0x20, kHi = 0x7E, kRange = kHi - kLo + 1;
        std::string out(in.size(), '\0');
        for (size_t i = 0; i < in.size(); ++i)
        {
            int c = static_cast<unsigned char>(in[i]);
            int k = stream[i % stream.size()] % kRange;
            int shifted = c;
            if (c >= kLo && c <= kHi)
                shifted = kLo + ((c - kLo + k) % kRange);
            out[i] = static_cast<char>(shifted);
        }
        return out;
    }

    inline std::string UnshiftText(const std::string& in, const std::vector<uint8_t>& stream)
    {
        constexpr int kLo = 0x20, kHi = 0x7E, kRange = kHi - kLo + 1;
        std::string out(in.size(), '\0');
        for (size_t i = 0; i < in.size(); ++i)
        {
            int c = static_cast<unsigned char>(in[i]);
            int k = stream[i % stream.size()] % kRange;
            int shifted = c;
            if (c >= kLo && c <= kHi)
                shifted = kLo + (((c - kLo - k) % kRange + kRange) % kRange);
            out[i] = static_cast<char>(shifted);
        }
        return out;
    }

    // ── 1.11.3 — Encode (IceBot / server side) ─────────────────────────────────

    // Previously used a '~' separator character and
    // combined.find('~') to split the encoded payload from the embedded
    // Key at decode time. That was broken: ShiftText's own shift range
    // (kLo..kHi above) is the FULL printable-ASCII range, 0x20 through
    // 0x7E inclusive — and 0x7E IS '~'. So any byte of the real payload
    // that happened to shift to exactly '~' for a given host/port/
    // server_id + Key combination would be found by combined.find('~')
    // INSTEAD of the real separator, silently truncating the recovered
    // payload and corrupting the recovered Key. This was deterministic
    // for specific (payload, Key) pairs — not a rare fluke — and is what
    // was actually causing "no usable discovery results" even though the
    // [isle-ETUM] block was visibly present in the channel description.
    //
    // Fixed by dropping separator-scanning entirely: `combined` now
    // carries encodedPayload's own length as a fixed-width decimal
    // header instead of relying on any byte value being "reserved." No
    // character value is special any more, so this can't collide no
    // matter what the payload or the admin's Key contain — the old "avoid
    // '~' in your Key" restriction is gone along with it.
    inline constexpr int    kLengthHeaderDigits  = 4;    // payload up to 9999 bytes — far beyond any real host=..;port=..;server_id=.. string
    inline constexpr size_t kMaxEncodablePayload = 9999; // 10^kLengthHeaderDigits - 1; keep in sync if kLengthHeaderDigits changes

    // Added alongside shared_obfuscation.h's removal of
    // its per-character <span> wrap: that layer used to put every data
    // byte inside its own span's text content, which was never actually
    // a guarantee against a byte being read as markup by whatever
    // eventually renders the description, but removing it removes even
    // that incidental buffer. host/port never contain these characters
    // in practice; server_id and the admin's own Key are free text, so
    // this strips '<', '>', '[', ']' from anything handed to
    // EncodeServerBlob before it's used — cheap, and it means neither an
    // admin's chosen server_id/Key nor anything shifted from it can ever
    // collide with the [isle-ETUM]/[/isle-ETUM] delimiters or look like
    // HTML markup once published.
    inline std::string StripMarkupChars(const std::string& s)
    {
        std::string out;
        out.reserve(s.size());
        for (char c : s) {
            if (c == '<' || c == '>' || c == '[' || c == ']') continue;
            out.push_back(c);
        }
        return out;
    }

    // Payload is the plain "host=..;port=..;server_id=.." string from
    // unchanged in format. Key is the admin-chosen string from
    // ETUM.ini's [mumble] payload_cipher_key. Returns the final string to
    // place between the [isle-ETUM]/[/isle-ETUM] delimiters. Returns
    // empty on failure — only possible if payload exceeds
    // kMaxEncodablePayload, which no real host/port/server_id payload
    // should ever come close to; callers already treat an empty/
    // undecodable published blob as "discovery unavailable" and fall
    // back cleanly.
    inline std::string EncodeServerBlob(const std::string& rawPayload, const std::string& rawKey)
    {
        const std::string payload = StripMarkupChars(rawPayload);
        const std::string key     = StripMarkupChars(rawKey);
        if (payload.size() > kMaxEncodablePayload) return {};

        // Stage 1: encode the payload using a keystream seeded from the Key.
        const int keyValue = KeyValue(key);
        const auto stream1  = KeyStream(static_cast<uint32_t>(keyValue), payload.size());
        const std::string encodedPayload = ShiftText(payload, stream1);

        // Combine: a fixed-width decimal length header for encodedPayload,
        // then encodedPayload itself, then the Key in the clear (the Key
        // only becomes recoverable AFTER stage 2 is undone). See this
        // function's own header comment for why this replaced a '~'
        // separator.
        char lenBuf[kLengthHeaderDigits + 1];
        snprintf(lenBuf, sizeof(lenBuf), "%0*zu", kLengthHeaderDigits, encodedPayload.size());
        const std::string combined = std::string(lenBuf, (size_t)kLengthHeaderDigits) + encodedPayload + key;

        // Stage 2: encode the combined string using a keystream seeded purely
        // from its own length — no secret input, so this stage alone is
        // trivially reversible by anyone, which is fine: it exists only to
        // keep the Key from sitting in the blob in the clear, not to add
        // real strength.
        const uint32_t lengthSeed = static_cast<uint32_t>(combined.size()) * 2654435761u; // mix
        const auto stream2 = KeyStream(lengthSeed, combined.size());
        return ShiftText(combined, stream2);
    }

    // ── 1.11.4 — Decode (MumblePlugin / client side) ───────────────────────────

    // finalBlob is the text between [isle-ETUM]/[/isle-ETUM] AFTER the
    // <span style="color:...">...</span> tags have already been
    // stripped. Stripping tags happens first; decoding happens on what's left.
    // Returns the original "host=..;port=..;server_id=.." payload, or an
    // empty string if the blob is malformed (length header unreadable or
    // out of range, etc). See EncodeServerBlob's own header comment for
    // why this no longer scans for a separator character.
    inline std::string DecodeServerBlob(const std::string& finalBlob)
    {
        if (finalBlob.empty()) return {};

        // Stage 1 undo: recompute the same length-derived seed the encoder
        // used — nothing secret needed, the blob's own size is public.
        const uint32_t lengthSeed = static_cast<uint32_t>(finalBlob.size()) * 2654435761u;
        const auto stream2 = KeyStream(lengthSeed, finalBlob.size());
        const std::string combined = UnshiftText(finalBlob, stream2);

        // Read the fixed-width decimal length header off the front — see
        // EncodeServerBlob's own header comment for why this replaced a
        // '~' separator scan.
        if (combined.size() < (size_t)kLengthHeaderDigits) return {}; // malformed — bail safely
        size_t encLen = 0;
        for (int i = 0; i < kLengthHeaderDigits; ++i) {
            char c = combined[(size_t)i];
            if (c < '0' || c > '9') return {}; // malformed — bail safely
            encLen = encLen * 10 + (size_t)(c - '0');
        }
        if (combined.size() < (size_t)kLengthHeaderDigits + encLen) return {}; // malformed — bail safely

        const std::string encodedPayload = combined.substr((size_t)kLengthHeaderDigits, encLen);
        const std::string key            = combined.substr((size_t)kLengthHeaderDigits + encLen);

        // Stage 2 undo: recompute the Key's numeric seed the same way the
        // encoder did, now that the Key itself has been recovered in-band.
        const int keyValue = KeyValue(key);
        const auto stream1 = KeyStream(static_cast<uint32_t>(keyValue), encodedPayload.size());
        return UnshiftText(encodedPayload, stream1);
    }

    // Convenience: round-trip self-check used by the self-healing
    // verify-and-reapply loop (icebot_obfuscation.h) — confirms the
    // currently-published blob still decodes to the expected payload, not
    // just that its <span> markup is superficially present.
    inline bool VerifyRoundTrip(const std::string& finalBlob, const std::string& expectedPayload)
    {
        return DecodeServerBlob(finalBlob) == expectedPayload;
    }

} // namespace ETUM::cipher
