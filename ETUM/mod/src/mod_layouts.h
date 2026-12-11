#pragma once
// ============================================================
// PURPOSE: Game struct layouts that can change when the game updates, kept in
//          offsets.ini so they can be refreshed without a new mod build.
//
//          Each module that needs layout values keeps them as ordinary
//          variables with built-in defaults and registers them here
//          (RegisterLayouts() in mod_dino_restore, mod_dino_apply and
//          mod_map_zones). Load() then reads offsets.ini and overwrites the
//          variables for every key the file contains. A key that is missing
//          keeps its built-in value.
//
//          Call Load() once at startup (after the modules have registered) and
//          again after the automatic update has rewritten offsets.ini.
// ============================================================

#include <cstddef>
#include <cstdint>
#include <string>

namespace ETUM {
namespace layouts {

// section/key are the offsets.ini names. `value` must stay valid for the life
// of the process (the registered variables are all static).
void Add(const char* section, const char* key, uintptr_t* value);

// Reads every registered key from the given offsets.ini.
void Load(const std::wstring& offsetsIniPath);

// How many values are registered.
size_t Count();

}   // namespace layouts
}   // namespace ETUM
