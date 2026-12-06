// thermolog-virtual-device: a simulated 16-channel ThermoLog device.
//
// Runs the shared device pipeline (deadline scheduler, frame assembler,
// level-1 ring, persistent journal, replay manager) against a simulated
// thermocouple driver and publishes over MQTT exactly like the firmware.
// Every frame is flagged as simulated; in accelerated mode frames are also
// flagged kAcceleratedTime because their timestamps are synthetic.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#include "thermolog/backend/log.hpp"
#include "thermolog/backend/mqtt_client.hpp"
#include "thermolog/protocol/identity.hpp"
#include "thermolog/protocol/topics.hpp"
#include "thermolog/sim/fault_injection.hpp"
#include "thermolog/sim/scene_config.hpp"
#include "thermolog/sim/simulated_driver.hpp"
#include "thermolog/sim/virtual_device.hpp"

namespace {

using namespace thermolog;
using namespace thermolog::sim;
using backend::log_error;
using backend::log_info;
using backend::log_warn;
using backend::MqttClient;
using backend::MqttOptions;

std::atomic<bool> g_stop{false};
void handle_signal(int /*signal*/) {
    g_stop.store(true);
}

std::string env_or(const char* name, const std::string& fallback) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' ? std::string(value) : fallback;
}

struct Options {
    std::string device_id = "sim-001";
    std::string broker = "tcp://localhost:1883";
    std::string scene_path;
    std::string faults_path;
    std::string calibration_path;
    std::string spool = "spool";
    std::uint64_t capacity_mb = 256;
    std::uint64_t boot_id = 0;
    double duration_s = 0.0;  // 0: run until stopped.
    bool accelerated = false;
    double speed = 0.0;  // Accelerated: multiple of real time; 0 = as fast as possible.
    double drain_timeout_s = 0.0;
    double health_interval_s = 10.0;
    std::size_t batch_records = 50;
    std::uint32_t batches_per_second = 10;
    std::string summary_path;
};

void usage() {
    std::cerr << "usage: thermolog-virtual-device [options]\n"
                 "  --device-id ID           device identifier (default sim-001)\n"
                 "  --broker URI             MQTT broker (default tcp://localhost:1883)\n"
                 "  --scene FILE             thermal scene JSON (configs/simulator.example.json)\n"
                 "  --calibration FILE       per-channel calibration JSON\n"
                 "  --spool DIR              persistent journal directory (default ./spool)\n"
                 "  --capacity-mb N          journal capacity (default 256)\n"
                 "  --boot-id HEX16          fixed boot id (default: random per start)\n"
                 "  --duration S             stop acquiring after S seconds of device time\n"
                 "  --mode realtime|accelerated\n"
                 "  --speed X                accelerated: X times real time (0 = unpaced)\n"
                 "  --drain-timeout S        after acquisition stops, wait up to S seconds\n"
                 "                           for the backlog to be acknowledged\n"
                 "  --batch N                records per MQTT batch (default 50)\n"
                 "  --rate N                 batches per second limit (default 10)\n"
                 "  --health-interval S      health publication period (default 10)\n"
                 "  --summary FILE           write a JSON run summary on exit\n"
                 "Environment: THERMOLOG_BROKER, THERMOLOG_DEVICE_ID, THERMOLOG_MQTT_USERNAME,\n"
                 "             THERMOLOG_MQTT_PASSWORD, THERMOLOG_MQTT_CA_FILE\n";
}

bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                throw std::invalid_argument("missing value for " + arg);
            }
            return argv[++i];
        };
        if (arg == "--device-id") {
            o.device_id = value();
        } else if (arg == "--broker") {
            o.broker = value();
        } else if (arg == "--scene") {
            o.scene_path = value();
        } else if (arg == "--calibration") {
            o.calibration_path = value();
        } else if (arg == "--faults") {
            o.faults_path = value();
        } else if (arg == "--spool") {
            o.spool = value();
        } else if (arg == "--capacity-mb") {
            o.capacity_mb = std::stoull(value());
        } else if (arg == "--boot-id") {
            if (!parse_boot_id(value(), o.boot_id) || o.boot_id == 0) {
                throw std::invalid_argument("--boot-id must be 16 hex digits, not all zero");
            }
        } else if (arg == "--duration") {
            o.duration_s = std::stod(value());
        } else if (arg == "--mode") {
            const std::string mode = value();
            if (mode != "realtime" && mode != "accelerated") {
                throw std::invalid_argument("--mode must be realtime or accelerated");
            }
            o.accelerated = mode == "accelerated";
        } else if (arg == "--speed") {
            o.speed = std::stod(value());
        } else if (arg == "--drain-timeout") {
            o.drain_timeout_s = std::stod(value());
        } else if (arg == "--batch") {
            o.batch_records = std::stoul(value());
        } else if (arg == "--rate") {
            o.batches_per_second = static_cast<std::uint32_t>(std::stoul(value()));
        } else if (arg == "--health-interval") {
            o.health_interval_s = std::stod(value());
        } else if (arg == "--summary") {
            o.summary_path = value();
        } else if (arg == "--help" || arg == "-h") {
            usage();
            std::exit(0);
        } else {
            throw std::invalid_argument("unknown option " + arg);
        }
    }
    if (!is_valid_device_id(o.device_id)) {
        throw std::invalid_argument("invalid device id: " + o.device_id);
    }
    return true;
}

bool load_json_file(const std::string& path, JsonValue& out, std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream text;
    text << in.rdbuf();
    JsonParseError parse_error;
    out = parse_json(text.str(), parse_error);
    if (parse_error.failed) {
        error =
            path + ": " + parse_error.message + " at offset " + std::to_string(parse_error.offset);
        return false;
    }
    return true;
}

std::int64_t wall_now_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}

class MqttSampleTransport final : public ISampleTransport {
public:
    MqttSampleTransport(MqttClient& client, std::string topic)
        : client_(client), topic_(std::move(topic)) {}
    bool publish_samples(const std::uint8_t* payload, std::size_t length) override {
        return client_.publish(topic_, payload, length, 1, false);
    }

private:
    MqttClient& client_;
    std::string topic_;
};

std::string health_json(const VirtualDevice& device, const VirtualDeviceStats& s, bool accelerated,
                        bool mqtt_connected, const ConnectionManager::Stats& conn) {
    char boot[kBootIdTextLength + 1];
    format_boot_id(device.boot_id(), boot);
    std::ostringstream out;
    out << "{\"deviceId\":\"" << device.device_id() << "\",\"bootId\":\"" << boot << "\""
        << ",\"simulated\":true,\"accelerated\":" << (accelerated ? "true" : "false")
        << ",\"timestampUs\":" << wall_now_us()
        << ",\"acquisition\":{\"slots\":" << s.slots_acquired << ",\"skipped\":" << s.slots_skipped
        << ",\"late\":" << s.late_frames << ",\"lastSequence\":" << s.last_sequence
        << ",\"queueOverflows\":" << s.ring_overflows << ",\"queueHighWater\":" << s.ring_high_water
        << "},\"storage\":{\"capacityBytes\":" << s.journal.capacity_bytes
        << ",\"usedBytes\":" << s.journal.used_bytes << ",\"segments\":" << s.journal.segments
        << ",\"framesJournaled\":" << s.frames_journaled
        << ",\"framesRejected\":" << s.frames_rejected_by_journal
        << ",\"pendingSequences\":" << s.pending.pending_sequences
        << ",\"ioErrors\":" << s.journal.io_errors
        << "},\"uplink\":{\"connected\":" << (mqtt_connected ? "true" : "false")
        << ",\"connectAttempts\":" << conn.attempts << ",\"disconnects\":" << conn.disconnects
        << ",\"batchesPublished\":" << s.replay.batches_published
        << ",\"framesPublished\":" << s.replay.frames_published
        << ",\"republishedRecords\":" << s.replay.republished_records
        << ",\"ackTimeouts\":" << s.replay.ack_timeouts
        << ",\"lastAckLatencyUs\":" << s.replay.last_ack_latency_us
        << ",\"maxAckLatencyUs\":" << s.replay.max_ack_latency_us << "}}";
    return out.str();
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    opt.broker = env_or("THERMOLOG_BROKER", opt.broker);
    opt.device_id = env_or("THERMOLOG_DEVICE_ID", opt.device_id);
    try {
        parse_args(argc, argv, opt);
    } catch (const std::exception& e) {
        std::cerr << "thermolog-virtual-device: " << e.what() << "\n";
        usage();
        return 2;
    }

    ThermalModelConfig scene;
    std::string error;
    if (!opt.scene_path.empty()) {
        JsonValue doc;
        if (!load_json_file(opt.scene_path, doc, error) || !load_scene_config(doc, scene, error)) {
            log_error("scene_invalid", {{"error", error}});
            return 2;
        }
    }
    CalibrationTable calibration;
    if (!opt.calibration_path.empty()) {
        JsonValue doc;
        if (!load_json_file(opt.calibration_path, doc, error) ||
            !calibration.load_json(doc, error)) {
            log_error("calibration_invalid", {{"error", error}});
            return 2;
        }
    }

    const ThermalModel model(scene);
    FaultSchedule faults;
    if (!opt.faults_path.empty()) {
        JsonValue doc;
        if (!load_json_file(opt.faults_path, doc, error) || !faults.load_json(doc, error)) {
            log_error("fault_schedule_invalid", {{"error", error}});
            return 2;
        }
    }
    FaultInjectingDriver driver(model, faults);

    // Device monotonic clock: microseconds since this process started, like
    // esp_timer_get_time() counts from boot.
    const auto process_start = std::chrono::steady_clock::now();
    auto monotonic_us = [&] {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - process_start)
            .count();
    };
    // UTC comes from the host clock (assumed NTP-disciplined). In accelerated
    // mode the same offset maps the synthetic timeline, which then runs ahead
    // of the wall clock; those frames carry kAcceleratedTime.
    const LinearTimeMapper mapper(wall_now_us() - monotonic_us(), 1'000,
                                  ClockSyncStatus::SntpSynchronized);

    VirtualDeviceConfig config;
    config.device_id = opt.device_id;
    config.boot_id = opt.boot_id;
    config.accelerated = opt.accelerated;
    config.start_us = opt.accelerated ? 0 : monotonic_us() + config.period_us;
    config.journal.root = opt.spool;
    config.journal.capacity_bytes = opt.capacity_mb << 20U;
    config.replay.max_records_per_batch = opt.batch_records;
    config.replay.max_batches_per_second = opt.batches_per_second;
    VirtualDevice device(config, driver, calibration, &mapper);
    if (!device.open(error)) {
        log_error("device_open_failed", {{"error", error}, {"spool", opt.spool}});
        return 1;
    }
    char boot_text[kBootIdTextLength + 1];
    format_boot_id(device.boot_id(), boot_text);

    MqttOptions mqtt;
    mqtt.server_uri = opt.broker;
    mqtt.client_id = "thermolog-dev-" + opt.device_id;
    mqtt.clean_session = true;  // Acks are cumulative; a missed one is superseded.
    mqtt.username = env_or("THERMOLOG_MQTT_USERNAME", "");
    mqtt.password = env_or("THERMOLOG_MQTT_PASSWORD", "");
    mqtt.ca_file = env_or("THERMOLOG_MQTT_CA_FILE", "");
    mqtt.max_inflight = 16;
    const std::string status_topic = make_topic(opt.device_id, TopicKind::Status);
    mqtt.will = backend::MqttWill{status_topic, R"({"state":"offline","reason":"connection_lost"})",
                                  1, true};
    mqtt.birth = backend::MqttWill{
        status_topic,
        std::string(R"({"state":"online","simulated":true,"bootId":")") + boot_text + "\"}", 1,
        true};
    MqttClient client(mqtt);
    client.set_message_handler(
        [&](const std::string& /*topic*/, const std::uint8_t* data, std::size_t length) {
            AckMessage ack;
            if (decode_ack(data, length, ack) == DecodeError::None) {
                device.post_ack(ack);
            } else {
                log_warn("ack_invalid", {{"bytes", static_cast<std::uint64_t>(length)}});
            }
            return true;
        });
    client.set_connection_handler([&](bool connected) { device.post_connection_state(connected); });
    client.add_subscription(make_topic(opt.device_id, TopicKind::Ack), 1);
    MqttSampleTransport transport(client, make_topic(opt.device_id, TopicKind::Samples));

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    client.start();
    log_info("virtual_device_started",
             {{"device_id", opt.device_id},
              {"boot_id", std::string(boot_text)},
              {"mode", opt.accelerated ? "accelerated" : "realtime"},
              {"broker", opt.broker},
              {"pending_from_previous_boots", device.journal().pending().pending_sequences}});

    const auto limit_slots = static_cast<std::uint64_t>(opt.duration_s * 10.0);
    std::atomic<bool> acquiring{true};
    std::thread acquisition;
    if (!opt.accelerated) {
        // Acquisition task: wakes at absolute deadlines on the monotonic clock.
        acquisition = std::thread([&] {
            while (!g_stop.load() && acquiring.load()) {
                const std::int64_t deadline = device.next_deadline_us();
                std::this_thread::sleep_until(process_start + std::chrono::microseconds(deadline));
                device.acquire(monotonic_us());
                if (limit_slots > 0 && device.stats().slots_acquired >= limit_slots) {
                    acquiring.store(false);
                }
            }
        });
    }

    std::uint64_t accel_slot = 0;
    bool network_up = true;
    const auto accel_start = std::chrono::steady_clock::now();
    auto next_health = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point drain_deadline{};
    bool draining = false;
    while (!g_stop.load()) {
        if (opt.accelerated && acquiring.load()) {
            // Acquire every slot that is due under the pacing factor.
            const double elapsed_s =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - accel_start)
                    .count();
            const auto due = opt.speed > 0.0
                                 ? static_cast<std::uint64_t>(elapsed_s * opt.speed * 10.0) + 1
                                 : accel_slot + 100;
            while (accel_slot < due && (limit_slots == 0 || accel_slot < limit_slots)) {
                device.acquire(static_cast<std::int64_t>(accel_slot) * config.period_us);
                ++accel_slot;
                if (accel_slot % 10 == 0) {
                    device.store();
                }
            }
            if (limit_slots > 0 && accel_slot >= limit_slots) {
                acquiring.store(false);
            }
        }
        device.store();
        // Scheduled network outages (device time): the client really
        // disconnects and frames spool in the journal until it reconnects.
        const std::int64_t device_now_us =
            opt.accelerated ? static_cast<std::int64_t>(accel_slot) * config.period_us
                            : monotonic_us() - config.start_us;
        const bool outage = faults.network_down_at(static_cast<double>(device_now_us) * 1e-6);
        if (outage && network_up) {
            network_up = false;
            client.stop();
            device.post_connection_state(false);
            log_warn("network_outage_started", {{"device_time_s", device_now_us / 1'000'000}});
        } else if (!outage && !network_up) {
            network_up = true;
            client.start();
            log_info("network_outage_ended", {{"device_time_s", device_now_us / 1'000'000}});
        }
        device.poll_uplink(monotonic_us(), transport);

        const auto now = std::chrono::steady_clock::now();
        if (!acquiring.load()) {
            if (!draining) {
                draining = true;
                drain_deadline = now + std::chrono::milliseconds(
                                           static_cast<std::int64_t>(opt.drain_timeout_s * 1000));
                log_info("acquisition_finished", {{"slots", device.stats().slots_acquired}});
            }
            if (!device.journal().pending().has_pending || now >= drain_deadline) {
                break;
            }
        }
        if (opt.health_interval_s > 0 && now >= next_health) {
            next_health = now + std::chrono::milliseconds(
                                    static_cast<std::int64_t>(opt.health_interval_s * 1000));
            const auto s = device.stats();
            const std::string health = health_json(device, s, opt.accelerated, client.connected(),
                                                   client.connection_stats());
            client.publish(make_topic(opt.device_id, TopicKind::Health),
                           reinterpret_cast<const std::uint8_t*>(health.data()), health.size(), 0,
                           false);
            log_info("device_health", {{"slots", s.slots_acquired},
                                       {"skipped", s.slots_skipped},
                                       {"pending", s.pending.pending_sequences},
                                       {"journal_used", s.journal.used_bytes},
                                       {"batches", s.replay.batches_published},
                                       {"republished", s.replay.republished_records},
                                       {"ack_timeouts", s.replay.ack_timeouts},
                                       {"connected", client.connected()}});
        }
        if (!opt.accelerated || opt.speed > 0.0 || !acquiring.load()) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(opt.accelerated && opt.speed > 0.0 ? 2 : 20));
        }
    }

    acquiring.store(false);
    if (acquisition.joinable()) {
        acquisition.join();
    }
    device.store();
    const auto s = device.stats();
    const bool drained = !s.pending.has_pending;
    const std::string summary =
        health_json(device, s, opt.accelerated, client.connected(), client.connection_stats());
    if (!opt.summary_path.empty()) {
        std::ofstream(opt.summary_path) << summary << "\n";
    }
    // A clean shutdown replaces the retained "online" status itself; the will
    // only covers connection loss.
    const std::string offline = R"({"state":"offline","reason":"shutdown"})";
    client.publish(status_topic, reinterpret_cast<const std::uint8_t*>(offline.data()),
                   offline.size(), 1, true);
    client.stop();
    log_info("virtual_device_stopped", {{"slots", s.slots_acquired},
                                        {"pending", s.pending.pending_sequences},
                                        {"drained", drained}});
    return draining && !drained ? 3 : 0;
}
