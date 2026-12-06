#include "thermolog/backend/schema.hpp"

#include <string>

namespace thermolog::backend {
namespace {

// Physical design notes
// ---------------------
// * Frame identity (device_id, boot_id, frame_sequence) is mapped to a small
//   integer `boot_key` so the 16 measurement rows per frame do not repeat two
//   text keys. With ~13.8 M measurement rows per device-day this keeps the
//   table and its primary-key b-tree compact.
// * `frames` and `measurements` are WITHOUT ROWID tables clustered on their
//   natural keys, so replayed duplicates are rejected by the primary key
//   itself and a frame's 16 readings are stored contiguously.
// * The acquisition timestamp lives on the frame. All channels of a frame
//   share it (simultaneous sampling); per-channel skew is bounded by the
//   frame's timestamp uncertainty. Measurement queries join on the clustered
//   key, which is a range scan.
// * `payload_crc` is the CRC-32C carried in the device record. Comparing it
//   is how a re-delivered frame is distinguished from a conflicting payload
//   that reuses an existing identity.
constexpr const char* kSchemaV1 = R"SQL(
CREATE TABLE IF NOT EXISTS schema_version (
    version INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS devices (
    device_id        TEXT PRIMARY KEY,
    name             TEXT NOT NULL,
    firmware_version TEXT,
    registered_at_us INTEGER NOT NULL,
    last_seen_at_us  INTEGER
);

CREATE TABLE IF NOT EXISTS sensors (
    device_id          TEXT NOT NULL REFERENCES devices(device_id),
    channel_id         INTEGER NOT NULL CHECK (channel_id BETWEEN 0 AND 15),
    sensor_type        TEXT NOT NULL DEFAULT 'K',
    name               TEXT,
    calibration_offset REAL DEFAULT 0,
    calibration_gain   REAL DEFAULT 1,
    enabled            INTEGER NOT NULL DEFAULT 1,
    PRIMARY KEY (device_id, channel_id)
);

CREATE TABLE IF NOT EXISTS boots (
    boot_key               INTEGER PRIMARY KEY,
    device_id              TEXT NOT NULL REFERENCES devices(device_id),
    boot_id                TEXT NOT NULL,
    first_seen_at_us       INTEGER NOT NULL,
    next_expected_sequence INTEGER NOT NULL DEFAULT 0,
    UNIQUE (device_id, boot_id)
);

CREATE TABLE IF NOT EXISTS frames (
    boot_key                 INTEGER NOT NULL REFERENCES boots(boot_key),
    frame_sequence           INTEGER NOT NULL,
    scheduled_monotonic_us   INTEGER NOT NULL,
    monotonic_timestamp_us   INTEGER NOT NULL,
    utc_timestamp_us         INTEGER,
    timestamp_uncertainty_us INTEGER NOT NULL,
    clock_quality            INTEGER NOT NULL,
    flags                    INTEGER NOT NULL,
    valid_mask               INTEGER NOT NULL,
    fault_mask               INTEGER NOT NULL,
    cold_junction_mc         INTEGER,
    payload_crc              INTEGER NOT NULL,
    received_at_us           INTEGER NOT NULL,
    PRIMARY KEY (boot_key, frame_sequence)
) WITHOUT ROWID;

CREATE INDEX IF NOT EXISTS frames_by_utc ON frames (boot_key, utc_timestamp_us);

CREATE TABLE IF NOT EXISTS measurements (
    boot_key         INTEGER NOT NULL,
    frame_sequence   INTEGER NOT NULL,
    channel_id       INTEGER NOT NULL CHECK (channel_id BETWEEN 0 AND 15),
    temperature_mc   INTEGER,
    status           INTEGER NOT NULL,
    PRIMARY KEY (boot_key, frame_sequence, channel_id),
    FOREIGN KEY (boot_key, frame_sequence) REFERENCES frames (boot_key, frame_sequence)
) WITHOUT ROWID;

CREATE TABLE IF NOT EXISTS frame_gaps (
    boot_key       INTEGER NOT NULL REFERENCES boots(boot_key),
    first_sequence INTEGER NOT NULL,
    count          INTEGER NOT NULL CHECK (count > 0),
    reason         INTEGER NOT NULL,
    received_at_us INTEGER NOT NULL,
    PRIMARY KEY (boot_key, first_sequence)
) WITHOUT ROWID;

CREATE TABLE IF NOT EXISTS frame_conflicts (
    conflict_id     INTEGER PRIMARY KEY,
    boot_key        INTEGER NOT NULL REFERENCES boots(boot_key),
    frame_sequence  INTEGER NOT NULL,
    stored_crc      INTEGER NOT NULL,
    received_crc    INTEGER NOT NULL,
    received_at_us  INTEGER NOT NULL
);
)SQL";

// v2: fault detection results. `sensor_faults` holds one row per incident
// with a deterministic id, so re-evaluating a frame can never duplicate an
// incident; `fault_detector_state` is the per-boot detector cursor and state,
// written in the same transaction as the incidents it produced.
constexpr const char* kSchemaV2 = R"SQL(
CREATE TABLE IF NOT EXISTS sensor_faults (
    fault_id              TEXT PRIMARY KEY,
    device_id             TEXT NOT NULL REFERENCES devices(device_id),
    boot_key              INTEGER NOT NULL REFERENCES boots(boot_key),
    channel_id            INTEGER NOT NULL CHECK (channel_id BETWEEN 0 AND 15),
    fault_type            TEXT NOT NULL,
    status                TEXT NOT NULL CHECK (status IN ('active', 'resolved')),
    onset_sequence        INTEGER NOT NULL,
    onset_at_us           INTEGER NOT NULL,
    detected_sequence     INTEGER NOT NULL,
    detected_at_us        INTEGER NOT NULL,
    resolved_sequence     INTEGER,
    resolved_at_us        INTEGER,
    duration_us           INTEGER,
    temperature_celsius   REAL NOT NULL,
    reference_celsius     REAL NOT NULL,
    deviation_celsius     REAL NOT NULL,
    max_deviation_celsius REAL NOT NULL,
    supporting_frames     INTEGER NOT NULL,
    historical            INTEGER NOT NULL DEFAULT 0,
    processed_at_us       INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS sensor_faults_by_device
    ON sensor_faults (device_id, detected_at_us);
CREATE INDEX IF NOT EXISTS sensor_faults_active
    ON sensor_faults (device_id, status);

CREATE TABLE IF NOT EXISTS fault_detector_state (
    boot_key      INTEGER PRIMARY KEY REFERENCES boots(boot_key),
    next_sequence INTEGER NOT NULL,
    state         TEXT NOT NULL,
    updated_at_us INTEGER NOT NULL
);
)SQL";

// v3: latest device-reported telemetry. Devices publish health snapshots and a
// retained online/offline status; only the newest of each is kept per device.
// Payloads are stored verbatim (validated JSON) so the API can return exactly
// what the device reported.
constexpr const char* kSchemaV3 = R"SQL(
CREATE TABLE IF NOT EXISTS device_telemetry (
    device_id             TEXT PRIMARY KEY REFERENCES devices(device_id),
    connection_state      TEXT,
    state_json            TEXT,
    state_received_at_us  INTEGER,
    health_json           TEXT,
    health_received_at_us INTEGER
);
)SQL";

}  // namespace

void configure_connection(Database& db, const DatabaseOptions& options) {
    db.exec("PRAGMA journal_mode = WAL");
    db.exec(options.synchronous_full ? "PRAGMA synchronous = FULL" : "PRAGMA synchronous = NORMAL");
    db.exec("PRAGMA foreign_keys = ON");
    db.exec("PRAGMA busy_timeout = " + std::to_string(options.busy_timeout_ms));
    db.exec("PRAGMA wal_autocheckpoint = " + std::to_string(options.wal_autocheckpoint_pages));
}

void migrate(Database& db) {
    Transaction tx(db);
    // Every step is idempotent (IF NOT EXISTS), so older databases are
    // upgraded in place by running all of them.
    db.exec(kSchemaV1);
    db.exec(kSchemaV2);
    db.exec(kSchemaV3);
    Statement current(db, "SELECT MAX(version) FROM schema_version");
    const bool has_row = current.step() && !current.is_null(0);
    const auto version = has_row ? current.column_int(0) : 0;
    current.reset();
    if (version > kSchemaVersion) {
        throw SqliteError(0, "database schema version " + std::to_string(version) +
                                 " is newer than supported " + std::to_string(kSchemaVersion));
    }
    if (version < kSchemaVersion) {
        Statement set(db, "INSERT INTO schema_version (version) VALUES (?)");
        set.bind(1, std::int64_t{kSchemaVersion}).run();
    }
    tx.commit();
}

}  // namespace thermolog::backend
