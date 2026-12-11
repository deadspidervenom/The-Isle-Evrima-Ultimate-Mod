#pragma once
// ============================================================
// PURPOSE: Automatic offsets.ini update from UE4SS output. Does the same job
//          as UpdateOffsets.bat / UpdateOffsets.ps1, inside the mod.
//
//          When the running exe's PE timestamp differs from the one in
//          offsets.ini (the game was updated), and UE4SS.log and
//          UE4SS_ObjectDump.txt are in Win64\ue4ss, the RVAs come from the log
//          and the class member offsets come from the dump.
//
//          Rules it follows:
//            - UE4SS.log and the dump must both have been generated on the
//              NEW game build. The mod does not check that (the log does not
//              have to come from this run); it logs when each file was last
//              written. Using the right files is up to the server owner.
//            - offsets.ini is backed up first (offsets.ini.bak_<date>_<time>)
//              and then replaced in one step.
//            - [UNetConnection] RemoteAddr is never touched (it is not in
//              the dump).
//
//          Turned off by config.ini [offsets] auto_update = false.
//
// The parsing and rewriting live in mod_offset_updater_core.h.
// ============================================================

#include <cstdint>
#include <string>

namespace ETUM {
namespace offsetupdate {

// paDir      = Win64\TheIsleETUM (where offsets.ini lives)
// peTimestamp = PE timestamp of the running server exe
// Returns true if offsets.ini was rewritten (the caller should reload it).
bool TryAutoUpdate(const std::wstring& paDir, uint32_t peTimestamp);

}   // namespace offsetupdate
}   // namespace ETUM
