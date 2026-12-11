// ============================================================
// PURPOSE: Registry and loader for game struct layouts. See mod_layouts.h.
// ============================================================

#include "mod_layouts.h"
#include "mod_ini_reader.h"
#include "mod_logger.h"

#include <vector>

namespace ETUM {
namespace layouts {

namespace {

struct Item {
    const char* section;
    const char* key;
    uintptr_t*  value;
};

std::vector<Item>& Items()
{
    static std::vector<Item> items;
    return items;
}

}   // namespace

void Add(const char* section, const char* key, uintptr_t* value)
{
    Items().push_back({ section, key, value });
}

size_t Count() { return Items().size(); }

void Load(const std::wstring& offsetsIniPath)
{
    ETUM::ini::IniReader r;
    if (!r.load(offsetsIniPath)) {
        LOG_WARN("Layouts: cannot read %ls - using the built-in struct layouts.", offsetsIniPath.c_str());
        return;
    }
    size_t fromFile = 0;
    for (const Item& it : Items()) {
        if (r.hasKey(it.section, it.key)) {
            *it.value = (uintptr_t)r.getInt(it.section, it.key, (int64_t)*it.value);
            ++fromFile;
        }
    }
    LOG_DIAG("Layouts: %u of %u values read from offsets.ini, the rest use built-in defaults.",
             (unsigned)fromFile, (unsigned)Items().size());
}

}   // namespace layouts
}   // namespace ETUM
