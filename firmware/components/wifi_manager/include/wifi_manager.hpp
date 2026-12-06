#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

#include "thermolog/uplink/connection_manager.hpp"

#include "esp_event.h"

namespace thermolog::fw {

// Station-mode Wi-Fi with the shared reconnect policy (exponential backoff
// with jitter, attempt timeout) instead of ad-hoc retry loops. Call poll()
// periodically from one task; events arrive on the default event loop.
class WifiManager {
public:
    WifiManager();

    esp_err_t start(const char* ssid, const char* password);
    void poll();

    bool connected() const { return connected_.load(); }
    int rssi() const;
    ConnectionManager::Stats stats() const;

private:
    static void on_event(void* arg, esp_event_base_t base, std::int32_t id, void* data);

    mutable std::mutex mutex_;
    ConnectionManager manager_;
    std::atomic<bool> connected_{false};
};

}  // namespace thermolog::fw
