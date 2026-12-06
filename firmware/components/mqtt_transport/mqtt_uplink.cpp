#include "mqtt_uplink.hpp"

#include <cstring>

#include "esp_log.h"
#include "thermolog/protocol/ack.hpp"
#include "thermolog/protocol/topics.hpp"

namespace thermolog::fw {

namespace {

constexpr const char* kTag = "mqtt";
constexpr const char* kOnline = R"({"state":"online"})";
constexpr const char* kOffline = R"({"state":"offline","reason":"connection_lost"})";

}  // namespace

esp_err_t MqttUplink::start(const MqttUplinkConfig& config, DevicePipeline& pipeline) {
    pipeline_ = &pipeline;
    samples_topic_ = make_topic(config.device_id, TopicKind::Samples);
    ack_topic_ = make_topic(config.device_id, TopicKind::Ack);
    status_topic_ = make_topic(config.device_id, TopicKind::Status);
    health_topic_ = make_topic(config.device_id, TopicKind::Health);
    if (samples_topic_.empty()) {
        ESP_LOGE(kTag, "invalid device id '%s'", config.device_id.c_str());
        return ESP_ERR_INVALID_ARG;
    }

    esp_mqtt_client_config_t cfg = {};
    cfg.broker.address.uri = config.uri.c_str();
    cfg.credentials.client_id = config.device_id.c_str();
    if (!config.username.empty()) {
        cfg.credentials.username = config.username.c_str();
        cfg.credentials.authentication.password = config.password.c_str();
    }
    // Clean session: the journal, not the broker, holds undelivered data,
    // and acknowledgments are cumulative, so nothing is lost by not queueing.
    cfg.session.disable_clean_session = false;
    cfg.session.keepalive = 30;
    cfg.session.last_will.topic = status_topic_.c_str();
    cfg.session.last_will.msg = kOffline;
    cfg.session.last_will.msg_len = static_cast<int>(std::strlen(kOffline));
    cfg.session.last_will.qos = 1;
    cfg.session.last_will.retain = 1;
    cfg.network.reconnect_timeout_ms = 5000;
    cfg.buffer.size = 2048;
    cfg.buffer.out_size = 8192;  // A full 40-frame batch is ~5.4 KB.
    cfg.outbox.limit = static_cast<std::uint64_t>(config.outbox_limit_bytes);

    client_ = esp_mqtt_client_init(&cfg);
    if (client_ == nullptr) {
        return ESP_FAIL;
    }
    esp_mqtt_client_register_event(client_, MQTT_EVENT_ANY, &MqttUplink::on_event, this);
    return esp_mqtt_client_start(client_);
}

bool MqttUplink::publish_samples(const std::uint8_t* payload, std::size_t length) {
    if (!connected_.load()) {
        return false;
    }
    // enqueue never blocks on the network: -1 is an error, -2 a full outbox.
    const int id = esp_mqtt_client_enqueue(client_, samples_topic_.c_str(),
                                           reinterpret_cast<const char*>(payload),
                                           static_cast<int>(length), 1, 0, true);
    if (id < 0) {
        enqueue_refused_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    batches_enqueued_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool MqttUplink::publish_health(const std::string& json) {
    if (!connected_.load()) {
        return false;
    }
    return esp_mqtt_client_enqueue(client_, health_topic_.c_str(), json.data(),
                                   static_cast<int>(json.size()), 0, 0, true) >= 0;
}

void MqttUplink::on_event(void* arg, esp_event_base_t /*base*/, std::int32_t /*id*/, void* data) {
    static_cast<MqttUplink*>(arg)->handle(static_cast<esp_mqtt_event_handle_t>(data));
}

void MqttUplink::handle(esp_mqtt_event_handle_t event) {
    switch (event->event_id) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(kTag, "connected");
            esp_mqtt_client_subscribe_single(client_, ack_topic_.c_str(), 1);
            esp_mqtt_client_enqueue(client_, status_topic_.c_str(), kOnline,
                                    static_cast<int>(std::strlen(kOnline)), 1, 1, true);
            connects_.fetch_add(1, std::memory_order_relaxed);
            connected_.store(true);
            pipeline_->post_connection_state(true);
            break;
        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGW(kTag, "disconnected");
            if (connected_.exchange(false)) {
                disconnects_.fetch_add(1, std::memory_order_relaxed);
            }
            pipeline_->post_connection_state(false);
            break;
        case MQTT_EVENT_DATA: {
            // Acks are 28 bytes and always arrive in one piece.
            const bool is_ack =
                event->topic_len == static_cast<int>(ack_topic_.size()) &&
                std::memcmp(event->topic, ack_topic_.data(), ack_topic_.size()) == 0 &&
                event->current_data_offset == 0 && event->data_len == event->total_data_len;
            if (!is_ack) {
                break;
            }
            AckMessage ack;
            if (decode_ack(reinterpret_cast<const std::uint8_t*>(event->data),
                           static_cast<std::size_t>(event->data_len), ack) != DecodeError::None) {
                ack_decode_errors_.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            acks_received_.fetch_add(1, std::memory_order_relaxed);
            pipeline_->post_ack(ack);
            break;
        }
        case MQTT_EVENT_ERROR:
            ESP_LOGW(kTag, "error type %d", event->error_handle != nullptr
                                                ? static_cast<int>(event->error_handle->error_type)
                                                : -1);
            break;
        default:
            break;
    }
}

MqttUplinkStats MqttUplink::stats() const {
    MqttUplinkStats s;
    s.connects = connects_.load(std::memory_order_relaxed);
    s.disconnects = disconnects_.load(std::memory_order_relaxed);
    s.batches_enqueued = batches_enqueued_.load(std::memory_order_relaxed);
    s.enqueue_refused = enqueue_refused_.load(std::memory_order_relaxed);
    s.acks_received = acks_received_.load(std::memory_order_relaxed);
    s.ack_decode_errors = ack_decode_errors_.load(std::memory_order_relaxed);
    return s;
}

}  // namespace thermolog::fw
