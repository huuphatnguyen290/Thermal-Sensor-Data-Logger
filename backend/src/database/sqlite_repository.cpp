#include "thermolog/backend/sqlite_repository.hpp"

#include "thermolog/protocol/identity.hpp"
#include "thermolog/protocol/record_codec.hpp"

namespace thermolog::backend {
namespace {

Database open_configured(const std::string& path, const DatabaseOptions& options) {
    Database db(path);
    configure_connection(db, options);
    migrate(db);
    return db;
}

std::string boot_text(std::uint64_t boot_id) {
    char text[kBootIdTextLength + 1];
    format_boot_id(boot_id, text);
    return text;
}

// The record CRC is the last four bytes of the record encoding; recompute it
// from the decoded frame so it does not depend on how the frame arrived.
std::int64_t frame_crc(const AcquisitionFrame& frame) {
    std::uint8_t raw[kMaxRecordSize];
    const std::size_t n = encode_frame(frame, raw, sizeof(raw));
    return static_cast<std::int64_t>(static_cast<std::uint32_t>(raw[n - 4]) |
                                     (static_cast<std::uint32_t>(raw[n - 3]) << 8) |
                                     (static_cast<std::uint32_t>(raw[n - 2]) << 16) |
                                     (static_cast<std::uint32_t>(raw[n - 1]) << 24));
}

}  // namespace

SqliteRepository::SqliteRepository(const std::string& path, const DatabaseOptions& options)
    : db_(open_configured(path, options)),
      upsert_device_(db_,
                     "INSERT INTO devices (device_id, name, registered_at_us, last_seen_at_us) "
                     "VALUES (?1, ?1, ?2, ?2) "
                     "ON CONFLICT (device_id) DO UPDATE SET last_seen_at_us = excluded.last_seen_at_us"),
      insert_sensor_(db_,
                     "INSERT OR IGNORE INTO sensors (device_id, channel_id, sensor_type, name) "
                     "VALUES (?, ?, 'K', ?)"),
      select_boot_(db_, "SELECT boot_key FROM boots WHERE device_id = ? AND boot_id = ?"),
      insert_boot_(db_,
                   "INSERT INTO boots (device_id, boot_id, first_seen_at_us) VALUES (?, ?, ?)"),
      insert_frame_(db_,
                    "INSERT INTO frames (boot_key, frame_sequence, scheduled_monotonic_us, "
                    "monotonic_timestamp_us, utc_timestamp_us, timestamp_uncertainty_us, "
                    "clock_quality, flags, valid_mask, fault_mask, cold_junction_mc, payload_crc, "
                    "received_at_us) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?) "
                    "ON CONFLICT DO NOTHING"),
      select_frame_crc_(db_,
                        "SELECT payload_crc FROM frames WHERE boot_key = ? AND frame_sequence = ?"),
      insert_measurement_(db_,
                          "INSERT INTO measurements (boot_key, frame_sequence, channel_id, "
                          "temperature_mc, status) VALUES (?, ?, ?, ?, ?)"),
      insert_gap_(db_,
                  "INSERT INTO frame_gaps (boot_key, first_sequence, count, reason, received_at_us) "
                  "VALUES (?, ?, ?, ?, ?) ON CONFLICT DO NOTHING"),
      insert_conflict_(db_,
                       "INSERT INTO frame_conflicts (boot_key, frame_sequence, stored_crc, "
                       "received_crc, received_at_us) VALUES (?, ?, ?, ?, ?)"),
      select_next_expected_(db_,
                            "SELECT next_expected_sequence FROM boots "
                            "WHERE device_id = ? AND boot_id = ?"),
      select_next_by_key_(db_, "SELECT next_expected_sequence FROM boots WHERE boot_key = ?"),
      frame_exists_(db_, "SELECT 1 FROM frames WHERE boot_key = ? AND frame_sequence = ?"),
      gap_at_(db_, "SELECT count FROM frame_gaps WHERE boot_key = ? AND first_sequence = ?"),
      update_next_expected_(db_,
                            "UPDATE boots SET next_expected_sequence = ? WHERE boot_key = ?"),
      insert_device_(db_,
                     "INSERT OR IGNORE INTO devices (device_id, name, registered_at_us) "
                     "VALUES (?1, ?1, ?2)"),
      upsert_health_(db_,
                     "INSERT INTO device_telemetry (device_id, health_json, health_received_at_us) "
                     "VALUES (?, ?, ?) ON CONFLICT (device_id) DO UPDATE SET "
                     "health_json = excluded.health_json, "
                     "health_received_at_us = excluded.health_received_at_us "
                     "WHERE excluded.health_received_at_us >= "
                     "COALESCE(device_telemetry.health_received_at_us, 0)"),
      upsert_state_(db_,
                    "INSERT INTO device_telemetry (device_id, connection_state, state_json, "
                    "state_received_at_us) VALUES (?, ?, ?, ?) ON CONFLICT (device_id) DO UPDATE SET "
                    "connection_state = excluded.connection_state, "
                    "state_json = excluded.state_json, "
                    "state_received_at_us = excluded.state_received_at_us "
                    "WHERE excluded.state_received_at_us >= "
                    "COALESCE(device_telemetry.state_received_at_us, 0)") {}

std::int64_t SqliteRepository::ensure_boot(const std::string& device_id, std::uint64_t boot_id,
                                           std::int64_t now_us) {
    upsert_device_.bind(1, device_id).bind(2, now_us).run();
    if (db_.changes() > 0) {
        for (std::int64_t ch = 0; ch < static_cast<std::int64_t>(kChannelCount); ++ch) {
            const std::string name = (ch + 1 < 10 ? "S0" : "S") + std::to_string(ch + 1);
            insert_sensor_.bind(1, device_id).bind(2, ch).bind(3, name).run();
        }
    }
    const std::string boot = boot_text(boot_id);
    select_boot_.bind(1, device_id).bind(2, boot);
    if (select_boot_.step()) {
        const std::int64_t key = select_boot_.column_int(0);
        select_boot_.reset();
        return key;
    }
    select_boot_.reset();
    insert_boot_.bind(1, device_id).bind(2, boot).bind(3, now_us).run();
    return db_.last_insert_rowid();
}

std::uint64_t SqliteRepository::advance_contiguous(std::int64_t boot_key) {
    select_next_by_key_.bind(1, boot_key);
    select_next_by_key_.step();
    const auto start = static_cast<std::uint64_t>(select_next_by_key_.column_int(0));
    select_next_by_key_.reset();

    // Walk forward over committed frames and reported gaps. Each step is a
    // primary-key lookup; in-order delivery advances one step per frame.
    std::uint64_t next = start;
    while (true) {
        frame_exists_.bind(1, boot_key).bind(2, static_cast<std::int64_t>(next));
        const bool frame = frame_exists_.step();
        frame_exists_.reset();
        if (frame) {
            ++next;
            continue;
        }
        gap_at_.bind(1, boot_key).bind(2, static_cast<std::int64_t>(next));
        const bool gap = gap_at_.step();
        const auto count = gap ? static_cast<std::uint64_t>(gap_at_.column_int(0)) : 0;
        gap_at_.reset();
        if (gap) {
            next += count;
            continue;
        }
        break;
    }
    if (next != start) {
        update_next_expected_.bind(1, static_cast<std::int64_t>(next)).bind(2, boot_key).run();
    }
    return next;
}

StoreResult SqliteRepository::store_in_transaction(const DecodedBatch& batch,
                                                   std::int64_t received_at_us) {
    StoreResult result;
    result.device_id = batch.device_id;
    result.boot_id = batch.boot_id;
    const std::int64_t boot_key = ensure_boot(batch.device_id, batch.boot_id, received_at_us);

    for (const Record& record : batch.records) {
        if (record.type == RecordType::Gap) {
            const GapRecord& gap = record.gap;
            insert_gap_.bind(1, boot_key)
                .bind(2, static_cast<std::int64_t>(gap.first_sequence))
                .bind(3, static_cast<std::int64_t>(gap.count))
                .bind(4, static_cast<std::int64_t>(gap.reason))
                .bind(5, received_at_us)
                .run();
            if (db_.changes() > 0) {
                ++result.gaps_inserted;
            } else {
                ++result.gaps_duplicate;
            }
            continue;
        }

        const AcquisitionFrame& f = record.frame;
        const auto seq = static_cast<std::int64_t>(f.sequence);
        const std::int64_t crc = frame_crc(f);
        insert_frame_.bind(1, boot_key)
            .bind(2, seq)
            .bind(3, f.scheduled_monotonic_us)
            .bind(4, f.acquired_monotonic_us)
            .bind(5, f.utc_timestamp_us == kUtcUnknown ? std::optional<std::int64_t>{}
                                                       : std::optional<std::int64_t>{f.utc_timestamp_us})
            .bind(6, static_cast<std::int64_t>(f.timestamp_uncertainty_us))
            .bind(7, static_cast<std::int64_t>(f.clock_status))
            .bind(8, static_cast<std::int64_t>(f.flags))
            .bind(9, static_cast<std::int64_t>(f.valid_channel_mask()))
            .bind(10, static_cast<std::int64_t>(f.fault_channel_mask))
            .bind(11, f.cold_junction_mc == kNoTemperature
                          ? std::optional<std::int64_t>{}
                          : std::optional<std::int64_t>{f.cold_junction_mc})
            .bind(12, crc)
            .bind(13, received_at_us)
            .run();
        if (db_.changes() == 0) {
            select_frame_crc_.bind(1, boot_key).bind(2, seq);
            select_frame_crc_.step();
            const std::int64_t stored = select_frame_crc_.column_int(0);
            select_frame_crc_.reset();
            if (stored == crc) {
                ++result.frames_duplicate;
            } else {
                ++result.frames_conflicting;
                insert_conflict_.bind(1, boot_key)
                    .bind(2, seq)
                    .bind(3, stored)
                    .bind(4, crc)
                    .bind(5, received_at_us)
                    .run();
            }
            continue;
        }
        ++result.frames_inserted;
        for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
            const std::int32_t t = f.temperatures_mc[ch];
            insert_measurement_.bind(1, boot_key)
                .bind(2, seq)
                .bind(3, static_cast<std::int64_t>(ch))
                .bind(4, t == kNoTemperature ? std::optional<std::int64_t>{}
                                             : std::optional<std::int64_t>{t})
                .bind(5, static_cast<std::int64_t>(f.status[ch]))
                .run();
            ++result.measurements_inserted;
        }
    }
    result.next_expected_sequence = advance_contiguous(boot_key);
    return result;
}

std::vector<StoreResult> SqliteRepository::store(const std::vector<const DecodedBatch*>& batches,
                                                 std::int64_t received_at_us) {
    std::vector<StoreResult> results;
    results.reserve(batches.size());
    Transaction tx(db_);
    for (const DecodedBatch* batch : batches) {
        results.push_back(store_in_transaction(*batch, received_at_us));
    }
    // Only after COMMIT returns (WAL fsync'ed with synchronous=FULL) may the
    // caller acknowledge anything in `results`.
    tx.commit();
    return results;
}

void SqliteRepository::store_telemetry(const std::vector<TelemetryRecord>& records) {
    Transaction tx(db_);
    for (const TelemetryRecord& r : records) {
        if (r.kind == TelemetryRecord::Kind::Health) {
            upsert_device_.bind(1, r.device_id).bind(2, r.received_at_us).run();
            upsert_health_.bind(1, r.device_id).bind(2, r.json).bind(3, r.received_at_us).run();
        } else {
            insert_device_.bind(1, r.device_id).bind(2, r.received_at_us).run();
            upsert_state_.bind(1, r.device_id)
                .bind(2, r.connection_state)
                .bind(3, r.json)
                .bind(4, r.received_at_us)
                .run();
        }
    }
    tx.commit();
}

StoreResult SqliteRepository::store_one(const DecodedBatch& batch, std::int64_t received_at_us) {
    return store({&batch}, received_at_us).front();
}

std::uint64_t SqliteRepository::next_expected_sequence(const std::string& device_id,
                                                       std::uint64_t boot_id) {
    select_next_expected_.bind(1, device_id).bind(2, boot_text(boot_id));
    const std::uint64_t next =
        select_next_expected_.step() ? static_cast<std::uint64_t>(select_next_expected_.column_int(0))
                                     : 0;
    select_next_expected_.reset();
    return next;
}

}  // namespace thermolog::backend
