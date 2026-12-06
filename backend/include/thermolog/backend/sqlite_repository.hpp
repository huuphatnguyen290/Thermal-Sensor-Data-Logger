#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "thermolog/backend/schema.hpp"
#include "thermolog/backend/sqlite.hpp"
#include "thermolog/protocol/batch_codec.hpp"

namespace thermolog::backend {

// Outcome of persisting one decoded batch.
struct StoreResult {
    std::string device_id;
    std::uint64_t boot_id = 0;
    std::uint32_t frames_inserted = 0;
    std::uint32_t frames_duplicate = 0;    // Same identity, same payload (replay/retry).
    std::uint32_t frames_conflicting = 0;  // Same identity, different payload (recorded).
    std::uint32_t gaps_inserted = 0;
    std::uint32_t gaps_duplicate = 0;
    std::uint32_t measurements_inserted = 0;
    // Cumulative acknowledgment boundary for this boot after the batch:
    // every sequence below it is a committed frame or gap.
    std::uint64_t next_expected_sequence = 0;
};

// Latest device-reported telemetry (health snapshot or connection status).
// `json` must already be validated; it is stored verbatim.
struct TelemetryRecord {
    enum class Kind { Health, Status };
    Kind kind = Kind::Health;
    std::string device_id;
    std::string json;
    std::string connection_state;  // Status only: "online" or "offline".
    std::int64_t received_at_us = 0;
};

// Single-writer SQLite persistence for device batches.
//
// Duplicate safety: a frame is identified by (device_id, boot_id, sequence).
// Re-delivered frames are detected by the primary key and do not add rows;
// a re-delivered identity with a different payload CRC is kept out of the
// data tables and logged to `frame_conflicts` (first write wins).
//
// Not thread-safe: own it from exactly one writer thread.
class SqliteRepository {
public:
    explicit SqliteRepository(const std::string& path, const DatabaseOptions& options = {});

    // Persists several batches in ONE transaction (all or nothing) and returns
    // one result per batch. Throws SqliteError if the transaction fails; in
    // that case nothing was committed and nothing may be acknowledged.
    std::vector<StoreResult> store(const std::vector<const DecodedBatch*>& batches,
                                   std::int64_t received_at_us);

    StoreResult store_one(const DecodedBatch& batch, std::int64_t received_at_us);

    // Upserts the newest health / status per device in one transaction. An
    // older record never replaces a newer one. A status alone (it may be the
    // broker-published will) does not count as the device being seen.
    void store_telemetry(const std::vector<TelemetryRecord>& records);

    // Current acknowledgment boundary (0 if the boot is unknown).
    std::uint64_t next_expected_sequence(const std::string& device_id, std::uint64_t boot_id);

    Database& database() { return db_; }

private:
    std::int64_t ensure_boot(const std::string& device_id, std::uint64_t boot_id,
                             std::int64_t now_us);
    StoreResult store_in_transaction(const DecodedBatch& batch, std::int64_t received_at_us);
    std::uint64_t advance_contiguous(std::int64_t boot_key);

    Database db_;
    Statement upsert_device_;
    Statement insert_sensor_;
    Statement select_boot_;
    Statement insert_boot_;
    Statement insert_frame_;
    Statement select_frame_crc_;
    Statement insert_measurement_;
    Statement insert_gap_;
    Statement insert_conflict_;
    Statement select_next_expected_;
    Statement select_next_by_key_;
    Statement frame_exists_;
    Statement gap_at_;
    Statement update_next_expected_;
    Statement insert_device_;
    Statement upsert_health_;
    Statement upsert_state_;
};

}  // namespace thermolog::backend
