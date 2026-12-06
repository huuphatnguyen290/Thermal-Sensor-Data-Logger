#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "thermolog/backend/bounded_queue.hpp"
#include "thermolog/backend/fault_engine.hpp"
#include "thermolog/backend/sqlite_repository.hpp"
#include "thermolog/protocol/ack.hpp"
#include "thermolog/protocol/topics.hpp"

namespace thermolog::backend {

// Sends application acknowledgments back to devices (MQTT in production,
// a recorder in tests).
class IAckPublisher {
public:
    virtual ~IAckPublisher() = default;
    virtual bool publish_ack(const std::string& device_id, const AckMessage& ack) = 0;
};

struct IngestionConfig {
    std::string database_path;
    DatabaseOptions database;
    std::size_t queue_capacity = 2048;
    // Up to this many MQTT messages are committed in one SQLite transaction.
    std::size_t max_messages_per_transaction = 64;
    // After the first message arrives, wait this long for more before
    // committing. Trades a little latency for far fewer fsyncs under load.
    std::chrono::milliseconds gather_window{10};

    // Neighbour drift detection over committed data (runs on the writer
    // thread after each commit; never delays acknowledgments).
    bool fault_detection = true;
    FaultEngineConfig faults;
};

struct IngestionMetrics {
    std::atomic<std::uint64_t> messages_received{0};
    std::atomic<std::uint64_t> messages_rejected_full{0};
    std::atomic<std::uint64_t> decode_errors{0};
    std::atomic<std::uint64_t> topic_mismatches{0};
    std::atomic<std::uint64_t> transactions{0};
    std::atomic<std::uint64_t> transaction_failures{0};
    std::atomic<std::uint64_t> batches_committed{0};
    std::atomic<std::uint64_t> frames_inserted{0};
    std::atomic<std::uint64_t> frames_duplicate{0};
    std::atomic<std::uint64_t> frames_conflicting{0};
    std::atomic<std::uint64_t> gaps_inserted{0};
    std::atomic<std::uint64_t> measurements_inserted{0};
    std::atomic<std::uint64_t> acks_published{0};
    std::atomic<std::uint64_t> ack_publish_failures{0};
    std::atomic<std::int64_t> last_transaction_us{0};
    std::atomic<std::int64_t> max_transaction_us{0};
    std::atomic<std::uint64_t> frames_evaluated{0};
    std::atomic<std::uint64_t> faults_detected{0};
    std::atomic<std::uint64_t> faults_resolved{0};
    std::atomic<std::uint64_t> fault_evaluation_failures{0};
    std::atomic<std::uint64_t> telemetry_stored{0};
    std::atomic<std::uint64_t> telemetry_rejected{0};
    std::atomic<std::uint64_t> telemetry_failures{0};
};

// Receives raw `samples` payloads, persists them through a single writer
// thread and acknowledges each (device, boot) after the transaction commits.
//
//   MQTT callback --submit()--> BoundedQueue --writer thread--> SQLite tx
//                                                   |
//                                    COMMIT ok ---> publish_ack()
//
// Nothing is acknowledged if the transaction fails; the device keeps the
// frames in its journal and retransmits them after its ack timeout.
class IngestionPipeline {
public:
    IngestionPipeline(IngestionConfig config, IAckPublisher& acks);
    ~IngestionPipeline();
    IngestionPipeline(const IngestionPipeline&) = delete;
    IngestionPipeline& operator=(const IngestionPipeline&) = delete;

    // Optional receiver of fault transitions; set before start().
    void set_fault_publisher(IFaultPublisher* publisher) { fault_publisher_ = publisher; }

    void start();
    // Stops accepting input, drains and commits what is queued, then joins.
    void stop();

    // Called from the MQTT callback thread. Returns false if the queue is
    // full (the caller should let the MQTT client redeliver later).
    bool submit(std::string device_id_from_topic, std::vector<std::uint8_t> payload);

    // Same, for a device `health` or `status` JSON message. Telemetry shares
    // the writer thread but is never acknowledged to the device.
    bool submit(std::string device_id_from_topic, TopicKind kind,
                std::vector<std::uint8_t> payload);

    // Largest telemetry document accepted, in bytes.
    static constexpr std::size_t kMaxTelemetryBytes = 16 * 1024;

    const IngestionMetrics& metrics() const { return metrics_; }
    std::size_t queue_depth() const { return queue_.size(); }
    std::size_t queue_high_water() const { return queue_.high_water_mark(); }

private:
    struct Message {
        std::string device_id;
        std::vector<std::uint8_t> payload;
        std::int64_t received_at_us = 0;
        TopicKind kind = TopicKind::Samples;
    };

    void run();
    void process(std::vector<Message>& messages);
    void store_telemetry(const std::vector<Message>& messages);
    void evaluate_faults(const std::vector<std::pair<std::string, std::uint64_t>>& boots);
    void evaluate_pending_faults();
    void publish_fault_events(const std::vector<FaultEvent>& events);

    IngestionConfig config_;
    IAckPublisher& acks_;
    BoundedQueue<Message> queue_;
    std::unique_ptr<SqliteRepository> repository_;
    std::unique_ptr<FaultEngine> fault_engine_;
    IFaultPublisher* fault_publisher_ = nullptr;
    bool fault_retry_pending_ = false;
    std::thread writer_;
    std::atomic<bool> running_{false};
    IngestionMetrics metrics_;
};

}  // namespace thermolog::backend
