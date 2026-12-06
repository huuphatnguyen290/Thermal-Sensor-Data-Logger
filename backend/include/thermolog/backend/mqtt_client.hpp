#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "thermolog/uplink/connection_manager.hpp"

namespace thermolog::backend {

struct MqttWill {
    std::string topic;
    std::string payload;
    int qos = 1;
    bool retained = true;
};

struct MqttOptions {
    std::string server_uri = "tcp://localhost:1883";
    std::string client_id;
    // false: persistent session, the broker queues QoS 1 messages for this
    // client while it is offline (used by the ingestion service).
    bool clean_session = true;
    int keepalive_seconds = 30;
    int connect_timeout_seconds = 10;
    int max_inflight = 64;
    std::string username;
    std::string password;
    std::string ca_file;  // Enables TLS verification when set (ssl:// URIs).
    std::optional<MqttWill> will;
    // Retained message published on every successful connect (e.g. "online"),
    // the counterpart of the will.
    std::optional<MqttWill> birth;
    ConnectionManager::Config reconnect;
};

// Thin RAII wrapper over the Eclipse Paho MQTT C asynchronous client.
//
// Reconnection is driven by ConnectionManager (exponential backoff with
// jitter) from a small maintenance thread; subscriptions are re-issued after
// every connect. Callbacks run on Paho's internal thread and must return
// quickly.
class MqttClient {
public:
    // Return false to ask Paho to redeliver the message later (back-pressure).
    using MessageHandler =
        std::function<bool(const std::string& topic, const std::uint8_t* data, std::size_t length)>;
    using ConnectionHandler = std::function<void(bool connected)>;

    explicit MqttClient(MqttOptions options);
    ~MqttClient();
    MqttClient(const MqttClient&) = delete;
    MqttClient& operator=(const MqttClient&) = delete;

    void set_message_handler(MessageHandler handler);
    void set_connection_handler(ConnectionHandler handler);
    void add_subscription(const std::string& topic_filter, int qos);

    // Starts connecting in the background.
    void start();
    // Disconnects and stops reconnecting.
    void stop();

    // Queues a publication. Returns false if the client is not connected or
    // Paho refused it (e.g. too many messages in flight).
    bool publish(const std::string& topic, const std::uint8_t* data, std::size_t length, int qos,
                 bool retained);

    bool connected() const { return connected_.load(); }
    ConnectionManager::Stats connection_stats() const;

    // Paho callback entry points (public so the C trampolines can reach them).
    void on_connect_success();
    void on_connect_failure(const char* message);
    void on_connection_lost(const char* cause);
    int on_message(char* topic, int topic_length, void* message);

private:
    void maintenance_loop();
    void begin_connect();
    void create_handle();
    void destroy_handle();

    MqttOptions options_;
    // MQTTAsync. Recreated after a lost connection: Paho keeps per-session
    // packet state in the handle, and replaying it into a broker that has
    // lost the session (no persistence, session present = 0) can get the
    // client disconnected for a protocol error on every attempt.
    void* client_ = nullptr;
    std::shared_mutex handle_mutex_;  // Exclusive only while swapping client_.
    std::atomic<bool> handle_stale_{false};
    MessageHandler message_handler_;
    ConnectionHandler connection_handler_;
    std::vector<std::pair<std::string, int>> subscriptions_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    ConnectionManager manager_;
    std::atomic<bool> connected_{false};
    bool running_ = false;
    std::thread maintenance_;
};

std::int64_t steady_now_us();

}  // namespace thermolog::backend
