// ============================================================
// PURPOSE: Per-player data persistence implementation.
//
// Notes:
//   All writes go through a single background thread to avoid I/O on
//   game thread (SetAdminCred hook) or IOCP thread (TCP server).
//   Per-player directory: TheIsleETUM\data\players\<steamid64>\
//   Created on first write for that steam ID.
//   JSON payloads are hand-built strings — no JSON library required.
//   All values are sanitised (no unescaped quotes in strings we write).
//   MySQL wiring — see mod_player_store.h's own
//   for the full design; this file just implements it. Short
//   version: useMysql() gates every write/read branch below;
//   when it's true, writes go to MySQL ONLY (no file, no dual
//   write) and reads come from MySQL ONLY. The dbXxx() methods
//   just above processItem() are the whole MySQL surface.
// ============================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fstream>
#include "mod_skin_animation.h"  // custom-slot animations <-> slotN_anim_* columns
#include "mod_json_value.h"      // ETUM::json::Parse/JsonValue — splits the blob payloads into columns
#include "mod_companion_json.h"   // ParseFlatObject — points ledger read-back, and every MySQL write path below
#include <sstream>
#include <ctime>
#include <cstdio>
#include <algorithm>
#include <map>
#include <set>
#include <optional>

#include "mod_player_store.h"
#include "mod_logger.h"
#include "mod_features.h"        // g_features.IsEnabled(FeatureId::MySQLMirroring) — see useMysql()
#include "mod_config.h"          // InjConfig — mysqlHost/Port/User/Password/Database

namespace ETUM {

extern InjConfig g_cfg;

PlayerStore g_playerStore;

// ── Helpers ───────────────────────────────────────────────────────────────────

static std::string WideToUtf8(const std::wstring& ws)
{
    if (ws.empty()) return {};
    int need = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string s(need - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), need, nullptr, nullptr);
    return s;
}

// Escape a narrow string for JSON (only handles common cases — our strings are ASCII IDs or UTF-8 names)
static std::string JsonEscape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        if      (c == '"')  { out += "\\\""; }
        else if (c == '\\') { out += "\\\\"; }
        else if (c < 0x20)  { char buf[8]; snprintf(buf, sizeof(buf), "\\u%04x", c); out += buf; }
        else                { out += (char)c; }
    }
    return out;
}

static std::string JsonEscape(const std::wstring& ws)
{
    return JsonEscape(WideToUtf8(ws));
}

// ISO-8601 UTC timestamp
static std::string UtcNow()
{
    SYSTEMTIME st;
    GetSystemTime(&st);
    char buf[32];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

// Every ts field this file writes comes from UtcNow() above, always
// exactly "YYYY-MM-DDTHH:MM:SSZ" — so this only needs to handle that one
// exact shape, not general ISO-8601, to produce what MySQL's DATETIME
// wants: "YYYY-MM-DD HH:MM:SS". Returns empty on anything shorter than
// expected, which callers treat as "skip this row" same as an empty ts
// already does in the file-based ReadPointsLedger.
static std::string IsoToMySqlDateTime(const std::string& iso)
{
    if (iso.size() < 19) return {};
    std::string out = iso.substr(0, 19);
    out[10] = ' ';
    return out;
}

// ── File I/O ─────────────────────────────────────────────────────────────────

bool PlayerStore::appendLine(const std::wstring& path, const std::string& line)
{
    HANDLE hFile = CreateFileW(
        path.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) return false;

    std::string data = line + "\n";
    DWORD written = 0;
    bool ok = WriteFile(hFile, data.c_str(), (DWORD)data.size(), &written, nullptr) != FALSE;
    CloseHandle(hFile);
    return ok && written == (DWORD)data.size();
}

bool PlayerStore::overwriteFile(const std::wstring& path, const std::string& content)
{
    // Atomic write via temp file
    std::wstring tmp = path + L".tmp";
    HANDLE hFile = CreateFileW(
        tmp.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    bool ok = WriteFile(hFile, content.c_str(), (DWORD)content.size(), &written, nullptr) != FALSE;
    CloseHandle(hFile);

    if (!ok || written != (DWORD)content.size()) {
        DeleteFileW(tmp.c_str());
        return false;
    }

    MoveFileExW(tmp.c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    return true;
}

// ── Directory management ──────────────────────────────────────────────────────

void PlayerStore::onCameraCurveState(const std::wstring& steamId64, const std::string& jsonPayload)
{
    enqueue({ WriteKind::CameraCurveState, steamId64, jsonPayload });
}

void PlayerStore::ensurePlayerDir(const std::wstring& steamId64)
{
    std::wstring dir = m_playersDir + L"\\" + steamId64;
    CreateDirectoryW(dir.c_str(), nullptr); // no-op if exists
}

// ── Queue ─────────────────────────────────────────────────────────────────────

void PlayerStore::enqueue(WriteItem item)
{
    if (!m_running.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(m_queueMtx);
    m_queue.push_back(std::move(item));
}

// ── Public API ────────────────────────────────────────────────────────────────

void PlayerStore::onConnect(const std::wstring& steamId64,
                            const std::wstring& displayName,
                            bool isAdminCred)
{
    std::string now = UtcNow();

    // player_data.json overwrite
    std::string pdata;
    pdata.reserve(256);
    pdata += "{\n";
    pdata += "  \"steamId64\": \"" + WideToUtf8(steamId64) + "\",\n";
    pdata += "  \"displayName\": \"" + JsonEscape(displayName) + "\",\n";
    pdata += "  \"isAdminCred\": " + std::string(isAdminCred ? "true" : "false") + ",\n";
    pdata += "  \"lastSeen\": \"" + now + "\"\n";
    pdata += "}\n";
    enqueue({ WriteKind::PlayerData, steamId64, std::move(pdata) });

    // sessions.ndjson append
    std::string sev;
    sev.reserve(200);
    sev += "{\"event\":\"connect\",\"ts\":\"" + now + "\"";
    sev += ",\"steamId64\":\"" + WideToUtf8(steamId64) + "\"";
    sev += ",\"displayName\":\"" + JsonEscape(displayName) + "\"";
    sev += ",\"isAdmin\":" + std::string(isAdminCred ? "true" : "false");
    sev += "}";
    enqueue({ WriteKind::SessionEvent, steamId64, std::move(sev) });
}

void PlayerStore::onDisconnect(const std::wstring& steamId64, bool safeLogged)
{
    std::string now = UtcNow();
    std::string sev;
    sev += "{\"event\":\"disconnect\",\"ts\":\"" + now + "\"";
    sev += ",\"steamId64\":\"" + WideToUtf8(steamId64) + "\"";
    sev += ",\"safeLogged\":" + std::string(safeLogged ? "true" : "false") + "}";
    enqueue({ WriteKind::SessionEvent, steamId64, std::move(sev) });
}

void PlayerStore::onMumbleLink(const std::wstring& steamId64, const std::string& certHash,
    bool linkedWithoutIp)
{
    std::string now = UtcNow();
    std::string sev;
    sev += "{\"event\":\"mumble_link\",\"ts\":\"" + now + "\"";
    sev += ",\"steamId64\":\"" + WideToUtf8(steamId64) + "\"";
    sev += ",\"certHash\":\"" + JsonEscape(certHash) + "\"";
    sev += ",\"linkedWithoutIp\":" + std::string(linkedWithoutIp ? "true" : "false") + "}";
    enqueue({ WriteKind::MumbleLink, steamId64, std::move(sev) });
}

void PlayerStore::onChat(const std::wstring& steamId64,
                         const std::wstring& senderName,
                         const std::wstring& messageText,
                         const std::string&  chatMode,
                         bool isAdmin)
{
    // Used to build the final "[ts] [mode] name: text"
    // display line right here and queue that as item.payload. Now queues
    // a small structured payload instead, so processItem()'s MySQL branch
    // can bind real columns (player_chat_log) without parsing a display
    // string back apart — the file branch builds the SAME display line
    // this always produced, just at write time now. See schema.sql's
    // player_chat_log comment.
    std::string now = UtcNow();
    std::string payload;
    payload += "{\"ts\":\"" + now + "\"";
    payload += ",\"senderName\":\"" + JsonEscape(senderName) + "\"";
    payload += ",\"messageText\":\"" + JsonEscape(messageText) + "\"";
    payload += ",\"chatMode\":\"" + JsonEscape(chatMode) + "\"";
    payload += ",\"isAdmin\":" + std::string(isAdmin ? "true" : "false") + "}";
    enqueue({ WriteKind::ChatLine, steamId64, std::move(payload) });
}

std::string PlayerStore::readFileUtf8(const std::wstring& path)
{
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 8 * 1024 * 1024) {
        CloseHandle(hFile); return {};
    }
    std::string buf((size_t)sz.QuadPart, '\0');
    DWORD read = 0;
    BOOL ok = ReadFile(hFile, buf.data(), (DWORD)sz.QuadPart, &read, nullptr);
    CloseHandle(hFile);
    if (!ok) return {};
    buf.resize(read);
    return buf;
}

// Simple flat "key": value merge — treats item.payload as a flat JSON
// object of fields-to-set (only the fields present get overwritten; every
// other field already in player_data.json is preserved verbatim).
void PlayerStore::mergeIntoPlayerData(const std::wstring& dir, const std::string& fieldsJson)
{
    std::wstring path = dir + L"\\player_data.json";
    std::string existing = readFileUtf8(path);

    // Parse existing into an ordered key->value string map (values kept as
    // raw JSON literal text, same convention as mod_companion_json.h).
    std::vector<std::pair<std::string, std::string>> fields;
    auto parseFlat = [](const std::string& json, std::vector<std::pair<std::string, std::string>>& out) {
        size_t i = json.find('{');
        if (i == std::string::npos) return;
        ++i;
        while (i < json.size() && json[i] != '}') {
            while (i < json.size() && (json[i] == ' ' || json[i] == '\n' || json[i] == '\r' || json[i] == ',')) ++i;
            if (i >= json.size() || json[i] == '}') break;
            if (json[i] != '"') { ++i; continue; }
            size_t keyStart = ++i;
            size_t keyEnd = json.find('"', keyStart);
            if (keyEnd == std::string::npos) break;
            std::string key = json.substr(keyStart, keyEnd - keyStart);
            i = keyEnd + 1;
            while (i < json.size() && (json[i] == ' ' || json[i] == ':')) ++i;
            std::string value;
            if (i < json.size() && json[i] == '"') {
                size_t valStart = ++i;
                std::string raw;
                while (i < json.size() && json[i] != '"') {
                    if (json[i] == '\\' && i + 1 < json.size()) { raw.push_back(json[i]); raw.push_back(json[i + 1]); i += 2; continue; }
                    raw.push_back(json[i]); ++i;
                }
                value = "\"" + raw + "\"";
                ++i;
            }
            else {
                size_t valStart = i;
                while (i < json.size() && json[i] != ',' && json[i] != '}' && json[i] != '\n') ++i;
                value = json.substr(valStart, i - valStart);
                // trim trailing ws
                while (!value.empty() && (value.back() == ' ' || value.back() == '\r' || value.back() == '\n')) value.pop_back();
            }
            out.push_back({ key, value });
        }
        };

    parseFlat(existing, fields);

    std::vector<std::pair<std::string, std::string>> newFields;
    parseFlat(fieldsJson, newFields);

    for (auto& nf : newFields) {
        bool replaced = false;
        for (auto& f : fields) {
            if (f.first == nf.first) { f.second = nf.second; replaced = true; break; }
        }
        if (!replaced) fields.push_back(nf);
    }

    std::string out = "{\n";
    for (size_t i = 0; i < fields.size(); ++i) {
        out += "  \"" + fields[i].first + "\": " + fields[i].second;
        out += (i + 1 < fields.size()) ? ",\n" : "\n";
    }
    out += "}\n";

    overwriteFile(path, out);
}

void PlayerStore::onCompanionCredentialUpdate(const std::wstring& steamId64,
    const std::string& mumbleHash, const std::string& machineHash,
    const std::string& hashSourceName, const std::string& lastKnownIp)
{
    std::string fields = "{";
    bool any = false;
    auto add = [&](const char* key, const std::string& val) {
        if (val.empty()) return;
        if (any) fields += ",";
        fields += "\"" + std::string(key) + "\":\"" + JsonEscape(val) + "\"";
        any = true;
        };
    add("mumbleHash", mumbleHash);
    add("machineHash", machineHash);
    add("hashSource", hashSourceName);
    add("lastKnownIp", lastKnownIp);
    fields += "}";

    if (!any) return; // nothing to write
    enqueue({ WriteKind::CompanionCredential, steamId64, fields });
}

void PlayerStore::onCompanionAuth(const std::wstring& steamId64, const std::string& ip, bool success)
{
    std::string now = UtcNow();
    std::string sev;
    sev += "{\"event\":\"companion_auth\",\"ts\":\"" + now + "\"";
    sev += ",\"steamId64\":\"" + WideToUtf8(steamId64) + "\"";
    sev += ",\"ip\":\"" + JsonEscape(ip) + "\"";
    sev += ",\"success\":" + std::string(success ? "true" : "false") + "}";
    enqueue({ WriteKind::SessionEvent, steamId64, std::move(sev) });
}

void PlayerStore::onPointsChange(const std::wstring& steamId64, int64_t newBalance,
    const std::string& source, int64_t delta, const std::string& reason)
{
    std::string now = UtcNow();
    std::string ledgerLine;
    ledgerLine += "{\"ts\":\"" + now + "\"";
    ledgerLine += ",\"source\":\"" + JsonEscape(source) + "\"";
    ledgerLine += ",\"delta\":" + std::to_string(delta);
    ledgerLine += ",\"balance\":" + std::to_string(newBalance);
    ledgerLine += ",\"reason\":\"" + JsonEscape(reason) + "\"}";
    enqueue({ WriteKind::PointsLedgerEvent, steamId64, std::move(ledgerLine) });

    std::string fields = "{\"points\":" + std::to_string(newBalance) + "}";
    enqueue({ WriteKind::PlayerData, steamId64, std::move(fields) });
}

int64_t PlayerStore::PeekPointsBalance(const std::wstring& steamId64) const
{
    if (useMysql()) return dbPeekNumeric("players", steamId64, "points");
    return PeekNumericField(steamId64, L"player_data.json", "\"points\"");
}

void PlayerStore::onPlaytimeStateChange(const std::wstring& steamId64,
    int64_t playtimeTotalSec, int64_t confirmedPlaytimeSec)
{
    std::string payload = "{\"playtimeTotalSec\":" + std::to_string(playtimeTotalSec) +
        ",\"confirmedPlaytimeSec\":" + std::to_string(confirmedPlaytimeSec) + "}";
    enqueue({ WriteKind::PlaytimeState, steamId64, std::move(payload) });
}

int64_t PlayerStore::PeekPlaytimeSeconds(const std::wstring& steamId64) const
{
    if (useMysql()) return dbPeekNumeric("player_playtime", steamId64, "playtime_total_sec");
    return PeekNumericField(steamId64, L"playtime.json", "\"playtimeTotalSec\"");
}

int64_t PlayerStore::PeekConfirmedPlaytimeSeconds(const std::wstring& steamId64) const
{
    if (useMysql()) return dbPeekNumeric("player_playtime", steamId64, "confirmed_playtime_sec");
    return PeekNumericField(steamId64, L"playtime.json", "\"confirmedPlaytimeSec\"");
}

void PlayerStore::onWatchtimeStateChange(const std::wstring& steamId64, const std::string& jsonPayload)
{
    enqueue({ WriteKind::WatchtimeState, steamId64, jsonPayload });
}

void PlayerStore::onDinoStorageStateChange(const std::wstring& steamId64, int32_t purchasedSlots)
{
    std::string payload = "{\"purchasedSlots\":" + std::to_string(purchasedSlots) + "}";
    enqueue({ WriteKind::DinoStorageState, steamId64, std::move(payload) });
}

int64_t PlayerStore::PeekPurchasedStorageSlots(const std::wstring& steamId64) const
{
    if (useMysql()) return dbPeekNumeric("player_dino_storage", steamId64, "purchased_slots");
    return PeekNumericField(steamId64, L"dino_storage.json", "\"purchasedSlots\"");
}

void PlayerStore::onSkinsStateChange(const std::wstring& steamId64, const std::string& jsonPayload)
{
    enqueue({ WriteKind::SkinsState, steamId64, jsonPayload });
}

std::string PlayerStore::PeekSkinsJson(const std::wstring& steamId64) const
{
    // Raw pass-through, same shape as onWatchtimeStateChange's own peek
    // counterpart (PeekAllCreatorWatchTimes) reads its file directly
    // rather than going through PeekNumericField/PeekStringField, which
    // only extract ONE scalar field, not a whole nested payload.
    if (useMysql()) return dbPeekBlob("player_skins", steamId64);
    std::wstring path = m_playersDir + L"\\" + steamId64 + L"\\skins.json";
    return readFileUtf8(path); // "" if the file doesn't exist yet — a brand-new player has no skins.json
}

std::unordered_map<std::string, std::pair<int64_t, int64_t>>
PlayerStore::PeekAllCreatorWatchTimes(const std::wstring& steamId64) const
{
    std::unordered_map<std::string, std::pair<int64_t, int64_t>> out;

    // Same tolerant scan below either way — only where the payload text
    // comes from changes (real columns vs. watchtime.json).
    std::string content;
    if (useMysql()) content = dbPeekBlob("player_watchtime", steamId64);
    else {
        std::wstring path = m_playersDir + L"\\" + steamId64 + L"\\watchtime.json";
        content = readFileUtf8(path);
    }
    if (content.empty()) return out;

    // Tolerant flat-object scan, same style as PeekNumericField/
    // mergeIntoPlayerData's own parseFlat lambda — this file's fields are
    // ALWAYS composite-keyed numbers ("<creatorId>__rawSec"/
    // "<creatorId>__confirmedSec"), never strings/bools/nesting, so a
    // small purpose-built loop here is simpler and safer than reusing or
    // exposing the more general parser for a shape it doesn't need.
    size_t i = content.find('{');
    if (i == std::string::npos) return out;
    ++i;
    while (i < content.size() && content[i] != '}') {
        while (i < content.size() && (content[i] == ' ' || content[i] == '\n' || content[i] == '\r' ||
               content[i] == '\t' || content[i] == ',')) ++i;
        if (i >= content.size() || content[i] == '}') break;
        if (content[i] != '"') { ++i; continue; }

        size_t keyStart = ++i;
        size_t keyEnd = content.find('"', keyStart);
        if (keyEnd == std::string::npos) break;
        std::string fullKey = content.substr(keyStart, keyEnd - keyStart);
        i = keyEnd + 1;

        while (i < content.size() && (content[i] == ' ' || content[i] == ':')) ++i;
        int64_t value = _strtoi64(content.c_str() + i, nullptr, 10);
        while (i < content.size() && content[i] != ',' && content[i] != '}') ++i;

        static const std::string rawSuffix  = "__rawSec";
        static const std::string confSuffix = "__confirmedSec";
        if (fullKey.size() > rawSuffix.size() &&
            fullKey.compare(fullKey.size() - rawSuffix.size(), rawSuffix.size(), rawSuffix) == 0) {
            out[fullKey.substr(0, fullKey.size() - rawSuffix.size())].first = value;
        } else if (fullKey.size() > confSuffix.size() &&
            fullKey.compare(fullKey.size() - confSuffix.size(), confSuffix.size(), confSuffix) == 0) {
            out[fullKey.substr(0, fullKey.size() - confSuffix.size())].second = value;
        }
    }
    return out;
}

void PlayerStore::onPointsTotalsStateChange(const std::wstring& steamId64, const std::string& jsonPayload)
{
    enqueue({ WriteKind::PointTotalsState, steamId64, jsonPayload });
}

std::unordered_map<std::string, int64_t> PlayerStore::PeekAllPointTotals(const std::wstring& steamId64) const
{
    std::unordered_map<std::string, int64_t> out;

    std::string content;
    if (useMysql()) content = dbPeekBlob("player_point_totals", steamId64);
    else {
        std::wstring path = m_playersDir + L"\\" + steamId64 + L"\\point_totals.json";
        content = readFileUtf8(path);
    }
    if (content.empty()) return out;

    // Same tolerant flat-object scan as PeekAllCreatorWatchTimes above,
    // simpler here since there's no composite-key suffix to split —
    // point_totals.json is a plain {"source": number} map, one entry per
    // source, nothing to reassemble.
    size_t i = content.find('{');
    if (i == std::string::npos) return out;
    ++i;
    while (i < content.size() && content[i] != '}') {
        while (i < content.size() && (content[i] == ' ' || content[i] == '\n' || content[i] == '\r' ||
               content[i] == '\t' || content[i] == ',')) ++i;
        if (i >= content.size() || content[i] == '}') break;
        if (content[i] != '"') { ++i; continue; }

        size_t keyStart = ++i;
        size_t keyEnd = content.find('"', keyStart);
        if (keyEnd == std::string::npos) break;
        std::string key = content.substr(keyStart, keyEnd - keyStart);
        i = keyEnd + 1;

        while (i < content.size() && (content[i] == ' ' || content[i] == ':')) ++i;
        int64_t value = _strtoi64(content.c_str() + i, nullptr, 10);
        while (i < content.size() && content[i] != ',' && content[i] != '}') ++i;

        out[key] = value;
    }
    return out;
}

int64_t PlayerStore::PeekNumericField(const std::wstring& steamId64, const std::wstring& fileName,
    const std::string& quotedKey) const
{
    std::wstring path = m_playersDir + L"\\" + steamId64 + L"\\" + fileName;
    std::string content = readFileUtf8(path);
    if (content.empty()) return 0;

    // Same tolerant flat-object scan mergeIntoPlayerData already uses for
    // this exact pretty-printed file shape — deliberately NOT pulling in
    // mod_companion_json.h's ParseFlatObject here to avoid a companion::*
    // dependency from this otherwise companion-agnostic file for the sake
    // of a couple of numeric fields.
    size_t i = content.find(quotedKey);
    if (i == std::string::npos) return 0;
    i = content.find(':', i);
    if (i == std::string::npos) return 0;
    ++i;
    while (i < content.size() && (content[i] == ' ' || content[i] == '\t')) ++i;
    return _strtoi64(content.c_str() + i, nullptr, 10);
}

std::string PlayerStore::PeekStringField(const std::wstring& steamId64, const std::wstring& fileName,
    const std::string& quotedKey) const
{
    std::wstring path = m_playersDir + L"\\" + steamId64 + L"\\" + fileName;
    std::string content = readFileUtf8(path);
    if (content.empty()) return "";

    size_t i = content.find(quotedKey);
    if (i == std::string::npos) return "";
    i = content.find(':', i);
    if (i == std::string::npos) return "";
    ++i;
    while (i < content.size() && (content[i] == ' ' || content[i] == '\t')) ++i;
    if (i >= content.size() || content[i] != '"') return "";
    ++i;

    std::string out;
    while (i < content.size() && content[i] != '"') {
        if (content[i] == '\\' && i + 1 < content.size()) { out.push_back(content[i + 1]); i += 2; continue; }
        out.push_back(content[i]);
        ++i;
    }
    return out;
}

std::string PlayerStore::PeekDisplayName(const std::wstring& steamId64) const
{
    if (useMysql()) return dbPeekString("players", steamId64, "display_name");
    return PeekStringField(steamId64, L"player_data.json", "\"displayName\"");
}

// Points ledger read-back. onPointsChange has been appending these
// since and nothing has ever read them, so the balance in Account Info
// has never been explainable — a player could see they had 400 points but
// not where they came from.
//
// Deliberately NOT routed through the write queue: that queue exists to
// serialise WRITES off the caller's thread. This is a small read of one
// append-only file, on a request path that is already async.
std::vector<PlayerStore::PointsLedgerEntry> PlayerStore::ReadPointsLedger(
    const std::wstring& steamId64, size_t maxRows) const
{
    if (useMysql()) return dbReadPointsLedger(steamId64, maxRows);

    std::vector<PointsLedgerEntry> out;
    if (steamId64.empty() || maxRows == 0) return out;

    const std::wstring path = m_playersDir + L"\\" + steamId64 + L"\\points_ledger.ndjson";

    std::ifstream in(path, std::ios::binary);
    if (!in) return out;   // no ledger yet is not an error

    // Whole file, then walk backwards. One line per points change for ONE
    // player, so this stays small; the alternative (seeking from the end
    // across a variable-length line format) is more code for no gain at
    // this size.
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines.push_back(std::move(line));
    }

    for (size_t i = lines.size(); i-- > 0 && out.size() < maxRows; ) {
        ETUM::companion::json::FlatObject obj;
        if (!ETUM::companion::json::ParseFlatObject(lines[i], obj)) continue;

        PointsLedgerEntry e;
        e.ts      = ETUM::companion::json::GetString(obj, "ts");
        e.source  = ETUM::companion::json::GetString(obj, "source");
        e.delta   = (int64_t)ETUM::companion::json::GetNumber(obj, "delta", 0.0);
        e.balance = (int64_t)ETUM::companion::json::GetNumber(obj, "balance", 0.0);
        e.reason  = ETUM::companion::json::GetString(obj, "reason");

        // A line with no timestamp is a corrupt or hand-edited row. Skip it
        // rather than surfacing a blank entry — one bad line costs that
        // row, not the whole history.
        if (e.ts.empty()) continue;
        out.push_back(std::move(e));
    }
    return out;
}

std::vector<PlayerStore::KnownPlayer> PlayerStore::ListAllKnownPlayers() const
{
    if (useMysql()) return dbListAllKnownPlayers();

    std::vector<KnownPlayer> out;

    // Same FindFirstFileW/FindNextFileW enumeration pattern
    // AffiliateRegistry::Reload already uses for its own folder scan
    // (mod_companion_affiliates.cpp) — here over SUBDIRECTORIES (each
    // player's own folder, named by their steamId64) rather than files.
    std::wstring pattern = m_playersDir + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;

            KnownPlayer p;
            p.steamId64 = name; // each player's folder IS their steamId64
            p.displayName = PeekDisplayName(p.steamId64);
            p.points = PeekNumericField(p.steamId64, L"player_data.json", "\"points\"");
            out.push_back(std::move(p));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return out;
}

// ── Write thread ──────────────────────────────────────────────────────────────

bool PlayerStore::useMysql() const
{
    if (!ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring)) return false;
    return m_mysql.EnsurePing();
}

bool PlayerStore::dbEnsurePlayerRow(const std::wstring& steamId64)
{
    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("INSERT INTO players (steam_id64) VALUES (?) "
                     "ON DUPLICATE KEY UPDATE steam_id64 = steam_id64"))
    {
        LOG_WARN("PlayerStore: dbEnsurePlayerRow prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(WideToUtf8(steamId64));
    if (!st.Execute())
    {
        LOG_WARN("PlayerStore: dbEnsurePlayerRow execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

bool PlayerStore::dbUpsertPlayers(const std::wstring& steamId64, const std::string& fieldsJson)
{
    ETUM::companion::json::FlatObject obj;
    if (!ETUM::companion::json::ParseFlatObject(fieldsJson, obj)) return false;

    // Fixed field->column map, in a fixed order — the SAME order builds
    // the SQL text below AND drives the bind calls afterward, so the two
    // stay in lockstep without a more elaborate variant/closure system
    // for eight possible fields. steamId64 itself is deliberately not in
    // this list — the row key always comes from the WriteItem's own
    // steamId64, never from a field inside the payload.
    struct FieldSpec { const char* jsonKey; const char* column; bool isBool; bool isTimestamp; };
    static const FieldSpec kFields[] = {
        { "displayName", "display_name",   false, false },
        { "isAdminCred", "is_admin_cred",  true,  false },
        { "lastSeen",    "last_seen",      false, true  },
        { "points",      "points",         false, false },
        { "mumbleHash",  "mumble_hash",    false, false },
        { "machineHash", "machine_hash",   false, false },
        { "hashSource",  "hash_source",    false, false },
        { "lastKnownIp", "last_known_ip",  false, false },
    };
    constexpr int kFieldCount = sizeof(kFields) / sizeof(kFields[0]);

    std::vector<int> present;
    std::string sql = "INSERT INTO players (steam_id64";
    for (int i = 0; i < kFieldCount; ++i)
    {
        if (ETUM::companion::json::Has(obj, kFields[i].jsonKey))
        {
            sql += ", ";
            sql += kFields[i].column;
            present.push_back(i);
        }
    }

    if (present.empty())
    {
        // Nothing recognized in the payload — still make sure the row
        // exists rather than silently doing nothing.
        return dbEnsurePlayerRow(steamId64);
    }

    sql += ") VALUES (?";
    for (size_t k = 0; k < present.size(); ++k) sql += ", ?";
    sql += ") ON DUPLICATE KEY UPDATE ";
    for (size_t k = 0; k < present.size(); ++k)
    {
        if (k) sql += ", ";
        sql += kFields[present[k]].column;
        sql += " = VALUES(";
        sql += kFields[present[k]].column;
        sql += ")";
    }

    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare(sql))
    {
        LOG_WARN("PlayerStore: dbUpsertPlayers prepare failed: %hs", st.LastError().c_str());
        return false;
    }

    st.BindString(WideToUtf8(steamId64));
    for (int idx : present)
    {
        const FieldSpec& f = kFields[idx];
        // Every bind here is a string bind, even for is_admin_cred/points
        // (numeric/bool columns) — MySQL coerces a plain numeric/bool-text
        // string into the target column's real type on INSERT/UPDATE, same
        // as it would for literal SQL text; this keeps one uniform code
        // path instead of a second bind-type branch per field.
        if (f.isBool)
            st.BindString(ETUM::companion::json::GetBool(obj, f.jsonKey) ? "1" : "0");
        else if (f.isTimestamp)
            st.BindString(IsoToMySqlDateTime(ETUM::companion::json::GetString(obj, f.jsonKey)));
        else
            st.BindString(ETUM::companion::json::GetString(obj, f.jsonKey));
    }

    if (!st.Execute())
    {
        LOG_WARN("PlayerStore: dbUpsertPlayers execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

// ── JSON payloads <-> real columns ──────────────────────────────────────
// watchtime / point totals / skins / camera curves used to be
// one JSON column per player. The PlayerStore API (and the file backend) still deals in whole
// JSON payloads, so the split happens right here at the MySQL boundary: dbUpsertBlob() parses a
// payload into columns of the player's ONE row, dbPeekBlob() rebuilds the same JSON from them
// (see schema.sql's header comment).
namespace {

using ETUM::json::JsonValue;

const char* const kSkinColorKeys[10] = {
    "maleDisplayColor", "markingsColor", "bodyColor", "flankColor", "underbellyColor",
    "teethColor", "mouthColor", "clawsColor", "detail1Color", "eyesColor" };
const char* const kCurveNames[8] = {
    "HorizontalCameraYawOffset", "DownwardsCameraYawOffset", "UpwardsCameraYawOffset", "Up45CameraYawOffset",
    "HorizontalCameraYawOffsetZoomed", "DownwardsCameraYawOffsetZoomed", "UpwardsCameraYawOffsetZoomed",
    "Up45CameraYawOffsetZoomed" };
const char kChannels[4] = { 'r', 'g', 'b', 'a' };

std::string SqlStr(const ETUM::mysql::Connection& c, const std::string& s) { return "'" + c.Escape(s) + "'"; }
std::string SqlInt(int64_t v) { return std::to_string(v); }
std::string SqlNum(double v)
{
    char b[48];
    _snprintf_s(b, sizeof(b), _TRUNCATE, "%.17g", v);
    return b;
}

// Cell i of a result row as text ("" for SQL NULL / out of range).
template <class RowT>
std::string CellStr(const RowT& row, size_t i)
{
    return (i < row.size() && row[i].has_value()) ? *row[i] : std::string();
}
template <class RowT>
bool CellNull(const RowT& row, size_t i) { return !(i < row.size() && row[i].has_value()); }

std::string ColorColumn(size_t colorIdx, size_t ch) { return std::string(kSkinColorKeys[colorIdx]) + "_" + kChannels[ch]; }
std::string CurveColumn(size_t curveIdx, size_t i) { return std::string(kCurveNames[curveIdx]) + "_" + std::to_string(i); }

} // anonymous namespace

bool PlayerStore::dbUpsertBlob(const char* tableName, const std::wstring& steamId64, const std::string& jsonPayload)
{
    const std::string tn = tableName ? tableName : "";
    if (!dbEnsurePlayerRow(steamId64)) return false;

    if (tn == "player_watchtime")      return dbWriteWatchtime(steamId64, jsonPayload);
    if (tn == "player_point_totals")   return dbWritePointTotals(steamId64, jsonPayload);
    if (tn == "player_skins")          return dbWriteSkins(steamId64, jsonPayload);
    if (tn == "player_camera_curves")  return dbWriteCameraCurve(steamId64, jsonPayload);

    LOG_WARN("PlayerStore: dbUpsertBlob: no column layout for table '%hs' - nothing written", tn.c_str());
    return false;
}

// watchtime / point totals / skins: ONE ROW PER PLAYER. What used to be keys of the JSON blob are
// columns now. The fixed ones are in schema.sql; the open-ended ones (a creator, a point source,
// an owned preset, a custom skin slot) get their own column the first time they show up
// (ALTER TABLE ADD COLUMN, done by UpsertWideRow below) - there is no fixed list to put in schema.sql.
namespace {

struct WideCell { std::string name, type, sql; };   // column name, SQL type for a new column, SQL literal ("NULL" ok)

std::string ToLowerAscii(std::string s)
{
    for (char& ch : s) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    return s;
}

// A key becomes a column name only if MySQL can hold it: <= 64 characters, no control characters,
// no trailing space, nothing outside the BMP (identifiers are utf8mb3).
bool ValidColumnName(const std::string& n)
{
    if (n.empty() || n.back() == ' ') return false;
    size_t chars = 0;
    for (unsigned char ch : n) {
        if (ch < 0x20 || ch == 0x7F) return false;
        if (ch >= 0xF0) return false;            // 4-byte UTF-8 sequence
        if ((ch & 0xC0) != 0x80) ++chars;        // count lead bytes only
    }
    return chars <= 64;
}

std::string QuoteIdent(const std::string& n)
{
    std::string out = "`";
    for (char ch : n) { if (ch == '`') out += "``"; else out += ch; }
    out += "`";
    return out;
}

// lowercase name -> real name of every column the table currently has.
bool LoadColumns(ETUM::mysql::Connection& c, const std::string& table, std::map<std::string, std::string>& out)
{
    ETUM::mysql::ResultSet rs;
    if (!c.Query("SELECT COLUMN_NAME FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = '" +
                 c.Escape(table) + "'", &rs)) return false;
    for (const auto& row : rs.rows())
        if (!row.empty() && row[0].has_value()) out[ToLowerAscii(*row[0])] = *row[0];
    return true;
}

// Writes the player's single row: adds any column that doesn't exist yet, then upserts every cell, and
// sets every OTHER non-key column to NULL (the payload is the whole truth - a creator/preset/slot that is
// no longer in it must not linger). Cells whose name can't be a column are skipped with a warning.
bool UpsertWideRow(ETUM::mysql::Connection& c, const char* table, const std::string& steamSql, std::vector<WideCell> cells)
{
    std::map<std::string, std::string> cols;
    if (!LoadColumns(c, table, cols)) return false;

    std::vector<WideCell> use;
    std::set<std::string> seen;
    std::string alter;
    for (auto& cell : cells) {
        if (!ValidColumnName(cell.name)) {
            LOG_WARN("PlayerStore: %hs: '%hs' can't be a column name (over 64 characters, or unusual characters) - skipped",
                table, cell.name.c_str());
            continue;
        }
        const std::string lower = ToLowerAscii(cell.name);
        if (lower == "steam_id64" || !seen.insert(lower).second) continue; // column names ignore case: first one wins
        auto it = cols.find(lower);
        if (it != cols.end()) cell.name = it->second;
        else {
            if (!alter.empty()) alter += ", ";
            alter += "ADD COLUMN " + QuoteIdent(cell.name) + " " + cell.type + " NULL";
            cols[lower] = cell.name;
        }
        use.push_back(std::move(cell));
    }
    if (!alter.empty() && !c.Query("ALTER TABLE " + std::string(table) + " " + alter)) return false;

    for (const auto& [lower, real] : cols)
        if (lower != "steam_id64" && !seen.count(lower)) use.push_back({ real, "", "NULL" });

    std::string names = "steam_id64", vals = steamSql, upd;
    for (const auto& cell : use) {
        const std::string q = QuoteIdent(cell.name);
        names += ", " + q;
        vals += "," + cell.sql;
        if (!upd.empty()) upd += ", ";
        upd += q + " = VALUES(" + q + ")";
    }
    std::string sql = "INSERT INTO " + std::string(table) + " (" + names + ") VALUES (" + vals + ")";
    sql += " ON DUPLICATE KEY UPDATE " + (upd.empty() ? std::string("steam_id64 = steam_id64") : upd);
    return c.Query(sql);
}

// The player's row as (column name, value-or-NULL) in column order. false = query failed; empty = no row.
bool SelectWideRow(ETUM::mysql::Connection& c, const char* table, const std::string& steamSql,
                   std::vector<std::pair<std::string, std::optional<std::string>>>& out)
{
    ETUM::mysql::ResultSet rs;
    if (!c.Query("SELECT * FROM " + std::string(table) + " WHERE steam_id64 = " + steamSql, &rs)) return false;
    if (rs.empty()) return true;
    const auto& names = rs.columnNames();
    const auto& row = rs.rows()[0];
    for (size_t i = 0; i < names.size() && i < row.size(); ++i)
        if (names[i] != "steam_id64") out.emplace_back(names[i], row[i]);
    return true;
}

std::string FlatNumberMapJson(const std::vector<std::pair<std::string, std::optional<std::string>>>& row)
{
    std::string out = "{";
    bool first = true;
    for (const auto& [name, val] : row) {
        if (!val.has_value()) continue;
        if (!first) out += ",";
        first = false;
        out += "\"" + JsonEscape(name) + "\":" + *val;
    }
    return out + "}";
}

} // anonymous namespace

// watchtime: flat {"<creatorId>__rawSec":n, "<creatorId>__confirmedSec":n}; each key is a column.
bool PlayerStore::dbWriteWatchtime(const std::wstring& steamId64, const std::string& jsonPayload)
{
    JsonValue root;
    if (!ETUM::json::Parse(jsonPayload, root) || !root.isObject()) {
        LOG_WARN("PlayerStore: dbWriteWatchtime: payload is not a JSON object - nothing written");
        return false;
    }
    std::vector<WideCell> cells;
    for (const auto& [key, v] : root.objVal)
        if (v.type == JsonValue::Type::Number) cells.push_back({ key, "BIGINT", SqlInt((int64_t)v.numVal) });
    return UpsertWideRow(m_mysql, "player_watchtime", SqlStr(m_mysql, WideToUtf8(steamId64)), std::move(cells));
}

std::string PlayerStore::dbPeekWatchtimeJson(const std::wstring& steamId64) const
{
    std::vector<std::pair<std::string, std::optional<std::string>>> row;
    if (!SelectWideRow(m_mysql, "player_watchtime", SqlStr(m_mysql, WideToUtf8(steamId64)), row) || row.empty()) return {};
    return FlatNumberMapJson(row);
}

// point totals: flat {"<source>": n}; each source is a column ("playtime", "watchtime:<creatorId>", "shop:...", ...).
bool PlayerStore::dbWritePointTotals(const std::wstring& steamId64, const std::string& jsonPayload)
{
    JsonValue root;
    if (!ETUM::json::Parse(jsonPayload, root) || !root.isObject()) {
        LOG_WARN("PlayerStore: dbWritePointTotals: payload is not a JSON object - nothing written");
        return false;
    }
    std::vector<WideCell> cells;
    for (const auto& [key, v] : root.objVal)
        if (v.type == JsonValue::Type::Number) cells.push_back({ key, "BIGINT", SqlInt((int64_t)v.numVal) });
    return UpsertWideRow(m_mysql, "player_point_totals", SqlStr(m_mysql, WideToUtf8(steamId64)), std::move(cells));
}

std::string PlayerStore::dbPeekPointTotalsJson(const std::wstring& steamId64) const
{
    std::vector<std::pair<std::string, std::optional<std::string>>> row;
    if (!SelectWideRow(m_mysql, "player_point_totals", SqlStr(m_mysql, WideToUtf8(steamId64)), row) || row.empty()) return {};
    return FlatNumberMapJson(row);
}

// skins: settings are fixed columns; an owned preset is column "owned:<fileName>" (value = its position in the
// purchase order); custom slot N is columns slotN_saved, slotN_share_code and slotN_<color>_<r|g|b|a>.
bool PlayerStore::dbWriteSkins(const std::wstring& steamId64, const std::string& jsonPayload)
{
    JsonValue root;
    if (!ETUM::json::Parse(jsonPayload, root) || !root.isObject()) {
        LOG_WARN("PlayerStore: dbWriteSkins: payload is not a JSON object - nothing written");
        return false;
    }
    std::vector<WideCell> cells;
    cells.push_back({ "custom_skins_unlocked", "TINYINT(1)", root.bl("customSkinsUnlocked", false) ? "1" : "0" });
    cells.push_back({ "purchased_extra_slots", "INT", SqlInt((int64_t)root.num("purchasedExtraSlots", 0)) });
    cells.push_back({ "reapply_on_login", "TINYINT(1)", root.bl("reapplyOnLogin", false) ? "1" : "0" });
    cells.push_back({ "reapply_on_respawn", "TINYINT(1)", root.bl("reapplyOnRespawn", false) ? "1" : "0" });
    // On an existing table these two are added automatically on first write (UpsertWideRow).
    cells.push_back({ "animated_skins_unlocked", "TINYINT(1)", root.bl("animatedSkinsUnlocked", false) ? "1" : "0" });
    cells.push_back({ "animation_enabled", "TINYINT(1)", root.bl("animationEnabled", true) ? "1" : "0" });

    std::string activeType = "NULL", activePreset = "NULL", activeSlot = "NULL";
    if (const JsonValue* active = root.obj("activeSkin")) {
        const std::string type = active->str("type", "");
        activeType = SqlStr(m_mysql, type);
        if (type == "preset") activePreset = SqlStr(m_mysql, active->str("presetId", ""));
        else if (active->find("slotIndex")) activeSlot = SqlInt((int64_t)active->num("slotIndex", -1));
    }
    cells.push_back({ "active_type", "VARCHAR(16)", activeType });
    cells.push_back({ "active_preset_id", "VARCHAR(255)", activePreset });
    cells.push_back({ "active_slot_index", "INT", activeSlot });

    if (const JsonValue* arr = root.arr("ownedPresets"))
        for (size_t i = 0; i < arr->arrVal.size(); ++i)
            cells.push_back({ "owned:" + arr->arrVal[i].asString(), "INT", std::to_string(i) });

    if (const JsonValue* slots = root.arr("customSlots")) {
        for (size_t i = 0; i < slots->arrVal.size(); ++i) {
            const JsonValue& e = slots->arrVal[i];
            const bool saved = e.bl("saved", false);
            const std::string p = "slot" + std::to_string(i) + "_";
            cells.push_back({ p + "saved", "TINYINT(1)", saved ? "1" : "0" });
            // a share code is 69 chars (10 x 6 hex + 9 dashes), so the column is VARCHAR(255), not 64
            cells.push_back({ p + "share_code", "VARCHAR(255)", saved ? SqlStr(m_mysql, e.str("shareCode", "")) : std::string("NULL") });
            const JsonValue* colors = saved ? e.obj("colors") : nullptr;
            for (size_t c = 0; c < 10; ++c) {
                const JsonValue* col = colors ? colors->obj(kSkinColorKeys[c]) : nullptr;
                for (size_t ch = 0; ch < 4; ++ch) {
                    std::string sql = "NULL";
                    if (saved) {
                        const double def = (kChannels[ch] == 'a') ? 1.0 : 0.0;
                        sql = SqlNum(col ? col->num(std::string(1, kChannels[ch]), def) : def);
                    }
                    cells.push_back({ p + ColorColumn(c, ch), "DOUBLE", sql });
                }
            }
            // A player-made animation on this slot: the same anim_<field>_... columns a preset
            // row has, prefixed with the slot - slotN_anim_<field>_type, _duration_ms, _phase_ms, _c<i>_<r|g|b|a>.
            // (Added on demand like every other slot column; removed - set NULL - when the animation is.)
            if (saved) {
                if (const JsonValue* an = e.obj("animation")) {
                    ETUM::companion::SkinAnimation sa;
                    std::string animErr;
                    if (ETUM::companion::ParseSkinAnimationNode(*an, ETUM::companion::kAdminMaxColors, sa, animErr))
                        for (const auto& cell : ETUM::companion::BuildSkinAnimationColumns(sa))
                            cells.push_back({ p + cell.name, cell.type, cell.sql });
                }
            }
        }
    }
    return UpsertWideRow(m_mysql, "player_skins", SqlStr(m_mysql, WideToUtf8(steamId64)), std::move(cells));
}

std::string PlayerStore::dbPeekSkinsJson(const std::wstring& steamId64) const
{
    std::vector<std::pair<std::string, std::optional<std::string>>> row;
    if (!SelectWideRow(m_mysql, "player_skins", SqlStr(m_mysql, WideToUtf8(steamId64)), row) || row.empty()) return {};

    std::map<std::string, std::optional<std::string>> by;                  // exact name -> value
    std::vector<std::pair<int64_t, std::string>> owned;                    // (purchase position, file name)
    std::map<size_t, bool> slotSaved;                                      // slot index -> saved (slot exists if present)
    std::map<size_t, ETUM::companion::SkinAnimation> slotAnim;             // slot index -> its animation, rebuilt from slotN_anim_* columns
    for (const auto& [name, val] : row) {
        by[name] = val;
        if (!val.has_value()) continue;
        if (name.compare(0, 6, "owned:") == 0) owned.emplace_back(std::strtoll(val->c_str(), nullptr, 10), name.substr(6));
        else if (name.compare(0, 4, "slot") == 0) {
            const size_t us = name.find('_');
            if (us != std::string::npos && name.compare(us, std::string::npos, "_saved") == 0 && us > 4)
                slotSaved[(size_t)std::strtoull(name.substr(4, us - 4).c_str(), nullptr, 10)] = (*val == "1");
            else if (us != std::string::npos && us > 4 && name.compare(us, 6, "_anim_") == 0)
                ETUM::companion::ApplySkinAnimationColumn(slotAnim[(size_t)std::strtoull(name.substr(4, us - 4).c_str(), nullptr, 10)],
                                                          name.substr(us + 1), *val);
        }
    }
    std::sort(owned.begin(), owned.end());

    auto get = [&](const std::string& n) -> std::string { auto it = by.find(n); return (it != by.end() && it->second) ? *it->second : std::string(); };
    auto has = [&](const std::string& n) { auto it = by.find(n); return it != by.end() && it->second.has_value(); };

    std::string out = "{\"ownedPresets\":[";
    for (size_t i = 0; i < owned.size(); ++i) {
        if (i) out += ",";
        out += "\"" + JsonEscape(owned[i].second) + "\"";
    }
    out += "],\"customSkinsUnlocked\":" + std::string(get("custom_skins_unlocked") == "1" ? "true" : "false");
    out += ",\"purchasedExtraSlots\":" + (get("purchased_extra_slots").empty() ? std::string("0") : get("purchased_extra_slots"));
    out += ",\"reapplyOnLogin\":" + std::string(get("reapply_on_login") == "1" ? "true" : "false");
    out += ",\"reapplyOnRespawn\":" + std::string(get("reapply_on_respawn") == "1" ? "true" : "false");
    out += ",\"animatedSkinsUnlocked\":" + std::string(get("animated_skins_unlocked") == "1" ? "true" : "false");
    out += ",\"animationEnabled\":" + std::string(has("animation_enabled") && get("animation_enabled") != "1" ? "false" : "true");
    if (has("active_type")) {
        const std::string type = get("active_type");
        out += ",\"activeSkin\":{\"type\":\"" + JsonEscape(type) + "\"";
        if (type == "preset") out += ",\"presetId\":\"" + JsonEscape(get("active_preset_id")) + "\"";
        else                  out += ",\"slotIndex\":" + (has("active_slot_index") ? get("active_slot_index") : std::string("-1"));
        out += "}";
    }
    out += ",\"customSlots\":[";
    bool firstSlot = true;
    for (const auto& [idx, saved] : slotSaved) {
        if (!firstSlot) out += ",";
        firstSlot = false;
        out += std::string("{\"saved\":") + (saved ? "true" : "false");
        if (saved) {
            const std::string p = "slot" + std::to_string(idx) + "_";
            out += ",\"colors\":{";
            for (size_t c = 0; c < 10; ++c) {
                if (c) out += ",";
                out += "\"" + std::string(kSkinColorKeys[c]) + "\":{";
                for (size_t ch = 0; ch < 4; ++ch) {
                    if (ch) out += ",";
                    const std::string v = get(p + ColorColumn(c, ch));
                    out += "\"" + std::string(1, kChannels[ch]) + "\":" + std::to_string(v.empty() ? 0.0 : std::strtod(v.c_str(), nullptr));
                }
                out += "}";
            }
            out += "},\"shareCode\":\"" + JsonEscape(get(p + "share_code")) + "\"";
            auto an = slotAnim.find(idx);
            if (an != slotAnim.end()) {
                ETUM::companion::FinishSkinAnimationColumns(an->second);
                if (!an->second.Empty()) out += ",\"animation\":" + ETUM::companion::BuildSkinAnimationJson(an->second);
            }
        }
        out += "}";
    }
    out += "]}";
    return out;
}

// camera curves: {"dino_class","age","sampled_utc","curves":{<8 names>:[5 floats]}} -> ONE row, 40 curve columns.
bool PlayerStore::dbWriteCameraCurve(const std::wstring& steamId64, const std::string& jsonPayload)
{
    JsonValue root;
    if (!ETUM::json::Parse(jsonPayload, root) || !root.isObject()) {
        LOG_WARN("PlayerStore: dbWriteCameraCurve: payload is not a JSON object - nothing written");
        return false;
    }
    const JsonValue* curves = root.obj("curves");

    std::string cols = "steam_id64, dino_class, age, sampled_utc";
    std::string vals = SqlStr(m_mysql, WideToUtf8(steamId64)) + "," + SqlStr(m_mysql, root.str("dino_class", "")) + "," +
                       SqlNum(root.num("age", 0.0)) + "," + SqlStr(m_mysql, root.str("sampled_utc", ""));
    std::string upd = "dino_class = VALUES(dino_class), age = VALUES(age), sampled_utc = VALUES(sampled_utc)";
    for (size_t c = 0; c < 8; ++c) {
        const JsonValue* arr = curves ? curves->arr(kCurveNames[c]) : nullptr;
        for (size_t i = 0; i < 5; ++i) {
            const std::string n = CurveColumn(c, i);
            cols += ", " + n;
            upd += ", " + n + " = VALUES(" + n + ")";
            if (arr && i < arr->arrVal.size() && arr->arrVal[i].type == JsonValue::Type::Number)
                vals += "," + SqlNum(arr->arrVal[i].numVal);
            else
                vals += ",NULL";
        }
    }
    return m_mysql.Query("INSERT INTO player_camera_curves (" + cols + ") VALUES (" + vals + ") ON DUPLICATE KEY UPDATE " + upd);
}

std::string PlayerStore::dbPeekCameraCurveJson(const std::wstring& steamId64) const
{
    std::string sql = "SELECT dino_class, age, sampled_utc";
    for (size_t c = 0; c < 8; ++c) for (size_t i = 0; i < 5; ++i) sql += ", " + CurveColumn(c, i);
    sql += " FROM player_camera_curves WHERE steam_id64 = " + SqlStr(m_mysql, WideToUtf8(steamId64));
    ETUM::mysql::ResultSet rs;
    if (!m_mysql.Query(sql, &rs) || rs.empty()) return {};
    const auto& r = rs.rows()[0];

    std::string out = "{\n";
    out += "  \"dino_class\": \"" + JsonEscape(CellStr(r, 0)) + "\",\n";
    out += "  \"age\": " + std::to_string(CellNull(r, 1) ? 0.0 : std::strtod(CellStr(r, 1).c_str(), nullptr)) + ",\n";
    out += "  \"sampled_utc\": \"" + JsonEscape(CellStr(r, 2)) + "\",\n";
    out += "  \"curves\": {\n";
    bool wroteAny = false;
    for (size_t c = 0; c < 8; ++c) {
        bool all = true;
        for (size_t i = 0; i < 5; ++i) if (CellNull(r, 3 + c * 5 + i)) all = false;
        if (!all) continue;
        if (wroteAny) out += ",\n";
        out += "    \"" + std::string(kCurveNames[c]) + "\": [";
        for (size_t i = 0; i < 5; ++i) {
            char b[48];
            _snprintf_s(b, sizeof(b), _TRUNCATE, "%.4f", std::strtod(CellStr(r, 3 + c * 5 + i).c_str(), nullptr));
            if (i) out += ",";
            out += b;
        }
        out += "]";
        wroteAny = true;
    }
    out += "\n  }\n}\n";
    return out;
}

bool PlayerStore::dbUpsertPlaytime(const std::wstring& steamId64, int64_t totalSec, int64_t confirmedSec)
{
    if (!dbEnsurePlayerRow(steamId64)) return false;

    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("INSERT INTO player_playtime (steam_id64, playtime_total_sec, confirmed_playtime_sec) "
                     "VALUES (?, ?, ?) ON DUPLICATE KEY UPDATE "
                     "playtime_total_sec = VALUES(playtime_total_sec), "
                     "confirmed_playtime_sec = VALUES(confirmed_playtime_sec)"))
    {
        LOG_WARN("PlayerStore: dbUpsertPlaytime prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(WideToUtf8(steamId64));
    st.BindInt64(totalSec);
    st.BindInt64(confirmedSec);
    if (!st.Execute())
    {
        LOG_WARN("PlayerStore: dbUpsertPlaytime execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

bool PlayerStore::dbUpsertDinoStorage(const std::wstring& steamId64, int32_t purchasedSlots)
{
    if (!dbEnsurePlayerRow(steamId64)) return false;

    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("INSERT INTO player_dino_storage (steam_id64, purchased_slots) VALUES (?, ?) "
                     "ON DUPLICATE KEY UPDATE purchased_slots = VALUES(purchased_slots)"))
    {
        LOG_WARN("PlayerStore: dbUpsertDinoStorage prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(WideToUtf8(steamId64));
    st.BindInt64(purchasedSlots);
    if (!st.Execute())
    {
        LOG_WARN("PlayerStore: dbUpsertDinoStorage execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

bool PlayerStore::dbInsertSession(const std::wstring& steamId64, const std::string& eventJson)
{
    ETUM::companion::json::FlatObject obj;
    if (!ETUM::companion::json::ParseFlatObject(eventJson, obj)) return false;
    namespace cj = ETUM::companion::json;

    std::string eventType = cj::GetString(obj, "event");
    std::string ts        = IsoToMySqlDateTime(cj::GetString(obj, "ts"));
    if (eventType.empty() || ts.empty()) return false;

    if (!dbEnsurePlayerRow(steamId64)) return false;

    // each event field is its own nullable column; which ones an
    // event fills depends on its type (see schema.sql's player_sessions comment).
    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("INSERT INTO player_sessions (steam_id64, event_type, event_ts, display_name, is_admin, "
                    "safe_logged, cert_hash, linked_without_ip, ip, success) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"))
    {
        LOG_WARN("PlayerStore: dbInsertSession prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    auto bindStr  = [&](const char* key) { if (cj::Has(obj, key)) st.BindString(cj::GetString(obj, key)); else st.BindNull(); };
    auto bindBool = [&](const char* key) { if (cj::Has(obj, key)) st.BindInt64(cj::GetBool(obj, key, false) ? 1 : 0); else st.BindNull(); };
    st.BindString(WideToUtf8(steamId64));
    st.BindString(eventType);
    st.BindString(ts);
    bindStr("displayName");
    bindBool("isAdmin");
    bindBool("safeLogged");
    bindStr("certHash");
    bindBool("linkedWithoutIp");
    bindStr("ip");
    bindBool("success");
    if (!st.Execute())
    {
        LOG_WARN("PlayerStore: dbInsertSession execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

bool PlayerStore::dbInsertPointsLedger(const std::wstring& steamId64, const std::string& ts,
    const std::string& source, int64_t delta, int64_t balance, const std::string& reason)
{
    std::string mysqlTs = IsoToMySqlDateTime(ts);
    if (mysqlTs.empty()) return false;

    if (!dbEnsurePlayerRow(steamId64)) return false;

    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("INSERT INTO player_points_ledger "
                     "(steam_id64, event_ts, source, delta, balance, reason) "
                     "VALUES (?, ?, ?, ?, ?, ?)"))
    {
        LOG_WARN("PlayerStore: dbInsertPointsLedger prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(WideToUtf8(steamId64));
    st.BindString(mysqlTs);
    st.BindString(source);
    st.BindInt64(delta);
    st.BindInt64(balance);
    if (reason.empty()) st.BindNull(); else st.BindString(reason);
    if (!st.Execute())
    {
        LOG_WARN("PlayerStore: dbInsertPointsLedger execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

bool PlayerStore::dbInsertChatLog(const std::wstring& steamId64, const std::string& ts,
    const std::string& senderNameUtf8, const std::string& chatMode, bool isAdmin,
    const std::string& messageTextUtf8)
{
    std::string mysqlTs = IsoToMySqlDateTime(ts);
    if (mysqlTs.empty()) return false;

    if (!dbEnsurePlayerRow(steamId64)) return false;

    ETUM::mysql::PreparedStatement st(m_mysql);
    if (!st.Prepare("INSERT INTO player_chat_log "
                     "(steam_id64, sender_name, event_ts, chat_mode, is_admin, message_text) "
                     "VALUES (?, ?, ?, ?, ?, ?)"))
    {
        LOG_WARN("PlayerStore: dbInsertChatLog prepare failed: %hs", st.LastError().c_str());
        return false;
    }
    st.BindString(WideToUtf8(steamId64));
    st.BindString(senderNameUtf8);
    st.BindString(mysqlTs);
    st.BindString(chatMode);
    st.BindString(isAdmin ? "1" : "0");
    st.BindString(messageTextUtf8);
    if (!st.Execute())
    {
        LOG_WARN("PlayerStore: dbInsertChatLog execute failed: %hs", st.LastError().c_str());
        return false;
    }
    return true;
}

// ── MySQL read helpers ───────────────────────────────────────────────────

int64_t PlayerStore::dbPeekNumeric(const char* tableName, const std::wstring& steamId64, const char* column) const
{
    std::string sql = "SELECT ";
    sql += column;
    sql += " FROM ";
    sql += tableName;
    sql += " WHERE steam_id64 = '";
    sql += m_mysql.Escape(WideToUtf8(steamId64));
    sql += "'";

    ETUM::mysql::ResultSet rs;
    if (!m_mysql.Query(sql, &rs)) return 0;
    auto v = rs.firstRow(column);
    if (!v.has_value()) return 0;
    return _strtoi64(v->c_str(), nullptr, 10);
}

std::string PlayerStore::dbPeekString(const char* tableName, const std::wstring& steamId64, const char* column) const
{
    std::string sql = "SELECT ";
    sql += column;
    sql += " FROM ";
    sql += tableName;
    sql += " WHERE steam_id64 = '";
    sql += m_mysql.Escape(WideToUtf8(steamId64));
    sql += "'";

    ETUM::mysql::ResultSet rs;
    if (!m_mysql.Query(sql, &rs)) return {};
    auto v = rs.firstRow(column);
    return v.value_or(std::string{});
}

std::string PlayerStore::dbPeekBlob(const char* tableName, const std::wstring& steamId64) const
{
    const std::string tn = tableName ? tableName : "";
    if (tn == "player_watchtime")      return dbPeekWatchtimeJson(steamId64);
    if (tn == "player_point_totals")   return dbPeekPointTotalsJson(steamId64);
    if (tn == "player_skins")          return dbPeekSkinsJson(steamId64);
    if (tn == "player_camera_curves")  return dbPeekCameraCurveJson(steamId64);
    LOG_WARN("PlayerStore: dbPeekBlob: no column layout for table '%hs'", tn.c_str());
    return {};
}

std::vector<PlayerStore::PointsLedgerEntry> PlayerStore::dbReadPointsLedger(
    const std::wstring& steamId64, size_t maxRows) const
{
    std::vector<PointsLedgerEntry> out;
    if (steamId64.empty() || maxRows == 0) return out;

    std::string sql = "SELECT event_ts, source, delta, balance, reason FROM player_points_ledger "
                       "WHERE steam_id64 = '";
    sql += m_mysql.Escape(WideToUtf8(steamId64));
    sql += "' ORDER BY event_ts DESC, id DESC LIMIT " + std::to_string(maxRows);

    ETUM::mysql::ResultSet rs;
    if (!m_mysql.Query(sql, &rs)) return out;

    for (const auto& row : rs.rows())
    {
        // Column order matches the SELECT list above exactly.
        PointsLedgerEntry e;
        e.ts      = (row.size() > 0 && row[0]) ? *row[0] : "";
        e.source  = (row.size() > 1 && row[1]) ? *row[1] : "";
        e.delta   = (row.size() > 2 && row[2]) ? _strtoi64(row[2]->c_str(), nullptr, 10) : 0;
        e.balance = (row.size() > 3 && row[3]) ? _strtoi64(row[3]->c_str(), nullptr, 10) : 0;
        e.reason  = (row.size() > 4 && row[4]) ? *row[4] : "";
        if (e.ts.empty()) continue;
        out.push_back(std::move(e));
    }
    return out;
}

std::vector<PlayerStore::KnownPlayer> PlayerStore::dbListAllKnownPlayers() const
{
    std::vector<KnownPlayer> out;

    ETUM::mysql::ResultSet rs;
    if (!m_mysql.Query("SELECT steam_id64, display_name, points FROM players", &rs)) return out;

    for (const auto& row : rs.rows())
    {
        KnownPlayer p;
        if (row.size() > 0 && row[0])
        {
            // steam_id64 is always plain ASCII digits, so a straight byte
            // widen is exact — same assumption every other steamId64
            // round-trip in this class already makes via WideToUtf8's
            // inverse direction.
            const std::string& s = *row[0];
            p.steamId64.assign(s.begin(), s.end());
        }
        p.displayName = (row.size() > 1 && row[1]) ? *row[1] : "";
        p.points      = (row.size() > 2 && row[2]) ? _strtoi64(row[2]->c_str(), nullptr, 10) : 0;
        out.push_back(std::move(p));
    }
    return out;
}

void PlayerStore::processItem(const WriteItem& item)
{
    if (useMysql())
    {
        bool ok = true;
        switch (item.kind)
        {
        case WriteKind::PlayerData:
        case WriteKind::CompanionCredential:
            ok = dbUpsertPlayers(item.steamId64, item.payload);
            break;

        case WriteKind::SessionEvent:
        case WriteKind::MumbleLink:
            ok = dbInsertSession(item.steamId64, item.payload);
            break;

        case WriteKind::ChatLine:
        {
            ETUM::companion::json::FlatObject obj;
            ok = ETUM::companion::json::ParseFlatObject(item.payload, obj) &&
                dbInsertChatLog(item.steamId64,
                    ETUM::companion::json::GetString(obj, "ts"),
                    ETUM::companion::json::GetString(obj, "senderName"),
                    ETUM::companion::json::GetString(obj, "chatMode"),
                    ETUM::companion::json::GetBool(obj, "isAdmin"),
                    ETUM::companion::json::GetString(obj, "messageText"));
            break;
        }

        case WriteKind::CameraCurveState:
            ok = dbUpsertBlob("player_camera_curves", item.steamId64, item.payload);
            break;

        case WriteKind::PointsLedgerEvent:
        {
            ETUM::companion::json::FlatObject obj;
            ok = ETUM::companion::json::ParseFlatObject(item.payload, obj) &&
                dbInsertPointsLedger(item.steamId64,
                    ETUM::companion::json::GetString(obj, "ts"),
                    ETUM::companion::json::GetString(obj, "source"),
                    (int64_t)ETUM::companion::json::GetNumber(obj, "delta", 0.0),
                    (int64_t)ETUM::companion::json::GetNumber(obj, "balance", 0.0),
                    ETUM::companion::json::GetString(obj, "reason"));
            break;
        }

        case WriteKind::PlaytimeState:
        {
            ETUM::companion::json::FlatObject obj;
            ok = ETUM::companion::json::ParseFlatObject(item.payload, obj) &&
                dbUpsertPlaytime(item.steamId64,
                    (int64_t)ETUM::companion::json::GetNumber(obj, "playtimeTotalSec", 0.0),
                    (int64_t)ETUM::companion::json::GetNumber(obj, "confirmedPlaytimeSec", 0.0));
            break;
        }

        case WriteKind::WatchtimeState:
            ok = dbUpsertBlob("player_watchtime", item.steamId64, item.payload);
            break;

        case WriteKind::PointTotalsState:
            ok = dbUpsertBlob("player_point_totals", item.steamId64, item.payload);
            break;

        case WriteKind::DinoStorageState:
        {
            ETUM::companion::json::FlatObject obj;
            ok = ETUM::companion::json::ParseFlatObject(item.payload, obj) &&
                dbUpsertDinoStorage(item.steamId64,
                    (int32_t)ETUM::companion::json::GetNumber(obj, "purchasedSlots", 0.0));
            break;
        }

        case WriteKind::SkinsState:
            ok = dbUpsertBlob("player_skins", item.steamId64, item.payload);
            break;

        }

        if (!ok)
        {
            LOG_WARN("PlayerStore: MySQL write failed for WriteKind=%d — see the "
                "prior log line for the DB error. No file fallback (see "
                "mod_player_store.h): this write is lost.", (int)item.kind);
        }
        return; // MySQL mode never also writes the file — replace, not mirror.
    }

    // ── File path (unchanged behavior when MySQL isn't on/up) ───────────
    ensurePlayerDir(item.steamId64);
    std::wstring dir = m_playersDir + L"\\" + item.steamId64;

    switch (item.kind)
    {
    case WriteKind::PlayerData:
    case WriteKind::CompanionCredential:
        mergeIntoPlayerData(dir, item.payload);
        break;

    case WriteKind::SessionEvent:
    case WriteKind::MumbleLink:
        appendLine(dir + L"\\sessions.ndjson", item.payload);
        break;

    case WriteKind::ChatLine:
    {
        // item.payload is the small structured JSON onChat() now builds
        // (see onChat()'s own comment) — format it into the exact same
        // "[ts] [mode] [ADMIN] name: text" display line the file always
        // had, just at write time instead of call-site time.
        ETUM::companion::json::FlatObject obj;
        if (ETUM::companion::json::ParseFlatObject(item.payload, obj))
        {
            std::string line;
            line += "[" + ETUM::companion::json::GetString(obj, "ts") + "] [" +
                     ETUM::companion::json::GetString(obj, "chatMode") + "]";
            if (ETUM::companion::json::GetBool(obj, "isAdmin")) line += " [ADMIN]";
            line += " " + ETUM::companion::json::GetString(obj, "senderName") + ": " +
                     ETUM::companion::json::GetString(obj, "messageText");
            appendLine(dir + L"\\chat_log.txt", line);
        }
        break;
    }

    case WriteKind::CameraCurveState:
        overwriteFile(dir + L"\\camera_curves.json", item.payload);
        break;

    case WriteKind::PointsLedgerEvent:
        appendLine(dir + L"\\points_ledger.ndjson", item.payload);
        break;

    case WriteKind::PlaytimeState:
        overwriteFile(dir + L"\\playtime.json", item.payload);
        break;

    case WriteKind::WatchtimeState:
        overwriteFile(dir + L"\\watchtime.json", item.payload);
        break;

    case WriteKind::PointTotalsState:
        overwriteFile(dir + L"\\point_totals.json", item.payload);
        break;

    case WriteKind::DinoStorageState:
        overwriteFile(dir + L"\\dino_storage.json", item.payload);
        break;

    case WriteKind::SkinsState:
        overwriteFile(dir + L"\\skins.json", item.payload);
        break;
    }
}


void PlayerStore::writeThread()
{
    LOG_DIAG("PlayerStore write thread started");

    while (m_running.load(std::memory_order_relaxed))
    {
        std::deque<WriteItem> batch;
        {
            std::lock_guard<std::mutex> lk(m_queueMtx);
            batch.swap(m_queue);
        }

        for (auto& item : batch)
        {
            processItem(item);
        }

        if (batch.empty())
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // Flush remaining queue on shutdown
    std::deque<WriteItem> tail;
    {
        std::lock_guard<std::mutex> lk(m_queueMtx);
        tail.swap(m_queue);
    }
    for (auto& item : tail)
        processItem(item);

    LOG_DIAG("PlayerStore write thread exited");
}

// ── Start / Stop ──────────────────────────────────────────────────────────────

void PlayerStore::start(const std::wstring& playersDir)
{
    m_playersDir = playersDir;

    CreateDirectoryW(playersDir.c_str(), nullptr);

    // Connect here if the feature is on at startup. useMysql()
    // (checked on every subsequent write/read) calls EnsurePing() each
    // time, which will keep retrying a reconnect on its own if this
    // initial attempt fails or the connection later drops — so a failure
    // right here is logged but not fatal to starting the mod.
    if (ETUM::features::g_features.IsEnabled(ETUM::features::FeatureId::MySQLMirroring))
    {
        ETUM::mysql::MySqlConfig cfg;
        cfg.host     = g_cfg.mysqlHost;
        cfg.port     = g_cfg.mysqlPort;
        cfg.user     = g_cfg.mysqlUser;
        cfg.password = g_cfg.mysqlPassword;
        cfg.database = g_cfg.mysqlDatabase;
        if (!m_mysql.Connect(cfg))
        {
            LOG_WARN("PlayerStore: mysql_mirroring is on but the initial MySQL "
                "connect failed — will keep retrying on each write/read until "
                "it comes up. No data is written anywhere while it's down (see "
                "mod_player_store.h — this is a replace, not a mirror, "
                "so there is no file fallback).");
        }
    }

    if (m_running.exchange(true)) return;
    m_thread = std::thread(&PlayerStore::writeThread, this);
}

void PlayerStore::stop()
{
    m_running.store(false, std::memory_order_release);
    if (m_thread.joinable()) m_thread.join();
    m_mysql.Close();
}

} // namespace ETUM
