#include "thermolog/backend/api/monitoring_api.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <sstream>
#include <vector>

#include "thermolog/backend/api/json_writer.hpp"
#include "thermolog/backend/api/params.hpp"
#include "thermolog/backend/log.hpp"
#include "thermolog/backend/schema.hpp"
#include "thermolog/protocol/frame.hpp"
#include "thermolog/protocol/identity.hpp"
#include "thermolog/util/json.hpp"

namespace thermolog::backend::api {

namespace {

constexpr std::int64_t kNoLowerBound = 0;
constexpr std::int64_t kNoUpperBound = std::numeric_limits<std::int64_t>::max();
constexpr std::uint16_t kAllChannels = 0xFFFF;
constexpr std::size_t kMaxBenchmarkFileBytes = 2 * 1024 * 1024;

// SQL fragment for a reading that is a usable temperature (see
// has_usable_temperature): valid, drift-suspected or rate-limited.
#define THERMOLOG_USABLE "(m.temperature_mc IS NOT NULL AND m.status IN (0, 7, 9))"

struct ApiError {
    int status;
    std::string message;
};

[[noreturn]] void fail(int status, std::string message) {
    throw ApiError{status, std::move(message)};
}

HttpResponse json_response(std::string body, int status = 200) {
    HttpResponse r;
    r.status = status;
    r.body = std::move(body);
    return r;
}

HttpResponse error_response(int status, const std::string& message) {
    JsonWriter w;
    w.begin_object().key("error").begin_object();
    w.field("status", status).field("message", message);
    w.end_object().end_object();
    return json_response(w.take(), status);
}

std::int64_t now_utc_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}

double celsius(std::int64_t mc) {
    return static_cast<double>(mc) / 1000.0;
}

std::string number_text(double value) {
    if (!std::isfinite(value)) {
        return "";
    }
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof(buf), value);
    return std::string(buf, r.ptr);
}

std::string csv_field(std::string_view text) {
    if (text.find_first_of(",\"\r\n") == std::string_view::npos) {
        return std::string(text);
    }
    std::string out = "\"";
    for (const char c : text) {
        out += c;
        if (c == '"') {
            out += '"';
        }
    }
    out += '"';
    return out;
}

HttpResponse csv_response(std::string body, const std::string& filename) {
    HttpResponse r;
    r.content_type = "text/csv; charset=utf-8";
    r.headers.emplace_back("Content-Disposition", "attachment; filename=\"" + filename + "\"");
    r.body = std::move(body);
    return r;
}

const char* status_name(std::int64_t raw) {
    if (raw < 0 || raw > kMaxSensorStatusValue) {
        return "unknown";
    }
    return to_string(static_cast<SensorStatus>(raw));
}

const char* gap_reason_name(std::int64_t raw) {
    if (raw < kMinGapReasonValue || raw > kMaxGapReasonValue) {
        return "unknown";
    }
    return to_string(static_cast<GapReason>(raw));
}

// Inserts a stored JSON document only if it still parses; otherwise null.
void raw_json_or_null(JsonWriter& w, const Statement& q, int column) {
    if (q.is_null(column)) {
        w.null();
        return;
    }
    const std::string text = q.column_text(column);
    JsonParseError error;
    if (parse_json(text, error).is_null() && error.failed) {
        w.null();
        return;
    }
    w.raw(text);
}

void optional_int(JsonWriter& w, std::string_view key, const Statement& q, int column) {
    w.key(key);
    if (q.is_null(column)) {
        w.null();
    } else {
        w.value(q.column_int(column));
    }
}

void optional_time(JsonWriter& w, std::string_view key, const Statement& q, int column) {
    optional_int(w, key, q, column);
}

// ---- Parameter handling ---------------------------------------------------

void allow_params(const HttpRequest& r, std::initializer_list<std::string_view> allowed) {
    for (auto it = r.query.begin(); it != r.query.end(); it = r.query.upper_bound(it->first)) {
        if (std::find(allowed.begin(), allowed.end(), it->first) == allowed.end()) {
            std::string list;
            for (const auto a : allowed) {
                list += list.empty() ? "" : ", ";
                list += a;
            }
            fail(400, "unknown parameter '" + it->first + "'" +
                          (list.empty() ? std::string(" (none accepted)")
                                        : " (accepted: " + list + ")"));
        }
        if (r.query.count(it->first) > 1) {
            fail(400, "parameter '" + it->first + "' given more than once");
        }
    }
}

std::int64_t int_param(const HttpRequest& r, const char* name, std::int64_t fallback,
                       std::int64_t min, std::int64_t max) {
    const auto text = r.param(name);
    if (!text) {
        return fallback;
    }
    const auto value = parse_int(*text, min, max);
    if (!value) {
        fail(400, std::string(name) + " must be an integer in " + std::to_string(min) + ".." +
                      std::to_string(max));
    }
    return *value;
}

std::optional<std::int64_t> time_param(const HttpRequest& r, const char* name) {
    const auto text = r.param(name);
    if (!text) {
        return std::nullopt;
    }
    const auto value = parse_utc_time(*text);
    if (!value) {
        fail(400, std::string(name) +
                      " must be UTC ISO 8601 (e.g. 2026-12-06T10:00:00Z) or integer microseconds");
    }
    return value;
}

std::uint16_t channel_param(const HttpRequest& r) {
    const auto text = r.param("channels");
    if (!text) {
        return kAllChannels;
    }
    const auto mask = parse_channel_mask(*text);
    if (!mask) {
        fail(400, "channels must be a list of channels 0..15, e.g. 0,3,5-7");
    }
    return *mask;
}

std::optional<std::string> boot_param(const HttpRequest& r) {
    const auto text = r.param("boot");
    if (!text) {
        return std::nullopt;
    }
    std::uint64_t boot = 0;
    if (!parse_boot_id(*text, boot)) {
        fail(400, "boot must be a 16-digit hexadecimal boot id");
    }
    char canonical[kBootIdTextLength + 1];
    format_boot_id(boot, canonical);
    return std::string(canonical);
}

bool csv_format(const HttpRequest& r) {
    const auto text = r.param("format");
    if (!text || *text == "json") {
        return false;
    }
    if (*text == "csv") {
        return true;
    }
    fail(400, "format must be json or csv");
}

void bind_boot(Statement& q, int index, const std::optional<std::string>& boot) {
    if (boot) {
        q.bind(index, std::string_view(*boot));
    } else {
        q.bind_null(index);
    }
}

void write_channels(JsonWriter& w, std::uint16_t mask) {
    w.key("channels").begin_array();
    for (unsigned ch = 0; ch < kChannelCount; ++ch) {
        if (((static_cast<unsigned>(mask) >> ch) & 1U) != 0) {
            w.value(static_cast<int>(ch));
        }
    }
    w.end_array();
}

// Every request reads one consistent snapshot, even across several queries.
class ReadSnapshot {
public:
    explicit ReadSnapshot(Database& db) : db_(db) { db_.exec("BEGIN"); }
    ~ReadSnapshot() {
        try {
            db_.exec("COMMIT");
        } catch (const SqliteError&) {
        }
    }
    ReadSnapshot(const ReadSnapshot&) = delete;
    ReadSnapshot& operator=(const ReadSnapshot&) = delete;

private:
    Database& db_;
};

void require_device(Database& db, const std::string& device) {
    Statement q(db, "SELECT 1 FROM devices WHERE device_id = ?");
    q.bind(1, std::string_view(device));
    if (!q.step()) {
        fail(404, "unknown device '" + device + "'");
    }
}

// Time range of a device's stored frames with a known UTC timestamp.
bool data_range(Database& db, const std::string& device, const std::optional<std::string>& boot,
                std::int64_t& first, std::int64_t& last) {
    Statement q(db,
                "SELECT MIN(f.utc_timestamp_us), MAX(f.utc_timestamp_us) "
                "FROM boots b JOIN frames f ON f.boot_key = b.boot_key "
                "WHERE b.device_id = ?1 AND (?2 IS NULL OR b.boot_id = ?2) "
                "AND f.utc_timestamp_us IS NOT NULL");
    q.bind(1, std::string_view(device));
    bind_boot(q, 2, boot);
    if (!q.step() || q.is_null(0)) {
        return false;
    }
    first = q.column_int(0);
    last = q.column_int(1);
    return true;
}

struct TimeRange {
    std::int64_t from = kNoLowerBound;
    std::int64_t to = kNoUpperBound;  // Exclusive.
    bool empty = false;               // No data to default the range from.
};

// Resolves from/to for an aggregating query: defaults come from the data,
// and the span is bounded so one request cannot scan the whole history.
TimeRange aggregate_range(Database& db, const MonitoringApiConfig& config, const HttpRequest& r,
                          const std::string& device, const std::optional<std::string>& boot,
                          std::int64_t default_window_us) {
    TimeRange range;
    const auto from = time_param(r, "from");
    const auto to = time_param(r, "to");
    if (!from || !to) {
        std::int64_t first = 0;
        std::int64_t last = 0;
        if (!data_range(db, device, boot, first, last)) {
            range.empty = true;
        } else {
            range.to = to ? *to : last + 1;
            range.from = from ? *from
                              : (default_window_us > 0 ? std::max(first, range.to - default_window_us)
                                                       : first);
        }
    }
    if (from) {
        range.from = *from;
    }
    if (to) {
        range.to = *to;
    }
    if (range.empty) {
        return range;
    }
    if (range.from >= range.to) {
        fail(400, "from must be earlier than to");
    }
    if (range.to - range.from > config.max_aggregate_range_us) {
        fail(400, "time range too long for an aggregate query (max " +
                      std::to_string(config.max_aggregate_range_us / 1'000'000) + " s)");
    }
    return range;
}

// ---- Endpoints -------------------------------------------------------------

HttpResponse get_ready(Database& db) {
    Statement q(db, "SELECT MAX(version) FROM schema_version");
    const std::int64_t version = q.step() && !q.is_null(0) ? q.column_int(0) : 0;
    JsonWriter w;
    w.begin_object();
    if (version != kSchemaVersion) {
        w.field("status", "not_ready")
            .field("reason", "schema version mismatch")
            .field("schemaVersion", version)
            .field("expectedSchemaVersion", kSchemaVersion);
        w.end_object();
        return json_response(w.take(), 503);
    }
    w.field("status", "ready").field("schemaVersion", version).end_object();
    return json_response(w.take());
}

HttpResponse list_devices(Database& db, const MonitoringApiConfig& config, const HttpRequest& r) {
    allow_params(r, {"limit", "offset"});
    const std::int64_t limit =
        int_param(r, "limit", config.default_list_limit, 1, config.max_list_limit);
    const std::int64_t offset = int_param(r, "offset", 0, 0, 1'000'000'000);
    ReadSnapshot snapshot(db);
    Statement total(db, "SELECT COUNT(*) FROM devices");
    total.step();
    Statement q(db,
                "SELECT d.device_id, d.name, d.firmware_version, d.registered_at_us, "
                "d.last_seen_at_us, t.connection_state, t.state_received_at_us, "
                "(SELECT COUNT(*) FROM boots b WHERE b.device_id = d.device_id), "
                "(SELECT COUNT(*) FROM sensor_faults s WHERE s.device_id = d.device_id "
                " AND s.status = 'active') "
                "FROM devices d LEFT JOIN device_telemetry t ON t.device_id = d.device_id "
                "ORDER BY d.device_id LIMIT ? OFFSET ?");
    q.bind(1, limit).bind(2, offset);
    JsonWriter w;
    w.begin_object().key("devices").begin_array();
    while (q.step()) {
        w.begin_object()
            .field("deviceId", q.column_text(0))
            .field("name", q.column_text(1));
        w.key("firmwareVersion");
        q.is_null(2) ? w.null() : w.value(q.column_text(2));
        w.field("registeredAtUs", q.column_int(3));
        optional_time(w, "lastSeenAtUs", q, 4);
        w.key("connectionState");
        q.is_null(5) ? w.null() : w.value(q.column_text(5));
        optional_time(w, "connectionStateAtUs", q, 6);
        w.field("boots", q.column_int(7)).field("activeFaults", q.column_int(8));
        w.end_object();
    }
    w.end_array();
    w.field("total", total.column_int(0)).field("limit", limit).field("offset", offset);
    w.end_object();
    return json_response(w.take());
}

HttpResponse get_device(Database& db, const HttpRequest& r, const std::string& device) {
    allow_params(r, {});
    ReadSnapshot snapshot(db);
    Statement d(db,
                "SELECT d.name, d.firmware_version, d.registered_at_us, d.last_seen_at_us, "
                "t.connection_state, t.state_received_at_us FROM devices d "
                "LEFT JOIN device_telemetry t ON t.device_id = d.device_id WHERE d.device_id = ?");
    d.bind(1, std::string_view(device));
    if (!d.step()) {
        fail(404, "unknown device '" + device + "'");
    }
    JsonWriter w;
    w.begin_object().field("deviceId", device).field("name", d.column_text(0));
    w.key("firmwareVersion");
    d.is_null(1) ? w.null() : w.value(d.column_text(1));
    w.field("registeredAtUs", d.column_int(2));
    optional_time(w, "lastSeenAtUs", d, 3);
    w.key("connectionState");
    d.is_null(4) ? w.null() : w.value(d.column_text(4));
    optional_time(w, "connectionStateAtUs", d, 5);

    Statement boots(db,
                    "SELECT b.boot_id, b.first_seen_at_us, b.next_expected_sequence, "
                    "(SELECT COUNT(*) FROM frames f WHERE f.boot_key = b.boot_key), "
                    "(SELECT MIN(utc_timestamp_us) FROM frames f WHERE f.boot_key = b.boot_key "
                    " AND f.utc_timestamp_us IS NOT NULL), "
                    "(SELECT MAX(utc_timestamp_us) FROM frames f WHERE f.boot_key = b.boot_key) "
                    "FROM boots b WHERE b.device_id = ? ORDER BY b.first_seen_at_us, b.boot_key");
    boots.bind(1, std::string_view(device));
    std::int64_t frames = 0;
    w.key("boots").begin_array();
    while (boots.step()) {
        frames += boots.column_int(3);
        w.begin_object()
            .field("bootId", boots.column_text(0))
            .field("firstSeenAtUs", boots.column_int(1))
            .field("nextExpectedSequence", boots.column_int(2))
            .field("frames", boots.column_int(3));
        optional_time(w, "firstUtcUs", boots, 4);
        optional_time(w, "lastUtcUs", boots, 5);
        w.end_object();
    }
    w.end_array();

    Statement totals(db,
                     "SELECT "
                     "(SELECT COUNT(*) FROM frame_gaps g JOIN boots b ON b.boot_key = g.boot_key "
                     " WHERE b.device_id = ?1), "
                     "(SELECT COALESCE(SUM(g.count), 0) FROM frame_gaps g "
                     " JOIN boots b ON b.boot_key = g.boot_key WHERE b.device_id = ?1), "
                     "(SELECT COUNT(*) FROM frame_conflicts c JOIN boots b "
                     " ON b.boot_key = c.boot_key WHERE b.device_id = ?1), "
                     "(SELECT COUNT(*) FROM sensor_faults WHERE device_id = ?1), "
                     "(SELECT COUNT(*) FROM sensor_faults WHERE device_id = ?1 "
                     " AND status = 'active')");
    totals.bind(1, std::string_view(device));
    totals.step();
    w.key("totals").begin_object();
    w.field("frames", frames)
        .field("gapRecords", totals.column_int(0))
        .field("framesReportedLost", totals.column_int(1))
        .field("conflicts", totals.column_int(2))
        .field("faults", totals.column_int(3))
        .field("activeFaults", totals.column_int(4));
    w.end_object().end_object();
    return json_response(w.take());
}

HttpResponse get_sensors(Database& db, const HttpRequest& r, const std::string& device) {
    allow_params(r, {});
    ReadSnapshot snapshot(db);
    require_device(db, device);

    // Latest frame of the most recent boot: two indexed lookups rather than
    // a sort over every frame of the device.
    std::optional<std::int64_t> boot_key;
    std::string boot_id;
    Statement latest_boot(db,
                          "SELECT boot_key, boot_id FROM boots WHERE device_id = ? "
                          "ORDER BY first_seen_at_us DESC, boot_key DESC LIMIT 1");
    latest_boot.bind(1, std::string_view(device));
    if (latest_boot.step()) {
        boot_key = latest_boot.column_int(0);
        boot_id = latest_boot.column_text(1);
    }
    std::optional<std::int64_t> sequence;
    std::optional<std::int64_t> utc;
    if (boot_key) {
        Statement latest(db,
                         "SELECT frame_sequence, utc_timestamp_us FROM frames WHERE boot_key = ? "
                         "ORDER BY frame_sequence DESC LIMIT 1");
        latest.bind(1, *boot_key);
        if (latest.step()) {
            sequence = latest.column_int(0);
            if (!latest.is_null(1)) {
                utc = latest.column_int(1);
            }
        }
    }
    struct Reading {
        bool present = false;
        std::optional<std::int64_t> mc;
        std::int64_t status = 0;
    };
    std::array<Reading, kChannelCount> readings{};
    if (sequence) {
        Statement m(db,
                    "SELECT channel_id, temperature_mc, status FROM measurements "
                    "WHERE boot_key = ? AND frame_sequence = ?");
        m.bind(1, *boot_key).bind(2, *sequence);
        while (m.step()) {
            const auto ch = static_cast<std::size_t>(m.column_int(0));
            if (ch < kChannelCount) {
                readings[ch].present = true;
                if (!m.is_null(1)) {
                    readings[ch].mc = m.column_int(1);
                }
                readings[ch].status = m.column_int(2);
            }
        }
    }

    JsonWriter w;
    w.begin_object().field("deviceId", device).key("latestFrame");
    if (sequence) {
        w.begin_object().field("bootId", boot_id).field("sequence", *sequence).key("utcTimestampUs");
        utc ? w.value(*utc) : w.null();
        w.end_object();
    } else {
        w.null();
    }

    Statement sensors(db,
                      "SELECT s.channel_id, s.name, s.sensor_type, s.enabled, "
                      "s.calibration_offset, s.calibration_gain, f.fault_id, f.fault_type, "
                      "f.detected_at_us, f.deviation_celsius "
                      "FROM sensors s LEFT JOIN sensor_faults f ON f.device_id = s.device_id "
                      "AND f.channel_id = s.channel_id AND f.status = 'active' "
                      "WHERE s.device_id = ? ORDER BY s.channel_id, f.detected_at_us DESC");
    sensors.bind(1, std::string_view(device));
    w.key("sensors").begin_array();
    std::int64_t previous = -1;
    while (sensors.step()) {
        const std::int64_t ch = sensors.column_int(0);
        if (ch == previous) {
            continue;  // Only the newest active fault per channel.
        }
        previous = ch;
        w.begin_object().field("channel", ch);
        w.key("name");
        sensors.is_null(1) ? w.null() : w.value(sensors.column_text(1));
        w.field("type", sensors.column_text(2))
            .field("enabled", sensors.column_int(3) != 0)
            .field("calibrationOffsetCelsius", sensors.column_double(4))
            .field("calibrationGain", sensors.column_double(5));
        w.key("latest");
        const Reading& rd = readings[static_cast<std::size_t>(ch)];
        if (rd.present) {
            w.begin_object().key("temperatureCelsius");
            rd.mc ? w.value(celsius(*rd.mc)) : w.null();
            w.field("status", status_name(rd.status)).end_object();
        } else {
            w.null();
        }
        w.key("activeFault");
        if (sensors.is_null(6)) {
            w.null();
        } else {
            w.begin_object()
                .field("faultId", sensors.column_text(6))
                .field("type", sensors.column_text(7))
                .field("detectedAtUs", sensors.column_int(8))
                .field("deviationCelsius", sensors.column_double(9))
                .end_object();
        }
        w.end_object();
    }
    w.end_array().end_object();
    return json_response(w.take());
}

HttpResponse get_measurements_raw(Database& db, const MonitoringApiConfig& config,
                                  const HttpRequest& r, const std::string& device, bool csv) {
    const auto from = time_param(r, "from");
    const auto to = time_param(r, "to");
    const std::int64_t limit =
        int_param(r, "limit", config.default_frame_limit, 1, config.max_frame_limit);
    const std::uint16_t mask = channel_param(r);
    const auto boot = boot_param(r);
    std::optional<FrameCursor> cursor;
    if (const auto text = r.param("cursor")) {
        cursor = decode_cursor(*text);
        if (!cursor) {
            fail(400, "cursor is not a value returned by this API");
        }
    }
    const std::int64_t lo = from.value_or(kNoLowerBound);
    const std::int64_t hi = to.value_or(kNoUpperBound);
    if (lo >= hi) {
        fail(400, "from must be earlier than to");
    }

    ReadSnapshot snapshot(db);
    require_device(db, device);
    // Page of frames first (one row per frame, keyset-paged), then their
    // selected readings. LEFT JOIN keeps frames whose selected channels
    // have no rows, so paging never skips a frame.
    Statement q(db,
                "WITH page AS ("
                " SELECT f.boot_key, b.boot_id, f.frame_sequence, f.utc_timestamp_us, "
                " f.timestamp_uncertainty_us "
                " FROM boots b JOIN frames f ON f.boot_key = b.boot_key "
                " WHERE b.device_id = ?1 AND f.utc_timestamp_us >= ?2 AND f.utc_timestamp_us < ?3 "
                " AND (?4 IS NULL OR b.boot_id = ?4) "
                " AND (f.utc_timestamp_us, f.boot_key, f.frame_sequence) > (?5, ?6, ?7) "
                " ORDER BY f.utc_timestamp_us, f.boot_key, f.frame_sequence LIMIT ?8) "
                "SELECT p.boot_key, p.boot_id, p.frame_sequence, p.utc_timestamp_us, "
                "p.timestamp_uncertainty_us, m.channel_id, m.temperature_mc, m.status "
                "FROM page p LEFT JOIN measurements m ON m.boot_key = p.boot_key "
                "AND m.frame_sequence = p.frame_sequence AND ((?9 >> m.channel_id) & 1) = 1 "
                "ORDER BY p.utc_timestamp_us, p.boot_key, p.frame_sequence, m.channel_id");
    q.bind(1, std::string_view(device)).bind(2, lo).bind(3, hi);
    bind_boot(q, 4, boot);
    q.bind(5, cursor ? cursor->utc_us : std::numeric_limits<std::int64_t>::min())
        .bind(6, cursor ? cursor->boot_key : 0)
        .bind(7, cursor ? cursor->sequence : 0)
        .bind(8, limit + 1)  // One extra frame tells whether another page exists.
        .bind(9, static_cast<std::int64_t>(mask));

    JsonWriter w;
    std::string out;
    if (csv) {
        out = "boot_id,sequence,utc_timestamp_us,utc_time,channel,temperature_c,status\n";
    } else {
        w.begin_object().field("deviceId", device);
        write_channels(w, mask);
        w.key("frames").begin_array();
    }
    std::int64_t frames = 0;
    bool more = false;
    bool in_frame = false;
    FrameCursor last{};
    FrameCursor current{};
    std::string current_boot;
    std::int64_t current_uncertainty = 0;
    while (q.step()) {
        const FrameCursor key{q.column_int(3), q.column_int(0), q.column_int(2)};
        const bool new_frame = frames == 0 || key.utc_us != current.utc_us ||
                               key.boot_key != current.boot_key ||
                               key.sequence != current.sequence;
        if (new_frame) {
            if (frames == limit) {
                more = true;
                break;
            }
            if (in_frame && !csv) {
                w.end_array().end_object();
            }
            ++frames;
            current = key;
            last = key;
            current_boot = q.column_text(1);
            current_uncertainty = q.column_int(4);
            in_frame = true;
            if (!csv) {
                w.begin_object()
                    .field("bootId", current_boot)
                    .field("sequence", key.sequence)
                    .field("utcTimestampUs", key.utc_us)
                    .field("timestampUncertaintyUs", current_uncertainty)
                    .key("readings")
                    .begin_array();
            }
        }
        if (q.is_null(5)) {
            continue;  // Frame without readings on the selected channels.
        }
        const std::int64_t ch = q.column_int(5);
        const bool has_temp = !q.is_null(6);
        const double temp = has_temp ? celsius(q.column_int(6)) : 0.0;
        const char* status = status_name(q.column_int(7));
        if (csv) {
            out += current_boot + "," + std::to_string(key.sequence) + "," +
                   std::to_string(key.utc_us) + "," + format_utc_time(key.utc_us) + "," +
                   std::to_string(ch) + "," + (has_temp ? number_text(temp) : "") + "," +
                   status + "\n";
        } else {
            w.begin_object().field("channel", ch).key("temperatureCelsius");
            has_temp ? w.value(temp) : w.null();
            w.field("status", status).end_object();
        }
    }
    const std::optional<std::string> next =
        more ? std::optional<std::string>(encode_cursor(last)) : std::nullopt;
    if (csv) {
        HttpResponse resp = csv_response(std::move(out), device + "-measurements.csv");
        if (next) {
            resp.headers.emplace_back("X-Next-Cursor", *next);
        }
        return resp;
    }
    if (in_frame) {
        w.end_array().end_object();
    }
    w.end_array();
    w.field("count", frames).key("nextCursor");
    next ? w.value(*next) : w.null();
    w.end_object();
    return json_response(w.take());
}

HttpResponse get_measurements_downsampled(Database& db, const MonitoringApiConfig& config,
                                          const HttpRequest& r, const std::string& device,
                                          bool csv) {
    if (r.param("cursor") || r.param("limit")) {
        fail(400, "cursor and limit do not apply to downsampled queries");
    }
    const auto bucket_us = parse_seconds(*r.param("interval"), 1000, config.max_aggregate_range_us);
    if (!bucket_us) {
        fail(400, "interval must be a duration in seconds (at least 0.001)");
    }
    const std::uint16_t mask = channel_param(r);
    const auto boot = boot_param(r);

    ReadSnapshot snapshot(db);
    require_device(db, device);
    const TimeRange range = aggregate_range(db, config, r, device, boot, 0);
    if (!range.empty) {
        const std::int64_t buckets = (range.to - range.from + *bucket_us - 1) / *bucket_us;
        if (buckets > config.max_buckets) {
            fail(400, "interval too small for the range: " + std::to_string(buckets) +
                          " buckets (max " + std::to_string(config.max_buckets) + ")");
        }
    }

    JsonWriter w;
    std::string out;
    if (csv) {
        out = "bucket_start_us,bucket_start,channel,count,min_c,max_c,mean_c\n";
    } else {
        w.begin_object().field("deviceId", device).field("intervalUs", *bucket_us);
        w.key("from");
        range.empty ? w.null() : w.value(range.from);
        w.key("to");
        range.empty ? w.null() : w.value(range.to);
        write_channels(w, mask);
        w.key("buckets").begin_array();
    }
    if (!range.empty) {
        Statement q(db,
                    "SELECT (f.utc_timestamp_us - ?2) / ?5 AS bucket, m.channel_id, COUNT(*), "
                    "MIN(m.temperature_mc), MAX(m.temperature_mc), AVG(m.temperature_mc) "
                    "FROM boots b JOIN frames f ON f.boot_key = b.boot_key "
                    "JOIN measurements m ON m.boot_key = f.boot_key "
                    "AND m.frame_sequence = f.frame_sequence "
                    "WHERE b.device_id = ?1 AND f.utc_timestamp_us >= ?2 "
                    "AND f.utc_timestamp_us < ?3 AND (?4 IS NULL OR b.boot_id = ?4) "
                    "AND ((?6 >> m.channel_id) & 1) = 1 AND " THERMOLOG_USABLE " "
                    "GROUP BY bucket, m.channel_id ORDER BY bucket, m.channel_id");
        q.bind(1, std::string_view(device)).bind(2, range.from).bind(3, range.to);
        bind_boot(q, 4, boot);
        q.bind(5, *bucket_us).bind(6, static_cast<std::int64_t>(mask));
        std::int64_t open_bucket = -1;
        while (q.step()) {
            const std::int64_t bucket = q.column_int(0);
            const std::int64_t start = range.from + bucket * *bucket_us;
            const std::int64_t ch = q.column_int(1);
            const double min_c = celsius(q.column_int(3));
            const double max_c = celsius(q.column_int(4));
            const double mean_c = q.column_double(5) / 1000.0;
            if (csv) {
                out += std::to_string(start) + "," + format_utc_time(start) + "," +
                       std::to_string(ch) + "," + std::to_string(q.column_int(2)) + "," +
                       number_text(min_c) + "," + number_text(max_c) + "," + number_text(mean_c) +
                       "\n";
                continue;
            }
            if (bucket != open_bucket) {
                if (open_bucket >= 0) {
                    w.end_array().end_object();
                }
                open_bucket = bucket;
                w.begin_object().field("startUs", start).key("channels").begin_array();
            }
            w.begin_object()
                .field("channel", ch)
                .field("count", q.column_int(2))
                .field("minCelsius", min_c)
                .field("maxCelsius", max_c)
                .field("meanCelsius", mean_c)
                .end_object();
        }
        if (!csv && open_bucket >= 0) {
            w.end_array().end_object();
        }
    }
    if (csv) {
        return csv_response(std::move(out), device + "-measurements-downsampled.csv");
    }
    w.end_array().end_object();
    return json_response(w.take());
}

HttpResponse get_measurements(Database& db, const MonitoringApiConfig& config,
                              const HttpRequest& r, const std::string& device) {
    allow_params(r, {"from", "to", "channels", "boot", "limit", "cursor", "interval", "format"});
    const bool csv = csv_format(r);
    return r.param("interval") ? get_measurements_downsampled(db, config, r, device, csv)
                               : get_measurements_raw(db, config, r, device, csv);
}

HttpResponse get_statistics(Database& db, const MonitoringApiConfig& config, const HttpRequest& r,
                            const std::string& device) {
    allow_params(r, {"from", "to", "channels", "boot"});
    const std::uint16_t mask = channel_param(r);
    const auto boot = boot_param(r);
    ReadSnapshot snapshot(db);
    require_device(db, device);
    const TimeRange range =
        aggregate_range(db, config, r, device, boot, config.default_statistics_window_us);

    JsonWriter w;
    w.begin_object().field("deviceId", device);
    w.key("from");
    range.empty ? w.null() : w.value(range.from);
    w.key("to");
    range.empty ? w.null() : w.value(range.to);
    write_channels(w, mask);
    if (range.empty) {
        w.field("frames", 0).key("statistics").begin_array().end_array().end_object();
        return json_response(w.take());
    }

    Statement frames(db,
                     "SELECT COUNT(*), MIN(f.utc_timestamp_us), MAX(f.utc_timestamp_us) "
                     "FROM boots b JOIN frames f ON f.boot_key = b.boot_key "
                     "WHERE b.device_id = ?1 AND f.utc_timestamp_us >= ?2 "
                     "AND f.utc_timestamp_us < ?3 AND (?4 IS NULL OR b.boot_id = ?4)");
    frames.bind(1, std::string_view(device)).bind(2, range.from).bind(3, range.to);
    bind_boot(frames, 4, boot);
    frames.step();
    w.field("frames", frames.column_int(0));
    optional_time(w, "firstUtcUs", frames, 1);
    optional_time(w, "lastUtcUs", frames, 2);

    // Mean and variance in floating point: the sum of squared millidegrees
    // over a long range would overflow SQLite's 64-bit integer SUM.
    static constexpr const char* kFrom =
        "FROM boots b JOIN frames f ON f.boot_key = b.boot_key "
        "JOIN measurements m ON m.boot_key = f.boot_key AND m.frame_sequence = f.frame_sequence "
        "WHERE b.device_id = ?1 AND f.utc_timestamp_us >= ?2 AND f.utc_timestamp_us < ?3 "
        "AND (?4 IS NULL OR b.boot_id = ?4) AND ((?5 >> m.channel_id) & 1) = 1 ";
    Statement stats(db, std::string("SELECT m.channel_id, COUNT(*), "
                                    "SUM(" THERMOLOG_USABLE "), "
                                    "MIN(CASE WHEN " THERMOLOG_USABLE " THEN m.temperature_mc END), "
                                    "MAX(CASE WHEN " THERMOLOG_USABLE " THEN m.temperature_mc END), "
                                    "AVG(CASE WHEN " THERMOLOG_USABLE
                                    " THEN CAST(m.temperature_mc AS REAL) END), "
                                    "AVG(CASE WHEN " THERMOLOG_USABLE
                                    " THEN CAST(m.temperature_mc AS REAL) * m.temperature_mc END) ") +
                            kFrom + "GROUP BY m.channel_id ORDER BY m.channel_id");
    Statement statuses(db, std::string("SELECT m.channel_id, m.status, COUNT(*) ") + kFrom +
                               "GROUP BY m.channel_id, m.status ORDER BY m.channel_id, m.status");
    for (Statement* s : {&stats, &statuses}) {
        s->bind(1, std::string_view(device)).bind(2, range.from).bind(3, range.to);
        bind_boot(*s, 4, boot);
        s->bind(5, static_cast<std::int64_t>(mask));
    }
    std::vector<std::vector<std::pair<std::int64_t, std::int64_t>>> status_counts(kChannelCount);
    while (statuses.step()) {
        const auto ch = static_cast<std::size_t>(statuses.column_int(0));
        if (ch < kChannelCount) {
            status_counts[ch].emplace_back(statuses.column_int(1), statuses.column_int(2));
        }
    }
    w.key("statistics").begin_array();
    while (stats.step()) {
        const std::int64_t ch = stats.column_int(0);
        const std::int64_t usable = stats.column_int(2);
        w.begin_object()
            .field("channel", ch)
            .field("readings", stats.column_int(1))
            .field("usableReadings", usable);
        if (usable > 0) {
            const double mean = stats.column_double(5);
            const double variance = std::max(0.0, stats.column_double(6) - mean * mean);
            w.field("minCelsius", celsius(stats.column_int(3)))
                .field("maxCelsius", celsius(stats.column_int(4)))
                .field("meanCelsius", mean / 1000.0)
                .field("stddevCelsius", std::sqrt(variance) / 1000.0);
        } else {
            w.key("minCelsius").null().key("maxCelsius").null();
            w.key("meanCelsius").null().key("stddevCelsius").null();
        }
        w.key("statusCounts").begin_object();
        for (const auto& [status, n] : status_counts[static_cast<std::size_t>(ch)]) {
            w.field(status_name(status), n);
        }
        w.end_object().end_object();
    }
    w.end_array().end_object();
    return json_response(w.take());
}

HttpResponse get_faults(Database& db, const MonitoringApiConfig& config, const HttpRequest& r,
                        const std::string& device) {
    allow_params(r, {"status", "channels", "from", "to", "limit", "offset", "format"});
    const auto status = r.param("status");
    if (status && *status != "active" && *status != "resolved") {
        fail(400, "status must be active or resolved");
    }
    const std::uint16_t mask = channel_param(r);
    const auto from = time_param(r, "from");
    const auto to = time_param(r, "to");
    const std::int64_t limit =
        int_param(r, "limit", config.default_list_limit, 1, config.max_list_limit);
    const std::int64_t offset = int_param(r, "offset", 0, 0, 1'000'000'000);
    const bool csv = csv_format(r);
    if (from.value_or(kNoLowerBound) >= to.value_or(kNoUpperBound)) {
        fail(400, "from must be earlier than to");
    }

    ReadSnapshot snapshot(db);
    require_device(db, device);
    static constexpr const char* kWhere =
        "WHERE s.device_id = ?1 AND (?2 IS NULL OR s.status = ?2) "
        "AND ((?3 >> s.channel_id) & 1) = 1 AND s.detected_at_us >= ?4 AND s.detected_at_us < ?5 ";
    Statement total(db, std::string("SELECT COUNT(*) FROM sensor_faults s ") + kWhere);
    Statement q(db,
                std::string("SELECT s.fault_id, b.boot_id, s.channel_id, s.fault_type, s.status, "
                            "s.onset_sequence, s.onset_at_us, s.detected_sequence, "
                            "s.detected_at_us, s.resolved_sequence, s.resolved_at_us, "
                            "s.duration_us, s.temperature_celsius, s.reference_celsius, "
                            "s.deviation_celsius, s.max_deviation_celsius, s.supporting_frames, "
                            "s.historical FROM sensor_faults s "
                            "JOIN boots b ON b.boot_key = s.boot_key ") +
                    kWhere + "ORDER BY s.detected_at_us DESC, s.fault_id LIMIT ?6 OFFSET ?7");
    for (Statement* s : {&total, &q}) {
        s->bind(1, std::string_view(device));
        if (status) {
            s->bind(2, std::string_view(*status));
        } else {
            s->bind_null(2);
        }
        s->bind(3, static_cast<std::int64_t>(mask))
            .bind(4, from.value_or(kNoLowerBound))
            .bind(5, to.value_or(kNoUpperBound));
    }
    q.bind(6, limit).bind(7, offset);
    total.step();

    if (csv) {
        std::string out =
            "fault_id,boot_id,channel,type,status,onset_sequence,onset_at_us,detected_sequence,"
            "detected_at_us,resolved_sequence,resolved_at_us,duration_us,temperature_c,"
            "reference_c,deviation_c,max_deviation_c,supporting_frames,historical\n";
        while (q.step()) {
            for (int c = 0; c <= 17; ++c) {
                if (c > 0) {
                    out += ',';
                }
                if (q.is_null(c)) {
                    continue;
                }
                if (c >= 12 && c <= 15) {
                    out += number_text(q.column_double(c));
                } else if (c == 0 || c == 1 || c == 3 || c == 4) {
                    out += csv_field(q.column_text(c));
                } else {
                    out += std::to_string(q.column_int(c));
                }
            }
            out += '\n';
        }
        HttpResponse resp = csv_response(std::move(out), device + "-faults.csv");
        resp.headers.emplace_back("X-Total-Count", std::to_string(total.column_int(0)));
        return resp;
    }

    JsonWriter w;
    w.begin_object().field("deviceId", device).key("faults").begin_array();
    while (q.step()) {
        w.begin_object()
            .field("faultId", q.column_text(0))
            .field("bootId", q.column_text(1))
            .field("channel", q.column_int(2))
            .field("type", q.column_text(3))
            .field("status", q.column_text(4))
            .field("onsetSequence", q.column_int(5))
            .field("onsetAtUs", q.column_int(6))
            .field("detectedSequence", q.column_int(7))
            .field("detectedAtUs", q.column_int(8));
        optional_int(w, "resolvedSequence", q, 9);
        optional_time(w, "resolvedAtUs", q, 10);
        optional_int(w, "durationUs", q, 11);
        w.field("temperatureCelsius", q.column_double(12))
            .field("referenceCelsius", q.column_double(13))
            .field("deviationCelsius", q.column_double(14))
            .field("maxDeviationCelsius", q.column_double(15))
            .field("supportingFrames", q.column_int(16))
            .field("historical", q.column_int(17) != 0)
            .end_object();
    }
    w.end_array();
    w.field("total", total.column_int(0)).field("limit", limit).field("offset", offset);
    w.end_object();
    return json_response(w.take());
}

HttpResponse get_health(Database& db, const MonitoringApiConfig& config, const HttpRequest& r,
                        const std::string& device) {
    allow_params(r, {});
    ReadSnapshot snapshot(db);
    Statement q(db,
                "SELECT d.last_seen_at_us, t.connection_state, t.state_received_at_us, "
                "t.state_json, t.health_received_at_us, t.health_json "
                "FROM devices d LEFT JOIN device_telemetry t ON t.device_id = d.device_id "
                "WHERE d.device_id = ?");
    q.bind(1, std::string_view(device));
    if (!q.step()) {
        fail(404, "unknown device '" + device + "'");
    }
    const std::int64_t now = now_utc_us();
    JsonWriter w;
    w.begin_object().field("deviceId", device).field("serverTimeUs", now);
    optional_time(w, "lastSeenAtUs", q, 0);
    w.key("connectionState");
    q.is_null(1) ? w.null() : w.value(q.column_text(1));
    optional_time(w, "connectionStateAtUs", q, 2);
    w.key("status");
    raw_json_or_null(w, q, 3);
    optional_time(w, "healthReceivedAtUs", q, 4);
    w.key("healthAgeSeconds");
    if (q.is_null(4)) {
        w.null();
        w.field("stale", true);
    } else {
        const std::int64_t age = now - q.column_int(4);
        w.value(static_cast<double>(age) / 1e6);
        w.field("stale", age > config.health_stale_after_us);
    }
    w.key("health");
    raw_json_or_null(w, q, 5);
    w.end_object();
    return json_response(w.take());
}

// Copies the scalar members of one object of the device's health report.
void device_reported(JsonWriter& w, const JsonValue& health, const char* section) {
    const JsonValue* object = health.find(section);
    if (object == nullptr || !object->is_object()) {
        return;
    }
    w.key(section).begin_object();
    for (const auto& [name, value] : object->as_object()) {
        if (value.is_number()) {
            w.field(name, value.as_number());
        } else if (value.is_bool()) {
            w.field(name, value.as_bool());
        }
    }
    w.end_object();
}

HttpResponse get_replay(Database& db, const MonitoringApiConfig& config, const HttpRequest& r,
                        const std::string& device) {
    allow_params(r, {"limit"});
    const std::int64_t boots_limit = int_param(r, "limit", 20, 1, config.max_list_limit);
    ReadSnapshot snapshot(db);
    require_device(db, device);

    Statement boots(db,
                    "SELECT b.boot_key, b.boot_id, b.first_seen_at_us, b.next_expected_sequence, "
                    "(SELECT COUNT(*) FROM frames f WHERE f.boot_key = b.boot_key), "
                    "(SELECT MAX(frame_sequence) FROM frames f WHERE f.boot_key = b.boot_key), "
                    "(SELECT COUNT(*) FROM frames f WHERE f.boot_key = b.boot_key "
                    " AND f.frame_sequence >= b.next_expected_sequence), "
                    "(SELECT COALESCE(SUM(g.count), 0) FROM frame_gaps g "
                    " WHERE g.boot_key = b.boot_key AND g.first_sequence >= b.next_expected_sequence), "
                    "(SELECT COUNT(*) FROM frame_gaps g WHERE g.boot_key = b.boot_key), "
                    "(SELECT COALESCE(SUM(g.count), 0) FROM frame_gaps g "
                    " WHERE g.boot_key = b.boot_key), "
                    "(SELECT COUNT(*) FROM frame_conflicts c WHERE c.boot_key = b.boot_key) "
                    "FROM boots b WHERE b.device_id = ? "
                    "ORDER BY b.first_seen_at_us DESC, b.boot_key DESC LIMIT ?");
    boots.bind(1, std::string_view(device)).bind(2, boots_limit);
    Statement gaps(db,
                   "SELECT first_sequence, count, reason, received_at_us FROM frame_gaps "
                   "WHERE boot_key = ? ORDER BY first_sequence LIMIT 50");

    JsonWriter w;
    w.begin_object().field("deviceId", device).key("boots").begin_array();
    while (boots.step()) {
        const std::int64_t boundary = boots.column_int(3);
        const std::int64_t stored = boots.column_int(4);
        const std::int64_t above = boots.column_int(6);
        const std::int64_t gaps_above = boots.column_int(7);
        std::int64_t awaiting = 0;
        if (!boots.is_null(5) && boots.column_int(5) >= boundary) {
            awaiting = std::max<std::int64_t>(
                0, boots.column_int(5) + 1 - boundary - above - gaps_above);
        }
        w.begin_object()
            .field("bootId", boots.column_text(1))
            .field("firstSeenAtUs", boots.column_int(2))
            // Every sequence below this is a stored frame or a reported gap;
            // it is the cumulative acknowledgment the device last received.
            .field("nextExpectedSequence", boundary)
            .field("framesStored", stored);
        optional_int(w, "highestSequence", boots, 5);
        w.field("framesAboveBoundary", above)
            .field("sequencesAwaited", awaiting)
            .field("contiguous", above == 0 && gaps_above == 0)
            .field("gapRecords", boots.column_int(8))
            .field("framesReportedLost", boots.column_int(9))
            .field("conflicts", boots.column_int(10));
        gaps.bind(1, boots.column_int(0));
        w.key("gaps").begin_array();
        while (gaps.step()) {
            w.begin_object()
                .field("firstSequence", gaps.column_int(0))
                .field("count", gaps.column_int(1))
                .field("reason", gap_reason_name(gaps.column_int(2)))
                .field("receivedAtUs", gaps.column_int(3))
                .end_object();
        }
        gaps.reset();
        w.end_array().end_object();
    }
    w.end_array();

    // The device's own view of its journal and uplink, from its latest
    // health report (absent for devices that do not report health).
    Statement health(db,
                     "SELECT health_received_at_us, health_json FROM device_telemetry "
                     "WHERE device_id = ? AND health_json IS NOT NULL");
    health.bind(1, std::string_view(device));
    w.key("deviceReported");
    if (health.step()) {
        JsonParseError error;
        const JsonValue doc = parse_json(health.column_text(1), error);
        w.begin_object().field("receivedAtUs", health.column_int(0));
        device_reported(w, doc, "storage");
        device_reported(w, doc, "uplink");
        w.end_object();
    } else {
        w.null();
    }
    w.end_object();
    return json_response(w.take());
}

HttpResponse get_benchmarks(const MonitoringApiConfig& config, const HttpRequest& r) {
    allow_params(r, {});
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    std::error_code ec;
    if (!config.benchmarks_dir.empty()) {
        for (const auto& entry : fs::directory_iterator(config.benchmarks_dir, ec)) {
            if (entry.is_regular_file() && entry.path().extension() == ".json") {
                files.push_back(entry.path());
            }
        }
    }
    std::sort(files.begin(), files.end());
    JsonWriter w;
    w.begin_object().key("benchmarks").begin_array();
    for (const auto& path : files) {
        const auto size = fs::file_size(path, ec);
        if (ec || size > kMaxBenchmarkFileBytes) {
            continue;
        }
        std::ifstream in(path, std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        const std::string content = text.str();
        JsonParseError error;
        parse_json(content, error);
        if (error.failed) {
            log_warn("benchmark_file_invalid", {{"file", path.filename().string()}});
            continue;
        }
        w.begin_object()
            .field("name", path.stem().string())
            .field("file", path.filename().string())
            .field("sizeBytes", static_cast<std::uint64_t>(size))
            .key("result")
            .raw(content)
            .end_object();
    }
    w.end_array().end_object();
    return json_response(w.take());
}

std::vector<std::string> split_path(const std::string& path) {
    std::vector<std::string> parts;
    std::size_t start = 1;
    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        const std::size_t end = slash == std::string::npos ? path.size() : slash;
        parts.push_back(path.substr(start, end - start));
        start = end + 1;
    }
    return parts;
}

}  // namespace

MonitoringApi::MonitoringApi(MonitoringApiConfig config) : config_(std::move(config)) {
}

MonitoringApi::~MonitoringApi() = default;

Database& MonitoringApi::database() {
    if (!db_) {
        db_ = std::make_unique<Database>(config_.database_path, Database::Mode::ReadOnly);
        db_->exec("PRAGMA busy_timeout = 2000");
    }
    return *db_;
}

HttpResponse MonitoringApi::handle(const HttpRequest& request) {
    const std::vector<std::string> parts = split_path(request.path);
    try {
        if (request.path == "/health") {
            allow_params(request, {});
            return json_response(R"({"status":"ok"})");
        }
        if (request.path == "/ready") {
            allow_params(request, {});
            return get_ready(database());
        }
        if (request.path == "/api/benchmarks") {
            return get_benchmarks(config_, request);
        }
        if (parts.size() >= 2 && parts[0] == "api" && parts[1] == "devices") {
            if (parts.size() == 2) {
                return list_devices(database(), config_, request);
            }
            const std::string& device = parts[2];
            if (!is_valid_device_id(device)) {
                fail(400, "invalid device id");
            }
            if (parts.size() == 3) {
                return get_device(database(), request, device);
            }
            if (parts.size() == 4) {
                const std::string& what = parts[3];
                if (what == "sensors") {
                    return get_sensors(database(), request, device);
                }
                if (what == "measurements") {
                    return get_measurements(database(), config_, request, device);
                }
                if (what == "statistics") {
                    return get_statistics(database(), config_, request, device);
                }
                if (what == "faults") {
                    return get_faults(database(), config_, request, device);
                }
                if (what == "health") {
                    return get_health(database(), config_, request, device);
                }
                if (what == "replay") {
                    return get_replay(database(), config_, request, device);
                }
            }
        }
        return error_response(404, "no such endpoint");
    } catch (const ApiError& e) {
        return error_response(e.status, e.message);
    } catch (const SqliteError& e) {
        // Drop the connection: the next request reopens it (the database
        // may not exist yet, or may have been replaced).
        db_.reset();
        log_error("api_database_error", {{"path", request.path}, {"error", e.what()}});
        if (request.path == "/ready") {
            return json_response(R"({"status":"not_ready","reason":"database unavailable"})",
                                 503);
        }
        return error_response(503, "database unavailable");
    }
}

}  // namespace thermolog::backend::api

#undef THERMOLOG_USABLE
