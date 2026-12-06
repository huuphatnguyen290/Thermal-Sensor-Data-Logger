#include "thermolog/backend/fault_engine.hpp"

#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>

#include "thermolog/protocol/identity.hpp"

namespace thermolog::backend {

namespace {

constexpr const char* kSnapshotTag = "tlfd1";

void put_incident(std::ostream& out, const FaultIncident& i) {
    out << ' ' << static_cast<int>(i.fault_class) << ' ' << i.onset_sequence << ' '
        << i.onset_timestamp_us << ' ' << i.detected_sequence << ' ' << i.detected_timestamp_us
        << ' ' << i.temperature_at_detection_celsius << ' ' << i.reference_at_detection_celsius
        << ' ' << i.deviation_at_detection_celsius << ' ' << i.max_abs_deviation_celsius << ' '
        << i.max_deviation_celsius << ' ' << i.supporting_frames << ' ' << (i.resolved ? 1 : 0)
        << ' ' << i.resolved_sequence << ' ' << i.resolved_timestamp_us;
}

bool get_incident(std::istream& in, FaultIncident& i) {
    int fault_class = 0;
    int resolved = 0;
    in >> fault_class >> i.onset_sequence >> i.onset_timestamp_us >> i.detected_sequence >>
        i.detected_timestamp_us >> i.temperature_at_detection_celsius >>
        i.reference_at_detection_celsius >> i.deviation_at_detection_celsius >>
        i.max_abs_deviation_celsius >> i.max_deviation_celsius >> i.supporting_frames >> resolved >>
        i.resolved_sequence >> i.resolved_timestamp_us;
    if (!in || (fault_class != 0 && fault_class != 1 && fault_class != 2)) {
        return false;
    }
    i.fault_class = fault_class == 2 ? FaultClass::LocalizedAnomaly : FaultClass::SensorDrift;
    i.resolved = resolved != 0;
    return true;
}

std::string boot_text(std::uint64_t boot_id) {
    char text[kBootIdTextLength + 1];
    format_boot_id(boot_id, text);
    return text;
}

void json_number(std::ostream& out, double value) {
    if (std::isfinite(value)) {
        out << value;
    } else {
        out << "null";
    }
}

}  // namespace

std::string encode_detector_snapshot(const NeighborDriftDetector::Snapshot& snapshot) {
    std::ostringstream out;
    out << std::setprecision(std::numeric_limits<double>::max_digits10);
    out << kSnapshotTag << ' ' << snapshot.next_sequence;
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        const auto& c = snapshot.channels[ch];
        out << ' ' << static_cast<int>(c.state) << ' ' << c.counter << ' '
            << snapshot.insufficient[ch];
        put_incident(out, c.candidate);
        put_incident(out, c.incident);
    }
    return out.str();
}

bool decode_detector_snapshot(const std::string& text, NeighborDriftDetector::Snapshot& out) {
    std::istringstream in(text);
    std::string tag;
    NeighborDriftDetector::Snapshot s;
    in >> tag >> s.next_sequence;
    if (!in || tag != kSnapshotTag) {
        return false;
    }
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        int state = 0;
        auto& c = s.channels[ch];
        in >> state >> c.counter >> s.insufficient[ch];
        if (!in || state < 0 || state > static_cast<int>(FaultState::Recovering)) {
            return false;
        }
        c.state = static_cast<FaultState>(state);
        if (!get_incident(in, c.candidate) || !get_incident(in, c.incident)) {
            return false;
        }
    }
    out = s;
    return true;
}

std::string make_fault_id(const std::string& device_id, std::uint64_t boot_id, std::uint8_t channel,
                          std::uint64_t onset_sequence) {
    return device_id + ":" + boot_text(boot_id) + ":" + std::to_string(channel) + ":" +
           std::to_string(onset_sequence);
}

std::string fault_event_json(const FaultEvent& e) {
    std::ostringstream out;
    out << std::setprecision(6);
    const FaultIncident& i = e.incident;
    out << "{\"faultId\":\"" << e.fault_id << "\",\"deviceId\":\"" << e.device_id
        << "\",\"bootId\":\"" << boot_text(e.boot_id)
        << "\",\"channelId\":" << static_cast<int>(e.channel) << ",\"event\":\""
        << to_string(e.transition) << "\",\"faultType\":\"" << to_string(i.fault_class)
        << "\",\"status\":\"" << (i.resolved ? "resolved" : "active")
        << "\",\"historical\":" << (e.historical ? "true" : "false")
        << ",\"onsetSequence\":" << i.onset_sequence
        << ",\"detectedSequence\":" << i.detected_sequence
        << ",\"detectedAtUs\":" << i.detected_timestamp_us << ",\"temperatureCelsius\":";
    json_number(out, i.temperature_at_detection_celsius);
    out << ",\"referenceCelsius\":";
    json_number(out, i.reference_at_detection_celsius);
    out << ",\"deviationCelsius\":";
    json_number(out, i.deviation_at_detection_celsius);
    out << ",\"maxDeviationCelsius\":";
    json_number(out, i.max_deviation_celsius);
    out << ",\"supportingFrames\":" << i.supporting_frames;
    if (i.resolved) {
        out << ",\"resolvedSequence\":" << i.resolved_sequence
            << ",\"resolvedAtUs\":" << i.resolved_timestamp_us
            << ",\"durationUs\":" << (i.resolved_timestamp_us - i.onset_timestamp_us);
    }
    out << "}";
    return out.str();
}

FaultEngine::FaultEngine(Database& db, FaultEngineConfig config)
    : db_(db), config_(std::move(config)) {
}

std::vector<FaultEvent> FaultEngine::process_boot(const std::string& device_id,
                                                  std::uint64_t boot_id, std::int64_t now_utc_us) {
    std::vector<FaultEvent> events;
    Statement select(db_,
                     "SELECT boot_key, next_expected_sequence FROM boots "
                     "WHERE device_id = ? AND boot_id = ?");
    select.bind(1, device_id).bind(2, boot_text(boot_id));
    if (!select.step()) {
        return events;
    }
    BootRow row;
    row.boot_key = select.column_int(0);
    row.device_id = device_id;
    row.boot_id = boot_id;
    row.committed_end = static_cast<std::uint64_t>(select.column_int(1));
    select.reset();
    process(row, now_utc_us, events);
    return events;
}

std::vector<FaultEvent> FaultEngine::process_pending(std::int64_t now_utc_us) {
    std::vector<BootRow> boots;
    {
        Statement select(db_,
                         "SELECT b.boot_key, b.device_id, b.boot_id, b.next_expected_sequence "
                         "FROM boots b LEFT JOIN fault_detector_state s USING (boot_key) "
                         "WHERE COALESCE(s.next_sequence, 0) < b.next_expected_sequence");
        while (select.step()) {
            BootRow row;
            row.boot_key = select.column_int(0);
            row.device_id = select.column_text(1);
            parse_boot_id(select.column_text(2), row.boot_id);
            row.committed_end = static_cast<std::uint64_t>(select.column_int(3));
            boots.push_back(std::move(row));
        }
    }
    std::vector<FaultEvent> events;
    for (const BootRow& row : boots) {
        process(row, now_utc_us, events);
    }
    return events;
}

void FaultEngine::process(const BootRow& boot, std::int64_t now_utc_us,
                          std::vector<FaultEvent>& events) {
    NeighborDriftDetector detector(config_.detection);
    {
        Statement load(db_, "SELECT state FROM fault_detector_state WHERE boot_key = ?");
        load.bind(1, boot.boot_key);
        if (load.step()) {
            NeighborDriftDetector::Snapshot snapshot;
            if (!decode_detector_snapshot(load.column_text(0), snapshot)) {
                throw SqliteError(0, "corrupt fault detector state for boot key " +
                                         std::to_string(boot.boot_key));
            }
            detector.restore(snapshot);
        }
    }
    while (detector.next_sequence() < boot.committed_end &&
           process_chunk(boot, detector, now_utc_us, events)) {
    }
}

bool FaultEngine::process_chunk(const BootRow& boot, NeighborDriftDetector& detector,
                                std::int64_t now_utc_us, std::vector<FaultEvent>& events) {
    const std::uint64_t begin = detector.next_sequence();
    const std::uint64_t end =
        std::min<std::uint64_t>(boot.committed_end, begin + config_.frames_per_transaction);
    std::vector<FaultEvent> chunk_events;

    Transaction tx(db_);
    Statement rows(db_,
                   "SELECT f.frame_sequence, f.monotonic_timestamp_us, f.utc_timestamp_us, "
                   "m.channel_id, m.temperature_mc, m.status "
                   "FROM frames f JOIN measurements m "
                   "ON m.boot_key = f.boot_key AND m.frame_sequence = f.frame_sequence "
                   "WHERE f.boot_key = ? AND f.frame_sequence >= ? AND f.frame_sequence < ? "
                   "ORDER BY f.frame_sequence, m.channel_id");
    Statement insert(db_,
                     "INSERT INTO sensor_faults (fault_id, device_id, boot_key, channel_id, "
                     "fault_type, status, onset_sequence, onset_at_us, detected_sequence, "
                     "detected_at_us, temperature_celsius, reference_celsius, deviation_celsius, "
                     "max_deviation_celsius, supporting_frames, historical, processed_at_us) "
                     "VALUES (?,?,?,?,?,'active',?,?,?,?,?,?,?,?,?,?,?) "
                     "ON CONFLICT (fault_id) DO NOTHING");
    Statement update(db_,
                     "UPDATE sensor_faults SET status = ?, resolved_sequence = ?, "
                     "resolved_at_us = ?, duration_us = ?, max_deviation_celsius = ?, "
                     "supporting_frames = ? WHERE fault_id = ?");

    auto update_incident = [&](std::uint8_t ch, const FaultIncident& i) {
        const std::string id = make_fault_id(boot.device_id, boot.boot_id, ch, i.onset_sequence);
        update.bind(1, std::string_view(i.resolved ? "resolved" : "active"));
        if (i.resolved) {
            update.bind(2, static_cast<std::int64_t>(i.resolved_sequence))
                .bind(3, i.resolved_timestamp_us)
                .bind(4, i.resolved_timestamp_us - i.onset_timestamp_us);
        } else {
            update.bind_null(2).bind_null(3).bind_null(4);
        }
        update.bind(5, i.max_deviation_celsius)
            .bind(6, static_cast<std::int64_t>(i.supporting_frames))
            .bind(7, id)
            .run();
    };

    AcquisitionFrame frame;
    bool have_frame = false;
    DetectionResult result;
    auto evaluate = [&]() {
        if (!have_frame || !detector.process(frame, result)) {
            return;
        }
        ++stats_.frames_evaluated;
        const bool historical = frame.utc_timestamp_us != kUtcUnknown &&
                                now_utc_us - frame.utc_timestamp_us > config_.live_window_us;
        for (std::uint8_t ch = 0; ch < kChannelCount; ++ch) {
            const Transition t = result.channels[ch].transition;
            if (t != Transition::FaultDetected && t != Transition::FaultResolved) {
                continue;
            }
            const FaultIncident& i = detector.machine(ch).incident();
            FaultEvent event;
            event.fault_id = make_fault_id(boot.device_id, boot.boot_id, ch, i.onset_sequence);
            event.device_id = boot.device_id;
            event.boot_id = boot.boot_id;
            event.channel = ch;
            event.transition = t;
            event.incident = i;
            event.historical = historical;
            if (t == Transition::FaultDetected) {
                insert.bind(1, event.fault_id)
                    .bind(2, boot.device_id)
                    .bind(3, boot.boot_key)
                    .bind(4, std::int64_t{ch})
                    .bind(5, std::string_view(to_string(i.fault_class)))
                    .bind(6, static_cast<std::int64_t>(i.onset_sequence))
                    .bind(7, i.onset_timestamp_us)
                    .bind(8, static_cast<std::int64_t>(i.detected_sequence))
                    .bind(9, i.detected_timestamp_us)
                    .bind(10, i.temperature_at_detection_celsius)
                    .bind(11, i.reference_at_detection_celsius)
                    .bind(12, i.deviation_at_detection_celsius)
                    .bind(13, i.max_deviation_celsius)
                    .bind(14, static_cast<std::int64_t>(i.supporting_frames))
                    .bind(15, std::int64_t{historical ? 1 : 0})
                    .bind(16, now_utc_us)
                    .run();
                ++stats_.faults_detected;
            } else {
                update_incident(ch, i);
                ++stats_.faults_resolved;
            }
            chunk_events.push_back(std::move(event));
        }
    };

    rows.bind(1, boot.boot_key)
        .bind(2, static_cast<std::int64_t>(begin))
        .bind(3, static_cast<std::int64_t>(end));
    while (rows.step()) {
        const auto sequence = static_cast<std::uint64_t>(rows.column_int(0));
        if (!have_frame || sequence != frame.sequence) {
            evaluate();
            frame = AcquisitionFrame{};
            frame.sequence = sequence;
            frame.acquired_monotonic_us = rows.column_int(1);
            frame.utc_timestamp_us = rows.is_null(2) ? kUtcUnknown : rows.column_int(2);
            frame.temperatures_mc.fill(kNoTemperature);
            frame.status.fill(SensorStatus::Missing);
            have_frame = true;
        }
        const auto ch = static_cast<std::size_t>(rows.column_int(3));
        if (ch < kChannelCount) {
            frame.temperatures_mc[ch] =
                rows.is_null(4) ? kNoTemperature : static_cast<std::int32_t>(rows.column_int(4));
            const auto status = rows.column_int(5);
            frame.status[ch] = is_valid_sensor_status(static_cast<std::uint8_t>(status))
                                   ? static_cast<SensorStatus>(status)
                                   : SensorStatus::Missing;
        }
    }
    evaluate();
    rows.reset();
    // Sequences in [begin, end) without a frame are committed gaps.
    detector.skip_to(end);

    // Keep open incidents' running statistics current.
    for (std::uint8_t ch = 0; ch < kChannelCount; ++ch) {
        if (detector.machine(ch).has_incident()) {
            update_incident(ch, detector.machine(ch).incident());
        }
    }

    Statement save(db_,
                   "INSERT INTO fault_detector_state (boot_key, next_sequence, state, "
                   "updated_at_us) VALUES (?, ?, ?, ?) ON CONFLICT (boot_key) DO UPDATE SET "
                   "next_sequence = excluded.next_sequence, state = excluded.state, "
                   "updated_at_us = excluded.updated_at_us");
    save.bind(1, boot.boot_key)
        .bind(2, static_cast<std::int64_t>(detector.next_sequence()))
        .bind(3, encode_detector_snapshot(detector.snapshot()))
        .bind(4, now_utc_us)
        .run();
    tx.commit();

    for (auto& e : chunk_events) {
        events.push_back(std::move(e));
    }
    return end > begin;
}

}  // namespace thermolog::backend
