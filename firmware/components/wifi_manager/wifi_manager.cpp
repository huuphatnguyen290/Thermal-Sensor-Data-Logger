#include "wifi_manager.hpp"

#include <cstring>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"

namespace thermolog::fw {

namespace {

constexpr const char* kTag = "wifi";

ConnectionManager::Config wifi_policy() {
    ConnectionManager::Config c;
    c.initial_backoff_us = 1'000'000;
    c.max_backoff_us = 60'000'000;
    c.connect_timeout_us = 20'000'000;
    return c;
}

std::uint64_t seed() {
    return (static_cast<std::uint64_t>(esp_random()) << 32) | esp_random();
}

}  // namespace

WifiManager::WifiManager() : manager_(wifi_policy(), seed()) {
}

esp_err_t WifiManager::start(const char* ssid, const char* password) {
    ESP_ERROR_CHECK(esp_netif_init());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &on_event, this));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_event, this));

    wifi_config_t config = {};
    std::strncpy(reinterpret_cast<char*>(config.sta.ssid), ssid, sizeof(config.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char*>(config.sta.password), password,
                 sizeof(config.sta.password) - 1);
    config.sta.threshold.authmode = password[0] == '\0' ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    config.sta.pmf_cfg.capable = true;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    // Modem sleep adds latency to every MQTT exchange; the logger is mains
    // or USB powered.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());
    std::lock_guard<std::mutex> lock(mutex_);
    manager_.enable(esp_timer_get_time());
    return ESP_OK;
}

void WifiManager::poll() {
    ConnectionManager::Action action;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        action = manager_.poll(esp_timer_get_time());
    }
    if (action == ConnectionManager::Action::StartConnect) {
        ESP_LOGI(kTag, "connecting");
        esp_wifi_connect();
    } else if (action == ConnectionManager::Action::AbortAttempt) {
        ESP_LOGW(kTag, "connect attempt timed out");
        esp_wifi_disconnect();
    }
}

void WifiManager::on_event(void* arg, esp_event_base_t base, std::int32_t id, void* data) {
    auto* self = static_cast<WifiManager*>(arg);
    const std::int64_t now = esp_timer_get_time();
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const auto* got = static_cast<const ip_event_got_ip_t*>(data);
        ESP_LOGI(kTag, "got ip " IPSTR, IP2STR(&got->ip_info.ip));
        self->connected_.store(true);
        std::lock_guard<std::mutex> lock(self->mutex_);
        self->manager_.on_connected(now);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const auto* info = static_cast<const wifi_event_sta_disconnected_t*>(data);
        const bool was_connected = self->connected_.exchange(false);
        ESP_LOGW(kTag, "disconnected (reason %d)", info->reason);
        std::lock_guard<std::mutex> lock(self->mutex_);
        if (was_connected) {
            self->manager_.on_disconnected(now);
        } else {
            self->manager_.on_attempt_failed(now);
        }
    }
}

int WifiManager::rssi() const {
    wifi_ap_record_t ap = {};
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

ConnectionManager::Stats WifiManager::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return manager_.stats();
}

}  // namespace thermolog::fw
