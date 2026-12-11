// mod_ini_reader.cpp — IsleETUM INI reader/writer implementation
//
// Implements ETUM::ini::IniReader declared in mod_ini_reader.h.
// Used by mod_config.cpp to load config.ini + offsets.ini.
//         Not thread-safe by itself — load once at startup. Reload must be
//         externally serialized (caller's responsibility, as documented in header).
//
// Atomic write: writes "<path>.tmp", then MoveFileExW MOVEFILE_REPLACE_EXISTING.
// No STL <regex>. No external dependencies.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include "mod_ini_reader.h"

namespace ETUM::ini {

// ── Free helper implementations ────────────────────────────────────────────────

std::string trim(const std::string& s)
{
    auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

// Case-folded compare for section/key names.
static bool iequal(const std::string& a, const char* b)
{
    size_t len = strlen(b);
    if (a.size() != len) return false;
    for (size_t i = 0; i < len; ++i) {
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i]))
            return false;
    }
    return true;
}

bool parseBool(const std::string& s, bool def)
{
    std::string lo;
    lo.reserve(s.size());
    for (char c : s) lo.push_back((char)std::tolower((unsigned char)c));
    lo = trim(lo);
    if (lo == "true"  || lo == "yes" || lo == "1" || lo == "on")  return true;
    if (lo == "false" || lo == "no"  || lo == "0" || lo == "off") return false;
    return def;
}

// ── Private helpers ─────────────────────────────────────────────────────────────

IniReader::Section* IniReader::findSection(const char* name)
{
    for (auto& sec : m_sections)
        if (iequal(sec.name, name)) return &sec;
    return nullptr;
}

const IniReader::Section* IniReader::findSection(const char* name) const
{
    for (const auto& sec : m_sections)
        if (iequal(sec.name, name)) return &sec;
    return nullptr;
}

IniReader::Entry* IniReader::findEntry(Section* sec, const char* key)
{
    if (!sec) return nullptr;
    for (auto& e : sec->entries)
        if (iequal(e.key, key)) return &e;
    return nullptr;
}

const IniReader::Entry* IniReader::findEntry(const Section* sec, const char* key) const
{
    if (!sec) return nullptr;
    for (const auto& e : sec->entries)
        if (iequal(e.key, key)) return &e;
    return nullptr;
}

// ── Load / Reload ───────────────────────────────────────────────────────────────

bool IniReader::load(const std::wstring& path)
{
    m_path    = path;
    m_loaded  = false;
    m_sections.clear();

    // Open via CreateFileW so we can handle wide paths correctly on Windows.
    HANDLE hFile = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsize{};
    if (!GetFileSizeEx(hFile, &fsize) || fsize.QuadPart > 4 * 1024 * 1024) {
        // Refuse to load files > 4 MB — guard against corrupted files.
        CloseHandle(hFile);
        return false;
    }

    std::string buf;
    buf.resize((size_t)fsize.QuadPart);
    DWORD read = 0;
    bool ok = ReadFile(hFile, buf.data(), (DWORD)fsize.QuadPart, &read, nullptr) != FALSE;
    CloseHandle(hFile);
    if (!ok) return false;

    buf.resize(read);  // actual bytes read

    // Parse line by line.
    std::istringstream ss(buf);
    std::string line;
    Section*    cur = nullptr;

    while (std::getline(ss, line)) {
        // Strip BOM from first line.
        if (!line.empty() && (unsigned char)line[0] == 0xEF &&
            line.size() >= 3 &&
            (unsigned char)line[1] == 0xBB &&
            (unsigned char)line[2] == 0xBF) {
            line.erase(0, 3);
        }

        // Strip carriage return.
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        std::string t = trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;  // blank or comment

        if (t.front() == '[' && t.back() == ']') {
            // Section header.
            std::string secName = trim(t.substr(1, t.size() - 2));
            m_sections.push_back({ secName, {} });
            cur = &m_sections.back();
            continue;
        }

        // key = value  (or key: value — support colon too)
        auto eq = t.find('=');
        if (eq == std::string::npos) {
            auto col = t.find(':');
            if (col == std::string::npos) continue;
            eq = col;
        }

        std::string key = trim(t.substr(0, eq));
        if (key.empty()) continue;

        std::string val = trim(t.substr(eq + 1));

        // Strip inline comment (semicolon NOT inside a quoted value).
        auto sc = val.find(';');
        if (sc != std::string::npos)
            val = trim(val.substr(0, sc));

        // If no current section, create an implicit default section "".
        if (!cur) {
            m_sections.push_back({ "", {} });
            cur = &m_sections.back();
        }

        // Upsert — later duplicates override earlier ones in same section.
        Entry* existing = findEntry(cur, key.c_str());
        if (existing) {
            existing->value = val;
        } else {
            cur->entries.push_back({ key, val });
        }
    }

    m_loaded = true;
    return true;
}

bool IniReader::reload()
{
    if (m_path.empty()) return false;
    return load(m_path);
}

// ── Getters ─────────────────────────────────────────────────────────────────────

std::string IniReader::getString(const char* section, const char* key,
                                  const std::string& def) const
{
    const Section* sec = findSection(section);
    if (!sec) return def;
    const Entry* e = findEntry(sec, key);
    return e ? e->value : def;
}

std::wstring IniReader::getWString(const char* section, const char* key,
                                    const std::wstring& def) const
{
    std::string narrow = getString(section, key, {});
    if (narrow.empty()) return def;
    // Narrow → wide via MultiByteToWideChar (UTF-8).
    int needed = MultiByteToWideChar(CP_UTF8, 0, narrow.c_str(), -1, nullptr, 0);
    if (needed <= 0) return def;
    std::wstring result(needed - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, narrow.c_str(), -1, result.data(), needed);
    return result;
}

int64_t IniReader::getInt(const char* section, const char* key, int64_t def) const
{
    std::string s = getString(section, key, {});
    if (s.empty()) return def;
    char* end = nullptr;
    // Accept 0x... hex or plain decimal.
    int64_t v = _strtoi64(s.c_str(), &end, 0);
    return (end != s.c_str() && *end == '\0') ? v : def;
}

double IniReader::getFloat(const char* section, const char* key, double def) const
{
    std::string s = getString(section, key, {});
    if (s.empty()) return def;
    char* end = nullptr;
    double v = strtod(s.c_str(), &end);
    return (end != s.c_str()) ? v : def;
}

bool IniReader::getBool(const char* section, const char* key, bool def) const
{
    std::string s = getString(section, key, {});
    if (s.empty()) return def;
    return parseBool(s, def);
}

bool IniReader::hasKey(const char* section, const char* key) const
{
    const Section* sec = findSection(section);
    if (!sec) return false;
    return findEntry(sec, key) != nullptr;
}

std::vector<IniReader::KeyValueEntry> IniReader::listAll() const
{
    std::vector<KeyValueEntry> out;
    for (const auto& sec : m_sections)
        for (const auto& e : sec.entries)
            out.push_back({ sec.name, e.key, e.value });
    return out;
}

// ── Setter ──────────────────────────────────────────────────────────────────────

void IniReader::setString(const char* section, const char* key, const std::string& value)
{
    Section* sec = findSection(section);
    if (!sec) {
        m_sections.push_back({ section, {} });
        sec = &m_sections.back();
    }
    Entry* e = findEntry(sec, key);
    if (e) {
        e->value = value;
    } else {
        sec->entries.push_back({ key, value });
    }
}

// ── Save (atomic) ────────────────────────────────────────────────────────────────

static bool writeFileAtomic(const std::wstring& path, const std::string& content)
{
    std::wstring tmp = path + L".tmp";

    HANDLE hTmp = CreateFileW(
        tmp.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
        nullptr
    );
    if (hTmp == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    bool ok = WriteFile(hTmp, content.c_str(), (DWORD)content.size(), &written, nullptr) != FALSE;
    CloseHandle(hTmp);

    if (!ok || written != (DWORD)content.size()) {
        DeleteFileW(tmp.c_str());
        return false;
    }

    // Atomic replace — safe on NTFS.
    if (!MoveFileExW(tmp.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool IniReader::save() const
{
    if (m_path.empty()) return false;
    return saveAs(m_path);
}

bool IniReader::saveAs(const std::wstring& path) const
{
    std::ostringstream oss;
    for (const auto& sec : m_sections) {
        if (!sec.name.empty())
            oss << "[" << sec.name << "]\n";
        for (const auto& e : sec.entries)
            oss << e.key << " = " << e.value << "\n";
        oss << "\n";
    }
    return writeFileAtomic(path, oss.str());
}

} // namespace ETUM::ini
