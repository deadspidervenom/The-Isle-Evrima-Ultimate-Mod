#pragma once
// shared_obfuscation.h — IsleETUM root-channel description delimiter wrap/unwrap
// Header-only, consistent with shared_types.h / shared_protocol.h / shared_cipher.h
// in this same folder. Used by:
//   - version.dll's mod_ice_obfuscation.cpp (WrapForPublish — encode side)
//   - plugin_isle_positional.dll's plg_host_discovery.cpp (UnwrapPublished — decode side)
//
// This file existing in Shared/ (rather than each binary keeping
//         its own copy) is specifically so the wrap and unwrap logic can
//         never drift out of lockstep with each other — see
//         shared_cipher.h's identical rationale for the cipher layer this
//         sits on top of. Do not fork/edit a per-project copy.
//
// Layering (outermost to innermost), unchanged from
//         mod_ice_host_publish.h's documented publish pipeline:
//           [isle-ETUM] <blob> [/isle-ETUM]
//           ^ delimiters        ^ WrapForPublish/UnwrapPublished (THIS FILE)
//         with <blob> being shared_cipher.h's EncodeServerBlob() output.
//
// Previously wrapped the blob in a per-character
// <span style="color:#000000/#FFFFFF">c</span> sequence (alternating
// black/white), meant as visual camouflage so it looked like ordinary
// rich-text formatting rather than obviously machine-generated data.
// That cost ~37 bytes of markup per character of payload — for a
// combined blob (length header + payload + admin key) of even a modest
// length, the published channel description ballooned to several KB.
// That size is what was actually causing persistent "root channel
// description not yet synchronized" discovery failures: the Mumble
// Plugin API's blob-sync mechanism (see plg_host_discovery.cpp's own
// comment on EC_UNSYNCHRONIZED_BLOB) wasn't reliably completing within
// TryDiscover's retry window for a blob that size. The project's own call
// was that the camouflage wasn't worth that cost — removed
// entirely. The blob now sits directly between the
// [isle-ETUM]/[/isle-ETUM] delimiters as plain text, no per-character
// markup at all, which also means this layer no longer offers even
// incidental protection against a data byte being mistaken for markup —
// see shared_cipher.h's own comment on the '<'/'>'/'['/']' guard added
// there for the same reason.

#include <string>

namespace ETUM::obfuscation {

    inline constexpr char kDelimOpen[]  = "[isle-ETUM]";
    inline constexpr char kDelimClose[] = "[/isle-ETUM]";

    // Wraps `blob` (shared_cipher.h's EncodeServerBlob() output, or the raw
    // payload if the cipher is disabled) in the [isle-ETUM]/[/isle-ETUM]
    // delimiters. No per-character markup any more — see this file's own
    // header comment.
    inline std::string WrapForPublish(const std::string& blob)
    {
        std::string out;
        out.reserve(blob.size() + (sizeof(kDelimOpen) - 1) + (sizeof(kDelimClose) - 1));
        out += kDelimOpen;
        out += blob;
        out += kDelimClose;
        return out;
    }

    // Reverses WrapForPublish(): strips the [isle-ETUM]/[/isle-ETUM]
    // delimiters and returns the raw blob between them (ready for
    // shared_cipher.h's DecodeServerBlob()). Returns an empty string if
    // the delimiters aren't found at all (no [isle-ETUM] section present
    // — e.g. talking to a Mumble server with no IsleETUM-published
    // description yet).
    inline std::string UnwrapPublished(const std::string& fullDescription)
    {
        auto openPos  = fullDescription.find(kDelimOpen);
        auto closePos = fullDescription.find(kDelimClose);
        if (openPos == std::string::npos || closePos == std::string::npos || closePos <= openPos)
            return {};

        const size_t innerStart = openPos + (sizeof(kDelimOpen) - 1);
        if (innerStart > closePos) return {};
        return fullDescription.substr(innerStart, closePos - innerStart);
    }

} // namespace ETUM::obfuscation
