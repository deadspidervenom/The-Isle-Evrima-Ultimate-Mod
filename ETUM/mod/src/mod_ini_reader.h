#pragma once
// mod_ini_reader.h — IsleETUM minimal dependency-free INI file reader/writer
//
// Generic INI key/value store. No external dependencies, no <regex>.
// Used by mod_config.cpp to load config.ini + offsets.ini. See
//         (config.ini) and (offsets.ini) for the exact key
//         sets this is expected to round-trip.
//
// Case-insensitive section/key lookup. Preserves on-disk order for re-saving.
// Not thread-safe by itself — load once at startup; if reloading from another
// thread, the caller (mod_config.cpp) is responsible for its own locking.

#include <string>
#include <vector>
#include <cstdint>

namespace ETUM::ini {

    class IniReader {
    public:
        IniReader() = default;

        // Loads from disk and remembers `path` for reload()/save(). Returns
        // false if the file cannot be opened — callers should fall back to
        // built-in defaults rather than treat this as fatal (see mod_config.cpp).
        bool load(const std::wstring& path);

        // Re-reads the path previously passed to load(). Returns false if
        // never loaded or the file has since disappeared.
        bool reload();

        // Typed getters — section and key names are matched case-insensitively.
        // All return `def` when the section/key/file does not exist.
        std::string  getString (const char* section, const char* key, const std::string&  def) const;
        std::wstring getWString(const char* section, const char* key, const std::wstring& def) const;
        int64_t      getInt    (const char* section, const char* key, int64_t def) const; // accepts "0x.." hex
        double       getFloat  (const char* section, const char* key, double  def) const;
        bool         getBool   (const char* section, const char* key, bool    def) const;

        // Existence check without invoking a default-value code path.
        bool hasKey(const char* section, const char* key) const;

        // [New] Full enumeration — every section/key/value currently
        // loaded, in on-disk order. Added for the companion server's
        // Config & Offsets admin panel, which needs to show every
        // key present rather than requiring the caller to already know
        // which keys exist (unlike every other accessor above, which are
        // all targeted single-key lookups).
        struct KeyValueEntry { std::string section; std::string key; std::string value; };
        std::vector<KeyValueEntry> listAll() const;

        // In-memory mutation only. Call save()/saveAs() to persist. The
        // automatic offsets.ini update does not use this class (it rewrites
        // values in place so comments survive; see mod_offset_updater_core.h).
        void setString(const char* section, const char* key, const std::string& value);

        // Atomic write: writes "<path>.tmp" then MoveFileExW-replaces the
        // target, so a process kill mid-write can never leave a truncated
        // offsets.ini behind.
        bool save() const;
        bool saveAs(const std::wstring& path) const;

        bool isLoaded() const { return m_loaded; }
        const std::wstring& path() const { return m_path; }

    private:
        struct Entry   { std::string key; std::string value; };
        struct Section { std::string name; std::vector<Entry> entries; };

        Section*       findSection(const char* name);
        const Section* findSection(const char* name) const;
        Entry*         findEntry(Section* sec, const char* key);
        const Entry*   findEntry(const Section* sec, const char* key) const;

        std::vector<Section> m_sections;
        std::wstring         m_path;
        bool                 m_loaded = false;
    };

    // ── Free helpers (used internally; exposed for mod_config.cpp's own parsing) ──
    std::string trim(const std::string& s);
    bool        parseBool(const std::string& s, bool def);

} // namespace ETUM::ini
