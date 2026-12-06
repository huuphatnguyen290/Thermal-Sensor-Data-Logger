#include "thermolog/backend/ingestion_pipeline.hpp"

#include <map>
#include <utility>

#include "thermolog/backend/log.hpp"
#include "thermolog/protocol/identity.hpp"
#include "thermolog/util/json.hpp"

namespace thermolog::backend {

IngestionPipeline::IngestionPipeline(IngestionConfig config, IAckPublisher& acks)
    : config_(std::move(config)), acks_(acks), queue_(config_.queue_capacity) {
}

IngestionPipeline::~IngestionPipeline() {
    stop();
}

void IngestionPipeline::start() {
    if (running_.exchange(true)) {
        return;
    }
    // The repository is opened here, on the caller's thread, so schema or
    // open errors surface immediately; afterwards only the writer touches it.
    repository_ = std::make_unique<SqliteRepository>(config_.database_path, config_.database);
    if (config_.fault_detection) {
        fault_engine_ = std::make_unique<FaultEngine>(repository_->database(), config_.faults);
    }
    writer_ = std::thread([this] { run(); });
}

void IngestionPipeline::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    queue_.close();
    if (writer_.joinable()) {
        writer_.join();
    }
    repository_.reset();
}

bool IngestionPipeline::submit(std::string device_id_from_topic,
                               std::vector<std::uint8_t> payload) {
    return submit(std::move(device_id_from_topic), TopicKind::Samples, std::move(payload));
}

bool IngestionPipeline::submit(std::string device_id_from_topic, TopicKind kind,
                               std::vector<std::uint8_t> payload) {
    metrics_.messages_received.fetch_add(1, std::memory_order_relaxed);
    Message m{std::move(device_id_from_topic), std::move(payload), now_utc_us(), kind};
    if (!queue_.try_push(std::move(m))) {
        metrics_.messages_rejected_full.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

void IngestionPipeline::run() {
    // Catch up on frames committed before a restart but not yet evaluated.
    evaluate_pending_faults();
    while (!queue_.closed_and_empty()) {
        auto messages = queue_.pop_batch(config_.max_messages_per_transaction,
                                         std::chrono::milliseconds(200), config_.gather_window);
        if (!messages.empty()) {
            process(messages);
        } else if (fault_retry_pending_) {
            evaluate_pending_faults();
        }
    }
}

void IngestionPipeline::evaluate_pending_faults() {
    if (!fault_engine_) {
        return;
    }
    const std::uint64_t before = fault_engine_->stats().frames_evaluated;
    std::vector<FaultEvent> events;
    try {
        events = fault_engine_->process_pending(now_utc_us());
        fault_retry_pending_ = false;
    } catch (const SqliteError& e) {
        fault_retry_pending_ = true;
        metrics_.fault_evaluation_failures.fetch_add(1, std::memory_order_relaxed);
        log_error("fault_evaluation_failed", {{"error", e.what()}});
    }
    metrics_.frames_evaluated.fetch_add(fault_engine_->stats().frames_evaluated - before,
                                        std::memory_order_relaxed);
    publish_fault_events(events);
}

void IngestionPipeline::evaluate_faults(
    const std::vector<std::pair<std::string, std::uint64_t>>& boots) {
    if (!fault_engine_) {
        return;
    }
    const std::uint64_t before = fault_engine_->stats().frames_evaluated;
    std::vector<FaultEvent> events;
    for (const auto& [device, boot] : boots) {
        try {
            auto boot_events = fault_engine_->process_boot(device, boot, now_utc_us());
            for (auto& e : boot_events) {
                events.push_back(std::move(e));
            }
        } catch (const SqliteError& e) {
            // The detector cursor did not move; the frames are evaluated on
            // the next attempt. Data and acknowledgments are unaffected.
            fault_retry_pending_ = true;
            metrics_.fault_evaluation_failures.fetch_add(1, std::memory_order_relaxed);
            log_error("fault_evaluation_failed", {{"device", device}, {"error", e.what()}});
        }
    }
    metrics_.frames_evaluated.fetch_add(fault_engine_->stats().frames_evaluated - before,
                                        std::memory_order_relaxed);
    publish_fault_events(events);
}

void IngestionPipeline::publish_fault_events(const std::vector<FaultEvent>& events) {
    for (const FaultEvent& e : events) {
        if (e.transition == Transition::FaultDetected) {
            metrics_.faults_detected.fetch_add(1, std::memory_order_relaxed);
        } else {
            metrics_.faults_resolved.fetch_add(1, std::memory_order_relaxed);
        }
        log(e.historical ? LogLevel::Info : LogLevel::Warn, to_string(e.transition),
            {{"fault_id", e.fault_id},
             {"channel", static_cast<int>(e.channel)},
             {"type", to_string(e.incident.fault_class)},
             {"deviation_c", e.incident.deviation_at_detection_celsius},
             {"historical", e.historical}});
        if (fault_publisher_ != nullptr) {
            fault_publisher_->publish_fault(e);
        }
    }
}

void IngestionPipeline::store_telemetry(const std::vector<Message>& messages) {
    std::vector<TelemetryRecord> records;
    for (const Message& m : messages) {
        if (m.kind != TopicKind::Health && m.kind != TopicKind::Status) {
            continue;
        }
        const std::string_view text(reinterpret_cast<const char*>(m.payload.data()),
                                    m.payload.size());
        JsonParseError error;
        const JsonValue doc = text.size() <= kMaxTelemetryBytes ? parse_json(text, error)
                                                                : JsonValue{};
        TelemetryRecord r;
        r.device_id = m.device_id;
        r.received_at_us = m.received_at_us;
        r.json.assign(text);
        bool valid = doc.is_object();
        if (m.kind == TopicKind::Status) {
            r.kind = TelemetryRecord::Kind::Status;
            r.connection_state = doc.get_string("state", "");
            valid = valid && (r.connection_state == "online" || r.connection_state == "offline");
        }
        if (!valid) {
            metrics_.telemetry_rejected.fetch_add(1, std::memory_order_relaxed);
            log_warn("telemetry_rejected",
                     {{"device", m.device_id},
                      {"topic", topic_suffix(m.kind)},
                      {"bytes", static_cast<std::uint64_t>(m.payload.size())}});
            continue;
        }
        records.push_back(std::move(r));
    }
    if (records.empty()) {
        return;
    }
    try {
        repository_->store_telemetry(records);
        metrics_.telemetry_stored.fetch_add(records.size(), std::memory_order_relaxed);
    } catch (const SqliteError& e) {
        // Telemetry is a latest-value snapshot; the next report replaces it.
        metrics_.telemetry_failures.fetch_add(1, std::memory_order_relaxed);
        log_error("telemetry_store_failed", {{"error", e.what()}});
    }
}

void IngestionPipeline::process(std::vector<Message>& messages) {
    store_telemetry(messages);
    std::vector<DecodedBatch> batches;
    batches.reserve(messages.size());
    for (const Message& m : messages) {
        if (m.kind != TopicKind::Samples) {
            continue;
        }
        DecodedBatch batch;
        const auto result = decode_batch(m.payload.data(), m.payload.size(), batch);
        if (result.error != DecodeError::None) {
            metrics_.decode_errors.fetch_add(1, std::memory_order_relaxed);
            log_warn("batch_rejected", {{"device", m.device_id},
                                        {"reason", to_string(result.error)},
                                        {"bytes", static_cast<std::uint64_t>(m.payload.size())}});
            continue;
        }
        if (batch.device_id != m.device_id) {
            // A device may only publish into its own topic.
            metrics_.topic_mismatches.fetch_add(1, std::memory_order_relaxed);
            log_warn("batch_topic_mismatch",
                     {{"topic_device", m.device_id}, {"payload_device", batch.device_id}});
            continue;
        }
        batches.push_back(std::move(batch));
    }
    if (batches.empty()) {
        return;
    }

    std::vector<const DecodedBatch*> pointers;
    pointers.reserve(batches.size());
    for (const auto& b : batches) {
        pointers.push_back(&b);
    }

    std::vector<StoreResult> results;
    const auto started = std::chrono::steady_clock::now();
    try {
        results = repository_->store(pointers, messages.front().received_at_us);
    } catch (const SqliteError& e) {
        metrics_.transaction_failures.fetch_add(1, std::memory_order_relaxed);
        log_error("transaction_failed", {{"error", e.what()},
                                         {"code", e.code()},
                                         {"batches", static_cast<std::uint64_t>(batches.size())}});
        return;  // Nothing committed, nothing acknowledged.
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    metrics_.transactions.fetch_add(1, std::memory_order_relaxed);
    metrics_.last_transaction_us.store(elapsed, std::memory_order_relaxed);
    if (elapsed > metrics_.max_transaction_us.load(std::memory_order_relaxed)) {
        metrics_.max_transaction_us.store(elapsed, std::memory_order_relaxed);
    }

    // One acknowledgment per (device, boot), carrying the newest boundary.
    std::map<std::pair<std::string, std::uint64_t>, std::uint64_t> boundaries;
    std::uint64_t frames = 0;
    for (const StoreResult& r : results) {
        metrics_.batches_committed.fetch_add(1, std::memory_order_relaxed);
        metrics_.frames_inserted.fetch_add(r.frames_inserted, std::memory_order_relaxed);
        metrics_.frames_duplicate.fetch_add(r.frames_duplicate, std::memory_order_relaxed);
        metrics_.frames_conflicting.fetch_add(r.frames_conflicting, std::memory_order_relaxed);
        metrics_.gaps_inserted.fetch_add(r.gaps_inserted, std::memory_order_relaxed);
        metrics_.measurements_inserted.fetch_add(r.measurements_inserted,
                                                 std::memory_order_relaxed);
        frames += r.frames_inserted;
        auto& boundary = boundaries[{r.device_id, r.boot_id}];
        boundary = std::max(boundary, r.next_expected_sequence);
        if (r.frames_conflicting > 0) {
            log_warn("frame_identity_conflict",
                     {{"device", r.device_id}, {"conflicts", r.frames_conflicting}});
        }
    }
    for (const auto& [key, next] : boundaries) {
        const AckMessage ack{key.second, next};
        if (acks_.publish_ack(key.first, ack)) {
            metrics_.acks_published.fetch_add(1, std::memory_order_relaxed);
        } else {
            // A lost ack is safe: the device re-sends and gets acked again.
            metrics_.ack_publish_failures.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Fault evaluation runs after the acknowledgments went out.
    std::vector<std::pair<std::string, std::uint64_t>> boots;
    boots.reserve(boundaries.size());
    for (const auto& entry : boundaries) {
        boots.push_back(entry.first);
    }
    evaluate_faults(boots);

    log(LogLevel::Debug, "tx_committed",
        {{"batches", static_cast<std::uint64_t>(results.size())},
         {"frames", frames},
         {"duration_us", static_cast<std::int64_t>(elapsed)}});
}

}  // namespace thermolog::backend
