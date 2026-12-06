#pragma once

#include "thermolog/backend/sqlite.hpp"

namespace thermolog::backend {

inline constexpr int kSchemaVersion = 3;

struct DatabaseOptions {
    // FULL: the WAL is fsync'ed on every commit, so a committed transaction
    // survives an OS crash or power loss. Acknowledgments are only sent after
    // a commit returns, so this is what makes an ack a durability promise.
    // NORMAL would be faster but could lose recently acknowledged frames.
    bool synchronous_full = true;
    int busy_timeout_ms = 5000;
    // Pages; SQLite checkpoints the WAL automatically past this size.
    int wal_autocheckpoint_pages = 4000;
};

// Applies connection pragmas (WAL, synchronous, foreign keys, busy timeout).
void configure_connection(Database& db, const DatabaseOptions& options);

// Creates tables and indexes if missing; rejects databases from a newer
// schema version.
void migrate(Database& db);

}  // namespace thermolog::backend
