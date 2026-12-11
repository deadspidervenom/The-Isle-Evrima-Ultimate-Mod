#pragma once
// ============================================================
// PURPOSE: Server-side
//          engine behind the companion app's "MySQL Transfer" admin page —
//          moves one data group at a time between the raw data\ files and
//          MySQL, in either direction. The mod does ALL of the work; the
//          companion app is UI only (confirmed requirement).
//
// Notes:
//   A "data group" is one row in the Transfer UI. Each group is a
//   small struct of std::function callbacks (count / transfer /
//   deleteSource) registered lazily on first use in
//   mod_data_transfer.cpp — so adding a group never touches
//   mod_main.cpp, and this header stays free of every registry's
//   own header.
//   Never silently overwrite. Per item, a transfer ends
//   in exactly one outcome: moved (new at destination), merged
//   (combined with existing destination data — only where the
//   group's merge is genuinely sensible), identical (destination
//   already holds the exact same item — not a problem, nothing to
//   report), skipped (conflict with no sensible merge — reported),
//   failed (write error — reported).
//   Delete-after-transfer is a SEPARATE, second step.
//   Transfer() records which source items are now
//   safely at the destination (moved + merged + identical) as
//   Outcome::transferredKeys; the registry parks them as a
//   "pending delete"; the admin's yes/no arrives as
//   ADMIN_CONFIRM_DELETE_SOURCE. Deletion removes ONLY those
//   keys — a skipped or failed item is never deleted from the
//   source, since the destination doesn't have it.
//   More than one skipped/failed item => the itemized detail is
//   written to TheIsleETUM\transfer_reports\<group>_<dir>_<time>.txt
//   and only the path goes back to the UI.
//   One transfer at a time, server-wide (one mutex). Transfers run
//   on the companion session's recv thread, same as every other
//   admin handler; the small stage-1 groups finish in well under a
//   second. Larger groups (dino snapshots) will want a progress/
//   background story — not designed yet, flag it then.
// ============================================================
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ETUM::transfer {

enum class Direction { FileToMysql, MysqlToFile };

// Structural JSON helpers shared by groups whose payloads are JSON blobs (MySQL's JSON column
// re-normalises key order and whitespace, so text equality would report false differences).
bool JsonValid(const std::string& text);
bool JsonEquivalent(const std::string& a, const std::string& b); // false if either fails to parse

bool        ParseDirection(const std::string& s, Direction& out); // "file_to_mysql" | "mysql_to_file"
const char* DirectionName(Direction d);

struct Outcome {
    size_t moved = 0;
    size_t merged = 0;
    size_t identical = 0; // destination already had the exact same item
    size_t skipped = 0;
    size_t failed = 0;

    // One human-readable line per skipped/failed item (itemized detail —
    // goes to the report file when skipped+failed > 1).
    std::vector<std::string> detail;

    // Source items now safely present at the destination — the ONLY
    // things a follow-up "delete source" may remove. Key format
    // is private to each group.
    std::vector<std::string> transferredKeys;

    // Whole-group failure (e.g. MySQL unreachable). Nothing was changed.
    bool        fatal = false;
    std::string error;

    void Moved(const std::string& key)     { ++moved;     transferredKeys.push_back(key); }
    void Merged(const std::string& key)    { ++merged;    transferredKeys.push_back(key); }
    void Identical(const std::string& key) { ++identical; transferredKeys.push_back(key); }
    void Skip(const std::string& line)     { ++skipped;   detail.push_back("SKIPPED: " + line); }
    void Fail(const std::string& line)     { ++failed;    detail.push_back("FAILED: " + line); }
    void Fatal(const std::string& msg)     { fatal = true; error = msg; }
};

struct Counts {
    int64_t file = -1;  // -1 = could not be determined
    int64_t mysql = -1;
};

struct DataGroup {
    std::string id;          // stable wire id, e.g. "bans"
    std::string label;       // UI label
    std::string description; // one line shown under the label (merge behavior, in plain words)

    std::function<void(Counts&)>                                         count;
    std::function<void(Direction, Outcome&)>                              transfer;
    // Removes the given keys from the SOURCE side of `dir`. Returns how many were removed.
    std::function<size_t(Direction, const std::vector<std::string>&)>     deleteSource;
};

// ── Registry ────────────────────────────────────────────────────────────
const std::vector<DataGroup>& Groups();               // lazily registers on first call
const DataGroup*              FindGroup(const std::string& id);

struct TransferResult {
    Outcome     outcome;
    std::string reportPath;   // empty unless skipped+failed > 1
    bool        deletePending = false; // true if there's something to offer deleting
};

// Runs the transfer (serialized server-wide) and parks the pending delete.
// requesterSteam64 = the admin running the transfer from the companion app (ASCII steamId64, or
// empty). Groups use it for the one record the connection itself just wrote - see
// TransferRequester() below.
TransferResult RunTransfer(const DataGroup& g, Direction dir, const std::string& requesterSteam64 = std::string());

// The steamId64 of the admin whose app session started the transfer currently running (empty
// outside a transfer). Connecting the app is what makes a transfer possible, and connecting
// writes that admin's own record (credential hashes, IP, session events) into MySQL - so that
// one player's record legitimately exists on both sides with different credentials. Groups
// that would otherwise skip it as a conflict consult this. Only valid on the thread running
// the transfer (RunTransfer holds the server-wide transfer lock for its whole duration).
const std::string& TransferRequester();

// Resolves the parked pending delete for `groupId`. confirm=false just
// discards it. Returns false if nothing was pending. outDeleted = items removed.
bool ConfirmDeleteSource(const std::string& groupId, bool confirm, size_t& outDeleted, size_t& outPending);

} // namespace ETUM::transfer
