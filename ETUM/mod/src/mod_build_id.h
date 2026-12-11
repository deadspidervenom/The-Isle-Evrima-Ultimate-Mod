#pragma once
// mod_build_id.h — IsleETUM mod version and build identification
// Update ISLE_ETUM_VERSION_* when releasing a new build.

#define ISLE_ETUM_VERSION_MAJOR    0
#define ISLE_ETUM_VERSION_MINOR    1
#define ISLE_ETUM_VERSION_PATCH    0

#define ISLE_ETUM_VERSION_STR      "0.1.0"
#define ISLE_ETUM_BINARY_NAME      "version.dll"
#define ISLE_ETUM_PROJECT_NAME     "IsleETUM"

// Target game build. The PE timestamp check in mod_offset_scanner.cpp
// compares this against the loaded binary and triggers a re-scan if different.
#define ISLE_TARGET_PE_TIMESTAMP   0xB4CFB087u   // build 0.21.1425

// Folder created under Win64\ for all IsleETUM files
#define ISLE_ETUM_FOLDER             L"TheIsleETUM"
#define ISLE_ETUM_FOLDER_A           "TheIsleETUM"

// File names relative to the TheIsleETUM folder. NOT currently referenced
// anywhere else in the mod (checked) — path construction went
// through InjConfig/CompanionConfig fields instead once those existed.
// Kept up to date anyway since they're the kind of thing a future grep
// would trust.
#define ISLE_CONFIG_FILE           L"TheIsleETUM\\config.ini"
#define ISLE_OFFSETS_FILE          L"TheIsleETUM\\offsets.ini"
#define ISLE_LOG_FILE              L"TheIsleETUM\\TheIsleETUM.log"
#define ISLE_LINKS_FILE            L"TheIsleETUM\\data\\misc\\mumble_links.json"   // moved under data\misc\
#define ISLE_PLAYERS_DIR           L"TheIsleETUM\\data\\players"                   // moved under data\
