#pragma once
// ============================================================
// PURPOSE:'s "auto-fill" feature — the project's own request: "admins
//          only need to make the database and we set it up automatically
//          on launch given the sql file is in the right area." On launch,
//          if mysql_mirroring is on, checks whether the target database
//          already has ETUM's tables; if it's a freshly-created empty
//          database, reads deploy/mysql/schema.sql and applies it so the
//          admin never has to run it by hand.
//
// Notes:
//   Deliberately its OWN small module, not folded into
//   mod_mysql_client.h/.cpp — that file is the generic connection
//   wrapper (Connection/PreparedStatement/ResultSet), used by
//   PlayerStore and every registry; this is one specific
//   startup-time feature built ON TOP of it, same separation the
//   project already keeps between e.g. mod_mysql_client.h (the
//   wrapper) and mod_player_store.h (a specific consumer of it).
//   Runs with its OWN short-lived Connection, used once and
//   closed — not PlayerStore's or any registry's long-lived one,
//   since this must run BEFORE any of those connect (see
//   and none of them exist yet at that point in startup.
//   Call site: mod_main.cpp, right after feature_toggle.ini
//   resolves (so IsEnabled(MySQLMirroring) reads the real
//   operator setting, not a pre-resolve default — see
//   The project's own note on loadCompanionConfig's map-calibration
//   boot-order bug for why that ordering matters) and BEFORE
//   PlayerStore::start()/every registry's Load()/LoadOrSeed()
//   (mod_companion_bans.Load, g_companionAffiliates.LoadOrSeed,
//   g_partyCodes.Load, g_skinPresets.LoadOrSeed) — so by the time
//   any of those connect and query, the tables already exist.
//   Detection: a single SHOW TABLES LIKE 'players' — if present,
//   treats the database as already set up and does nothing
//   further (never re-applies schema.sql over an existing,
//   possibly-customized database). "players" specifically
//   because PlayerStore itself is the one everything else FKs to
//   (see schema.sql) — if it exists, the whole schema was very
//   likely applied already; if it doesn't, nothing in this
//   database has been set up yet.
//   Statement splitting: schema.sql is ETUM's own generated file
//   with a known, simple shape — "--" line comments, CREATE TABLE
//   statements with no semicolons inside string literals. A
//   strip-comments-then-split-on-";" pass is safe for THIS file;
//   not a general-purpose SQL parser, and not meant to be one.
//   Best-effort per statement, not all-or-nothing: one malformed
//   or already-applied statement (e.g. an admin's hand-edited
//   copy) is logged and skipped rather than aborting every
//   remaining CREATE TABLE — same "soft failure, not fatal to
//   the mod" spirit as every other MySQL operation in this
//   project (see mod_mysql_client.h's own Connect() comment).
// ============================================================
#include <string>

namespace ETUM::mysql {

// Returns true if either (a) mysql_mirroring is off (nothing to do), (b)
// the database already has ETUM's tables (nothing to do), or (c) it
// applied schema.sql successfully. Returns false only on a real failure
// worth the operator's attention — couldn't connect, or schema.sql
// couldn't be found/read. Every outcome is logged clearly either way;
// callers don't need to log anything further themselves.
//
// schemaPath: full path to schema.sql. Callers should pass
// g_cfg.paDir + L"\\mysql\\schema.sql" (the "right area" the project's own
// request referred to — matches deploy/mysql/schema.sql's own
// repo-relative location once deployed).
bool AutoFillSchemaIfNeeded(const std::wstring& schemaPath);

} // namespace ETUM::mysql
