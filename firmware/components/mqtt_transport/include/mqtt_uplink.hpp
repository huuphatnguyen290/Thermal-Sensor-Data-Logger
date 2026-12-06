#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "thermolog/device/device_pipeline.hpp"
#include "thermolog/uplink/replay_manager.hpp"

#include "mqtt_client.h"

namespace thermolog::fw {

struct MqttUplinkConfig {
    std::string uri;
    std::string device_id;
    std::string username;
    std::string password;
    // Bytes the MQTT outbox may hold before publish_samples() refuses more.
    // Unsent data is safe in the journal, so a small outbox is fine.
    int outbox_limit_bytes = 48 * 1024;
};

struct MqttUplinkStats {
    std::uint32_t connects = 0;
    std::uint32_t disconnects = 0;
    std::uint32_t batches_enqueued = 0;
    std::uint32_t enqueue_refused = 0;
    std::uint32_t acks_received = 0;
    std::uint32_t ack_decode_errors = 0;
};

// esp-mqtt client for one device: publishes sample batches (QoS 1) on behalf
// of the shared ReplayManager, receives cumulative acknowledgments, and keeps
// the retained online/offline status (offline doubles as the last will).
//
// MQTT events run on the esp-mqtt task; they only post into the pipeline's
// thread-safe mailbox, which the uplink task drains in poll_uplink().
class MqttUplink final : public ISampleTransport {
public:
    esp_err_t start(const MqttUplinkConfig& config, DevicePipeline& pipeline);

    // ISampleTransport: non-blocking enqueue into the esp-mqtt outbox.
    bool publish_samples(const std::uint8_t* payload, std::size_t length) override;

    bool publish_health(const std::string& json);

    bool connected() const { return connected_.load(); }
    MqttUplinkStats stats() const;

private:
    static void on_event(void* arg, esp_event_base_t base, std::int32_t id, void* data);
    void handle(esp_mqtt_event_handle_t event);

    esp_mqtt_client_handle_t client_ = nullptr;
    DevicePipeline* pipeline_ = nullptr;
    std::string samples_topic_;
    std::string ack_topic_;
    std::string status_topic_;
    std::string health_topic_;
    std::atomic<bool> connected_{false};

    std::atomic<std::uint32_t> connects_{0};
    std::atomic<std::uint32_t> disconnects_{0};
    std::atomic<std::uint32_t> batches_enqueued_{0};
    std::atomic<std::uint32_t> enqueue_refused_{0};
    std::atomic<std::uint32_t> acks_received_{0};
    std::atomic<std::uint32_t> ack_decode_errors_{0};
};

}  // namespace thermolog::fw
