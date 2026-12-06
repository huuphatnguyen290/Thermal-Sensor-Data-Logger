#include "thermolog/backend/mqtt_client.hpp"

#include <MQTTAsync.h>

#include <chrono>
#include <random>
#include <stdexcept>

#include "thermolog/backend/log.hpp"

namespace thermolog::backend {

std::int64_t steady_now_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

namespace {

MqttClient* self(void* context) { return static_cast<MqttClient*>(context); }

void on_connected_cb(void* context, char* /*cause*/) { self(context)->on_connect_success(); }

void on_connect_failure_cb(void* context, MQTTAsync_failureData* response) {
    self(context)->on_connect_failure(response != nullptr && response->message != nullptr
                                          ? response->message
                                          : "connect failed");
}

void on_connection_lost_cb(void* context, char* cause) {
    self(context)->on_connection_lost(cause != nullptr ? cause : "connection lost");
}

int on_message_cb(void* context, char* topic, int topic_length, MQTTAsync_message* message) {
    return self(context)->on_message(topic, topic_length, message);
}

std::uint64_t random_seed() {
    std::random_device rd;
    return (static_cast<std::uint64_t>(rd()) << 32) ^ rd();
}

}  // namespace

MqttClient::MqttClient(MqttOptions options)
    : options_(std::move(options)), manager_(options_.reconnect, random_seed()) {
    create_handle();
}

MqttClient::~MqttClient() {
    stop();
    destroy_handle();
}

void MqttClient::create_handle() {
    MQTTAsync handle = nullptr;
    const int rc = MQTTAsync_create(&handle, options_.server_uri.c_str(), options_.client_id.c_str(),
                                    MQTTCLIENT_PERSISTENCE_NONE, nullptr);
    if (rc != MQTTASYNC_SUCCESS) {
        throw std::runtime_error("MQTTAsync_create failed: " + std::to_string(rc));
    }
    MQTTAsync_setCallbacks(handle, this, on_connection_lost_cb, on_message_cb, nullptr);
    MQTTAsync_setConnected(handle, this, on_connected_cb);
    client_ = handle;
}

void MqttClient::destroy_handle() {
    if (client_ != nullptr) {
        auto handle = static_cast<MQTTAsync>(client_);
        MQTTAsync_destroy(&handle);
        client_ = nullptr;
    }
}

void MqttClient::set_message_handler(MessageHandler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    message_handler_ = std::move(handler);
}

void MqttClient::set_connection_handler(ConnectionHandler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    connection_handler_ = std::move(handler);
}

void MqttClient::add_subscription(const std::string& topic_filter, int qos) {
    std::lock_guard<std::mutex> lock(mutex_);
    subscriptions_.emplace_back(topic_filter, qos);
}

void MqttClient::start() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_) {
            return;
        }
        running_ = true;
        manager_.enable(steady_now_us());
    }
    maintenance_ = std::thread([this] { maintenance_loop(); });
}

void MqttClient::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        running_ = false;
        manager_.disable(steady_now_us());
    }
    cv_.notify_all();
    if (maintenance_.joinable()) {
        maintenance_.join();
    }
    std::shared_lock<std::shared_mutex> handle_lock(handle_mutex_);
    auto handle = static_cast<MQTTAsync>(client_);
    if (handle != nullptr && MQTTAsync_isConnected(handle)) {
        MQTTAsync_disconnectOptions opts = MQTTAsync_disconnectOptions_initializer;
        opts.timeout = 2000;
        MQTTAsync_disconnect(handle, &opts);
        for (int i = 0; i < 40 && MQTTAsync_isConnected(handle); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    connected_.store(false);
}

void MqttClient::maintenance_loop() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (running_) {
        const auto action = manager_.poll(steady_now_us());
        if (action == ConnectionManager::Action::StartConnect) {
            lock.unlock();
            if (handle_stale_.exchange(false)) {
                // Only this thread swaps the handle, and only while disconnected,
                // so no connect or subscribe can be using it.
                std::unique_lock<std::shared_mutex> handle_lock(handle_mutex_);
                destroy_handle();
                try {
                    create_handle();
                } catch (const std::exception& e) {
                    // client_ stays null: the connect below fails and is retried.
                    handle_stale_.store(true);
                    log_error("mqtt_handle_create_failed", {{"error", e.what()}});
                }
            }
            begin_connect();
            lock.lock();
        }
        cv_.wait_for(lock, std::chrono::milliseconds(100));
    }
}

void MqttClient::begin_connect() {
    MQTTAsync_connectOptions opts = MQTTAsync_connectOptions_initializer;
    opts.keepAliveInterval = options_.keepalive_seconds;
    opts.cleansession = options_.clean_session ? 1 : 0;
    opts.connectTimeout = options_.connect_timeout_seconds;
    opts.maxInflight = options_.max_inflight;
    opts.automaticReconnect = 0;  // ConnectionManager owns the retry policy.
    opts.context = this;
    opts.onFailure = on_connect_failure_cb;
    if (!options_.username.empty()) {
        opts.username = options_.username.c_str();
        opts.password = options_.password.c_str();
    }
    MQTTAsync_willOptions will = MQTTAsync_willOptions_initializer;
    if (options_.will) {
        will.topicName = options_.will->topic.c_str();
        will.message = options_.will->payload.c_str();
        will.qos = options_.will->qos;
        will.retained = options_.will->retained ? 1 : 0;
        opts.will = &will;
    }
    MQTTAsync_SSLOptions ssl = MQTTAsync_SSLOptions_initializer;
    if (!options_.ca_file.empty()) {
        ssl.trustStore = options_.ca_file.c_str();
        ssl.enableServerCertAuth = 1;
        opts.ssl = &ssl;
    }
    std::shared_lock<std::shared_mutex> handle_lock(handle_mutex_);
    const int rc = MQTTAsync_connect(static_cast<MQTTAsync>(client_), &opts);
    handle_lock.unlock();
    if (rc != MQTTASYNC_SUCCESS) {
        on_connect_failure(("MQTTAsync_connect returned " + std::to_string(rc)).c_str());
    }
}

void MqttClient::on_connect_success() {
    std::vector<std::pair<std::string, int>> subscriptions;
    ConnectionHandler handler;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        manager_.on_connected(steady_now_us());
        subscriptions = subscriptions_;
        handler = connection_handler_;
    }
    connected_.store(true);
    {
        std::shared_lock<std::shared_mutex> handle_lock(handle_mutex_);
        auto handle = static_cast<MQTTAsync>(client_);
        for (const auto& [topic, qos] : subscriptions) {
            MQTTAsync_responseOptions opts = MQTTAsync_responseOptions_initializer;
            MQTTAsync_subscribe(handle, topic.c_str(), qos, &opts);
        }
    }
    if (options_.birth) {
        publish(options_.birth->topic,
                reinterpret_cast<const std::uint8_t*>(options_.birth->payload.data()),
                options_.birth->payload.size(), options_.birth->qos, options_.birth->retained);
    }
    log_info("mqtt_connected", {{"client_id", options_.client_id}, {"uri", options_.server_uri}});
    if (handler) {
        handler(true);
    }
}

void MqttClient::on_connect_failure(const char* message) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        manager_.on_attempt_failed(steady_now_us());
    }
    log_warn("mqtt_connect_failed", {{"client_id", options_.client_id}, {"error", message}});
}

void MqttClient::on_connection_lost(const char* cause) {
    connected_.store(false);
    handle_stale_.store(true);
    ConnectionHandler handler;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        manager_.on_disconnected(steady_now_us());
        handler = connection_handler_;
    }
    log_warn("mqtt_connection_lost", {{"client_id", options_.client_id}, {"cause", cause}});
    if (handler) {
        handler(false);
    }
}

int MqttClient::on_message(char* topic, int topic_length, void* raw_message) {
    auto* message = static_cast<MQTTAsync_message*>(raw_message);
    const std::string topic_name =
        topic_length > 0 ? std::string(topic, static_cast<std::size_t>(topic_length)) : std::string(topic);
    MessageHandler handler;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handler = message_handler_;
    }
    bool handled = true;
    if (handler) {
        handled = handler(topic_name, static_cast<const std::uint8_t*>(message->payload),
                          static_cast<std::size_t>(message->payloadlen));
    }
    if (!handled) {
        return 0;  // Paho keeps the message and redelivers it later.
    }
    MQTTAsync_freeMessage(&message);
    MQTTAsync_free(topic);
    return 1;
}

bool MqttClient::publish(const std::string& topic, const std::uint8_t* data, std::size_t length,
                         int qos, bool retained) {
    if (!connected_.load()) {
        return false;
    }
    MQTTAsync_message message = MQTTAsync_message_initializer;
    message.payload = const_cast<std::uint8_t*>(data);  // Paho copies the payload.
    message.payloadlen = static_cast<int>(length);
    message.qos = qos;
    message.retained = retained ? 1 : 0;
    MQTTAsync_responseOptions opts = MQTTAsync_responseOptions_initializer;
    // try_lock: a publish from a Paho callback must never wait on a handle
    // swap, which may itself wait for that callback thread to finish.
    std::shared_lock<std::shared_mutex> handle_lock(handle_mutex_, std::try_to_lock);
    if (!handle_lock.owns_lock() || client_ == nullptr) {
        return false;
    }
    return MQTTAsync_sendMessage(static_cast<MQTTAsync>(client_), topic.c_str(), &message, &opts) ==
           MQTTASYNC_SUCCESS;
}

ConnectionManager::Stats MqttClient::connection_stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return manager_.stats();
}

}  // namespace thermolog::backend
