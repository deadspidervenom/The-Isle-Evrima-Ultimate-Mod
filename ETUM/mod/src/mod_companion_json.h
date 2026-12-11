#pragma once
// ============================================================
// PURPOSE: Minimal, dependency-free flat-JSON helpers for the Companion
//          App protocol.
//
// Notes:
//   Every command's payload is a FLAT object — string,
//   number, or bool values only, no nesting. This matches the
//   existing project convention of hand-rolled JSON parsing
//   rather than pulling in a JSON library (see plg_config.cpp's
//   GETCONFIG parser, mod_player_store.cpp's writer). If a future
//   command needs a nested payload (e.g. a dino-save object), that
//   command's handler should extend this file rather than every
//   handler inventing its own nested parser.
//   ParseFlatObject() is intentionally forgiving about whitespace
//   but strict about overall shape ({ ... } with "key":value pairs
//   comma-separated). Returns false on structural failure — callers
//   MUST treat a false return as a "Malformed" violation
//   (log + silently drop), never as a crash/throw path.
// ============================================================
#include <string>
#include <unordered_map>
#include <vector>   // GetStringArray
#include <cctype>
#include <cstdlib>

namespace ETUM::companion::json {

// Raw value text per key: quotes already stripped from strings; numbers,
// true/false/null kept as their literal source text so the caller decides
// how to interpret them (GetNumber/GetBool/GetString below do that).
using FlatObject = std::unordered_map<std::string, std::string>;

namespace detail {

inline void SkipWs(const std::string& s, size_t& i)
{
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
        ++i;
}

// Parses a JSON string starting at s[i] == '"'. Advances i past the closing
// quote. Handles \" \\ \/ \n \t \r \b \f and full \uXXXX escapes, including
// surrogate pairs (\uD800-\uDBFF followed by \uDC00-\uDFFF) decoded to a
// single UTF-8-encoded codepoint — e.g. a YouTube playlist link's "&"
// arrives from the C# client as \u0026 (JsonNode's default writer HTML-
// escapes &/</>; the client now uses relaxed escaping instead, but this
// parser needs to handle \uXXXX regardless of what any client sends,
// rather than depend on that client-side setting staying correct forever).
inline bool ParseStringLiteral(const std::string& s, size_t& i, std::string& out)
{
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();

    auto appendUtf8 = [&out](unsigned cp) {
        if (cp <= 0x7F) {
            out.push_back((char)cp);
        } else if (cp <= 0x7FF) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    };
    auto readHex4 = [&s](size_t at, unsigned& cp) -> bool {
        if (at + 4 > s.size()) return false;
        cp = 0;
        for (size_t k = 0; k < 4; ++k) {
            char c = s[at + k];
            cp <<= 4;
            if (c >= '0' && c <= '9') cp |= (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
            else return false;
        }
        return true;
    };

    while (i < s.size() && s[i] != '"') {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[i + 1];
            if (n == '"' || n == '\\' || n == '/') { out.push_back(n); i += 2; continue; }
            if (n == 'n') { out.push_back('\n'); i += 2; continue; }
            if (n == 't') { out.push_back('\t'); i += 2; continue; }
            if (n == 'r') { out.push_back('\r'); i += 2; continue; }
            if (n == 'b') { out.push_back('\b'); i += 2; continue; }
            if (n == 'f') { out.push_back('\f'); i += 2; continue; }
            if (n == 'u') {
                unsigned cp;
                if (!readHex4(i + 2, cp)) {
                    // Malformed \u escape — pass through rather than choke.
                    out.push_back(s[i]);
                    ++i;
                    continue;
                }
                size_t consumed = 6; // "\uXXXX"
                // High surrogate? Look for a following \uDC00-\uDFFF low
                // surrogate to combine into one astral codepoint.
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    unsigned low;
                    if (i + 6 + 6 <= s.size() && s[i + 6] == '\\' && s[i + 7] == 'u' &&
                        readHex4(i + 8, low) && low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        consumed = 12; // "\uXXXX\uXXXX"
                    }
                    // Unpaired high surrogate: encode as-is (best effort;
                    // shouldn't occur from a well-formed sender).
                }
                appendUtf8(cp);
                i += consumed;
                continue;
            }
            // Unknown escape — pass through the backslash and character
            // rather than choking.
            out.push_back(s[i]);
            ++i;
            continue;
        }
        out.push_back(s[i]);
        ++i;
    }
    if (i >= s.size()) return false; // unterminated string
    ++i; // consume closing quote
    return true;
}

} // namespace detail

inline bool ParseFlatObject(const std::string& line, FlatObject& out)
{
    out.clear();
    size_t i = 0;
    detail::SkipWs(line, i);
    if (i >= line.size() || line[i] != '{') return false;
    ++i;
    detail::SkipWs(line, i);

    if (i < line.size() && line[i] == '}') return true; // empty object — valid

    while (true) {
        detail::SkipWs(line, i);
        std::string key;
        if (!detail::ParseStringLiteral(line, i, key)) return false;

        detail::SkipWs(line, i);
        if (i >= line.size() || line[i] != ':') return false;
        ++i;
        detail::SkipWs(line, i);
        if (i >= line.size()) return false;

        std::string value;
        if (line[i] == '"') {
            if (!detail::ParseStringLiteral(line, i, value)) return false;
        }
        else {
            // number / true / false / null — copy the raw token verbatim
            size_t start = i;
            while (i < line.size() && line[i] != ',' && line[i] != '}') ++i;
            value = line.substr(start, i - start);
            // Trim trailing whitespace only (leading already skipped)
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                   value.back() == '\r' || value.back() == '\n'))
                value.pop_back();
        }
        out[key] = value;

        detail::SkipWs(line, i);
        if (i >= line.size()) return false;
        if (line[i] == ',') { ++i; continue; }
        if (line[i] == '}') { ++i; break; }
        return false; // malformed separator
    }
    return true;
}

inline std::string JsonEscape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if      (c == '"')  out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c < 0x20) { char buf[8]; snprintf(buf, sizeof(buf), "\\u%04x", c); out += buf; }
        else out += (char)c;
    }
    return out;
}

inline std::string JsonEscape(const std::wstring& ws)
{
    std::string narrow;
    narrow.reserve(ws.size());
    for (wchar_t c : ws) narrow.push_back((char)(c & 0x7F));
    return JsonEscape(narrow);
}

inline std::string GetString(const FlatObject& obj, const char* key, const std::string& def = {})
{
    auto it = obj.find(key);
    return it == obj.end() ? def : it->second;
}

inline bool Has(const FlatObject& obj, const char* key)
{
    return obj.find(key) != obj.end();
}

inline double GetNumber(const FlatObject& obj, const char* key, double def = 0.0)
{
    auto it = obj.find(key);
    if (it == obj.end() || it->second.empty()) return def;
    char* end = nullptr;
    double v = strtod(it->second.c_str(), &end);
    return (end != it->second.c_str()) ? v : def;
}

inline bool GetBool(const FlatObject& obj, const char* key, bool def = false)
{
    auto it = obj.find(key);
    if (it == obj.end()) return def;
    return it->second == "true";
}

// FlatObject is string->string (see
// its own typedef, above) — no native array member, so a field carrying
// several values follows the same convention colorsJson already
// established: the client serializes its own JSON array into one string
// field, this parses that string back out. Deliberately minimal, not a
// general JSON array parser — no nesting, no escaped quotes inside a
// value — because every current and foreseeable caller (steamId lists)
// is plain digit strings. Malformed input yields fewer/no entries rather
// than throwing.
inline std::vector<std::string> GetStringArray(const FlatObject& obj, const char* key)
{
    std::vector<std::string> out;
    const std::string& text = GetString(obj, key);
    size_t i = 0;
    while (i < text.size()) {
        size_t q1 = text.find('"', i);
        if (q1 == std::string::npos) break;
        size_t q2 = text.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        out.push_back(text.substr(q1 + 1, q2 - q1 - 1));
        i = q2 + 1;
    }
    return out;
}

} // namespace ETUM::companion::json
