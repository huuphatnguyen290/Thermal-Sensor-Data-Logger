// thermolog-ingest: subscribes to device sample batches, persists them in
// SQLite and publishes application acknowledgments after each commit.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>

#include "thermolog/backend/ingestion_pipeline.hpp"
#include "thermolog/backend/log.hpp"
#include "thermolog/backend/mqtt_client.hpp"
#include "thermolog/protocol/topics.hpp"

namespace {

std::atomic<bool> g_stop{false};

void handle_signal(int /*signal*/) {
    g_stop.store(true);
}

std::string env_or(const char* name, const std::string& fallback) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' ? std::string(value) : fallback;
}

void usage() {
    std::cerr << "usage: thermolog-ingest [--db PATH] [--broker URI] [--client-id ID]\n"
                 "                        [--batch-window-ms N] [--max-batches-per-tx N]\n"
                 "                        [--log-level debug|info|warn|error]\n"
                 "Environment: THERMOLOG_DB, THERMOLOG_BROKER, THERMOLOG_MQTT_USERNAME,\n"
                 "             THERMOLOG_MQTT_PASSWORD, THERMOLOG_MQTT_CA_FILE\n";
}

class MqttAckPublisher final : public thermolog::backend::IAckPublisher {
public:
    explicit MqttAckPublisher(thermolog::backend::MqttClient& client) : client_(client) {}
    bool publish_ack(const std::string& device_id, const thermolog::AckMessage& ack) override {
        std::uint8_t buf[thermolog::kAckSize];
        const std::size_t n = thermolog::encode_ack(ack, buf, sizeof(buf));
        return n > 0 && client_.publish(thermolog::make_topic(device_id, thermolog::TopicKind::Ack),
                                        buf, n, 1, false);
    }

private:
    thermolog::backend::MqttClient& client_;
};

// Publishes fault transitions (JSON, QoS 1, not retained) for dashboards and
// alerting. The database remains the record of truth.
class MqttFaultPublisher final : public thermolog::backend::IFaultPublisher {
public:
    explicit MqttFaultPublisher(thermolog::backend::MqttClient& client) : client_(client) {}
    void publish_fault(const thermolog::backend::FaultEvent& event) override {
        const std::string payload = thermolog::backend::fault_event_json(event);
        client_.publish(thermolog::make_topic(event.device_id, thermolog::TopicKind::Faults),
                        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size(), 1,
                        false);
    }

private:
    thermolog::backend::MqttClient& client_;
};

bool load_fault_config(const std::string& path, thermolog::FaultDetectionConfig& config,
                       std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream text;
    text << in.rdbuf();
    thermolog::JsonParseError parse_error;
    const thermolog::JsonValue doc = thermolog::parse_json(text.str(), parse_error);
    if (parse_error.failed) {
        error = parse_error.message;
        return false;
    }
    return config.load_json(doc, error);
}

}  // namespace

int main(int argc, char** argv) {
    using namespace thermolog;
    using namespace thermolog::backend;

    IngestionConfig config;
    config.database_path = env_or("THERMOLOG_DB", "thermolog.db");
    MqttOptions mqtt;
    mqtt.server_uri = env_or("THERMOLOG_BROKER", "tcp://localhost:1883");
    mqtt.client_id = "thermolog-ingest";
    mqtt.clean_session = false;  // Broker queues batches while we are down.
    mqtt.username = env_or("THERMOLOG_MQTT_USERNAME", "");
    mqtt.password = env_or("THERMOLOG_MQTT_PASSWORD", "");
    mqtt.ca_file = env_or("THERMOLOG_MQTT_CA_FILE", "");

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--db") {
            config.database_path = value();
        } else if (arg == "--broker") {
            mqtt.server_uri = value();
        } else if (arg == "--client-id") {
            mqtt.client_id = value();
        } else if (arg == "--batch-window-ms") {
            config.gather_window = std::chrono::milliseconds(std::stoi(value()));
        } else if (arg == "--max-batches-per-tx") {
            config.max_messages_per_transaction = static_cast<std::size_t>(std::stoul(value()));
        } else if (arg == "--fault-config") {
            std::string error;
            const std::string path = value();
            if (!load_fault_config(path, config.faults.detection, error)) {
                log_error("fault_config_invalid", {{"path", path}, {"error", error}});
                return 2;
            }
        } else if (arg == "--no-fault-detection") {
            config.fault_detection = false;
        } else if (arg == "--log-level") {
            const std::string level = value();
            set_log_level(level == "debug"   ? LogLevel::Debug
                          : level == "warn"  ? LogLevel::Warn
                          : level == "error" ? LogLevel::Error
                                             : LogLevel::Info);
        } else {
            usage();
            return arg == "--help" || arg == "-h" ? 0 : 2;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    MqttClient client(mqtt);
    MqttAckPublisher acks(client);
    IngestionPipeline pipeline(config, acks);
    MqttFaultPublisher faults(client);
    pipeline.set_fault_publisher(&faults);
    try {
        pipeline.start();
    } catch (const std::exception& e) {
        log_error("startup_failed", {{"error", e.what()}, {"db", config.database_path}});
        return 1;
    }

    client.set_message_handler(
        [&](const std::string& topic, const std::uint8_t* data, std::size_t length) {
            std::string device_id;
            TopicKind kind = TopicKind::Samples;
            if (!parse_topic(topic, device_id, kind)) {
                return true;  // Not ours to persist; drop.
            }
            std::vector<std::uint8_t> payload(data, data + length);
            switch (kind) {
                case TopicKind::Samples:
                case TopicKind::Status:
                    // Returning false asks Paho to redeliver when the queue is full.
                    return pipeline.submit(std::move(device_id), kind, std::move(payload));
                case TopicKind::Health:
                    // QoS 0 snapshot: when the queue is full, the next one will do.
                    pipeline.submit(std::move(device_id), kind, std::move(payload));
                    return true;
                default:
                    return true;
            }
        });
    client.add_subscription(wildcard_topic(TopicKind::Samples), 1);
    client.add_subscription(wildcard_topic(TopicKind::Status), 1);
    client.add_subscription(wildcard_topic(TopicKind::Health), 0);
    client.start();
    log_info("ingest_started", {{"db", config.database_path}, {"broker", mqtt.server_uri}});

    auto last_report = std::chrono::steady_clock::now();
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (std::chrono::steady_clock::now() - last_report >= std::chrono::seconds(10)) {
            last_report = std::chrono::steady_clock::now();
            const auto& m = pipeline.metrics();
            log_info("ingest_metrics",
                     {{"messages", m.messages_received.load()},
                      {"queue_depth", static_cast<std::uint64_t>(pipeline.queue_depth())},
                      {"queue_high_water", static_cast<std::uint64_t>(pipeline.queue_high_water())},
                      {"transactions", m.transactions.load()},
                      {"tx_failures", m.transaction_failures.load()},
                      {"frames_inserted", m.frames_inserted.load()},
                      {"frames_duplicate", m.frames_duplicate.load()},
                      {"frames_conflicting", m.frames_conflicting.load()},
                      {"gaps", m.gaps_inserted.load()},
                      {"decode_errors", m.decode_errors.load()},
                      {"acks", m.acks_published.load()},
                      {"ack_failures", m.ack_publish_failures.load()},
                      {"last_tx_us", m.last_transaction_us.load()},
                      {"max_tx_us", m.max_transaction_us.load()},
                      {"frames_evaluated", m.frames_evaluated.load()},
                      {"faults_detected", m.faults_detected.load()},
                      {"faults_resolved", m.faults_resolved.load()},
                      {"fault_eval_failures", m.fault_evaluation_failures.load()},
                      {"telemetry_stored", m.telemetry_stored.load()},
                      {"telemetry_rejected", m.telemetry_rejected.load()},
                      {"mqtt_connected", client.connected()}});
        }
    }
    log_info("ingest_stopping");
    // Stop intake first, then drain and commit what was received; acks for
    // the final transaction go out before the MQTT session closes.
    client.set_message_handler(
        [](const std::string&, const std::uint8_t*, std::size_t) { return false; });
    pipeline.stop();
    client.stop();
    log_info("ingest_stopped");
    return 0;
}
