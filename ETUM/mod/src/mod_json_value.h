#pragma once
// ============================================================
// PURPOSE: Minimal recursive-descent JSON VALUE TREE parser — handles
//          arbitrary nesting (objects-of-objects, arrays of anything),
//          unlike mod_companion_json.h's ParseFlatObject which is
//          deliberately restricted to one flat level.
//          Exists specifically for mod_dino_restore.cpp's own
//          on-disk snapshot JSON format (SerializeToJson's output —
//          customizer/nutrients/mutations/etc. sub-objects, several
//          array fields) — this is dino_restore's OWN file format, never
//          the companion wire protocol, so extending THIS file rather
//          than mod_companion_json.h keeps that file's flat-only
//          boundary intact, matching its own stated intent.
//
// Notes:
//   Reuses mod_companion_json.h's detail::SkipWs/ParseStringLiteral
//   rather than re-implementing string/whitespace handling — same
//   escape-sequence behavior (including \uXXXX surrogate pairs) as
//   the companion protocol's own parser, no reason for these to
//   diverge since they're both just "parse a JSON string literal."
//   Numbers are parsed via strtod into a double — this project's
//   snapshot JSON only ever contains floats/doubles/int32s, all of
//   which round-trip cleanly through double for the value ranges
//   in play here (growth 0-1, health/hunger/etc. small floats,
//   int32 fields well within double's exact-integer range). No
//   precision-loss concern for this specific, known schema.
// ============================================================
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <cstdlib>

#include "mod_companion_json.h" // detail::SkipWs / detail::ParseStringLiteral

namespace ETUM::json {

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object } type = Type::Null;
    bool                                     boolVal = false;
    double                                   numVal = 0.0;
    std::string                              strVal;
    std::vector<JsonValue>                   arrVal;
    std::unordered_map<std::string, JsonValue> objVal;

    bool isObject() const { return type == Type::Object; }
    bool isArray()  const { return type == Type::Array; }

    // Object field access — returns nullptr if not an object or key missing.
    const JsonValue* find(const std::string& key) const
    {
        if (type != Type::Object) return nullptr;
        auto it = objVal.find(key);
        return it == objVal.end() ? nullptr : &it->second;
    }

    double asNumber(double def = 0.0) const { return type == Type::Number ? numVal : def; }
    bool   asBool(bool def = false)  const { return type == Type::Bool ? boolVal : def; }
    std::string asString(const std::string& def = {}) const { return type == Type::String ? strVal : def; }

    // Convenience: field lookup + coercion in one call, for the common
    // "object -> scalar field" case ParseJsonToSnapshot uses constantly.
    double      num(const std::string& key, double def = 0.0) const { auto* v = find(key); return v ? v->asNumber(def) : def; }
    bool        bl(const std::string& key, bool def = false) const { auto* v = find(key); return v ? v->asBool(def) : def; }
    std::string str(const std::string& key, const std::string& def = {}) const { auto* v = find(key); return v ? v->asString(def) : def; }
    const JsonValue* obj(const std::string& key) const { auto* v = find(key); return (v && v->isObject()) ? v : nullptr; }
    const JsonValue* arr(const std::string& key) const { auto* v = find(key); return (v && v->isArray()) ? v : nullptr; }
};

namespace detail {

inline bool ParseValue(const std::string& s, size_t& i, JsonValue& out, int depth);

inline bool ParseArray(const std::string& s, size_t& i, JsonValue& out, int depth)
{
    out.type = JsonValue::Type::Array;
    ++i; // consume '['
    ETUM::companion::json::detail::SkipWs(s, i);
    if (i < s.size() && s[i] == ']') { ++i; return true; }

    while (true) {
        ETUM::companion::json::detail::SkipWs(s, i);
        JsonValue elem;
        if (!ParseValue(s, i, elem, depth + 1)) return false;
        out.arrVal.push_back(std::move(elem));

        ETUM::companion::json::detail::SkipWs(s, i);
        if (i >= s.size()) return false;
        if (s[i] == ',') { ++i; continue; }
        if (s[i] == ']') { ++i; break; }
        return false;
    }
    return true;
}

inline bool ParseObject(const std::string& s, size_t& i, JsonValue& out, int depth)
{
    out.type = JsonValue::Type::Object;
    ++i; // consume '{'
    ETUM::companion::json::detail::SkipWs(s, i);
    if (i < s.size() && s[i] == '}') { ++i; return true; }

    while (true) {
        ETUM::companion::json::detail::SkipWs(s, i);
        std::string key;
        if (!ETUM::companion::json::detail::ParseStringLiteral(s, i, key)) return false;

        ETUM::companion::json::detail::SkipWs(s, i);
        if (i >= s.size() || s[i] != ':') return false;
        ++i;
        ETUM::companion::json::detail::SkipWs(s, i);

        JsonValue val;
        if (!ParseValue(s, i, val, depth + 1)) return false;
        out.objVal.emplace(std::move(key), std::move(val));

        ETUM::companion::json::detail::SkipWs(s, i);
        if (i >= s.size()) return false;
        if (s[i] == ',') { ++i; continue; }
        if (s[i] == '}') { ++i; break; }
        return false;
    }
    return true;
}

inline bool ParseValue(const std::string& s, size_t& i, JsonValue& out, int depth)
{
    // Sane recursion cap — this project's own schema never nests deeper
    // than ~3 levels; 64 is a generous ceiling against malformed/hostile
    // input without meaningfully constraining anything real.
    if (depth > 64) return false;
    ETUM::companion::json::detail::SkipWs(s, i);
    if (i >= s.size()) return false;

    char c = s[i];
    if (c == '{') return ParseObject(s, i, out, depth);
    if (c == '[') return ParseArray(s, i, out, depth);
    if (c == '"') {
        out.type = JsonValue::Type::String;
        return ETUM::companion::json::detail::ParseStringLiteral(s, i, out.strVal);
    }
    if (c == 't' && s.compare(i, 4, "true") == 0) {
        out.type = JsonValue::Type::Bool; out.boolVal = true; i += 4; return true;
    }
    if (c == 'f' && s.compare(i, 5, "false") == 0) {
        out.type = JsonValue::Type::Bool; out.boolVal = false; i += 5; return true;
    }
    if (c == 'n' && s.compare(i, 4, "null") == 0) {
        out.type = JsonValue::Type::Null; i += 4; return true;
    }
    // Number: sign, digits, optional '.', optional exponent — hand this
    // whole span to strtod rather than hand-parsing the grammar ourselves.
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t start = i;
        if (s[i] == '-') ++i;
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' ||
               s[i] == 'e' || s[i] == 'E' || s[i] == '+' || s[i] == '-')) ++i;
        char* end = nullptr;
        double v = strtod(s.c_str() + start, &end);
        if (end == s.c_str() + start) return false;
        out.type = JsonValue::Type::Number;
        out.numVal = v;
        return true;
    }
    return false; // unrecognized token
}

} // namespace detail

// Entry point. Returns false on any structural parse failure — callers
// must treat that as "corrupt/unreadable snapshot file", never crash/throw.
inline bool Parse(const std::string& text, JsonValue& out)
{
    size_t i = 0;
    if (!detail::ParseValue(text, i, out, 0)) return false;
    ETUM::companion::json::detail::SkipWs(text, i);
    return i == text.size(); // reject trailing garbage after the top-level value
}

} // namespace ETUM::json
