#include "time_sync.hpp"

#include <sys/time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"

namespace thermolog::fw {

namespace {

constexpr const char* kTag = "time_sync";
SharedClock* g_clock = nullptr;
std::uint32_t g_uncertainty_us = 0;

void on_sntp_sync(struct timeval* tv) {
    // Taken as close to the update as the callback allows; the SNTP request
    // round trip is not visible here, hence the configured uncertainty.
    const std::int64_t monotonic = esp_timer_get_time();
    if (g_clock == nullptr || tv == nullptr) {
        return;
    }
    ClockSyncModel::Observation obs;
    obs.monotonic_us = monotonic;
    obs.utc_us = static_cast<std::int64_t>(tv->tv_sec) * 1'000'000 + tv->tv_usec;
    obs.uncertainty_us = g_uncertainty_us;
    obs.source = ClockSyncModel::Source::Sntp;
    const bool accepted = g_clock->observe(obs);
    ESP_LOGI(kTag, "sntp observation %s (drift %.1f ppm, %u observations)",
             accepted ? "accepted" : "rejected", g_clock->drift_ppm(),
             static_cast<unsigned>(g_clock->observations()));
}

}  // namespace

ITimeMapper::Mapping SharedClock::to_utc(std::int64_t monotonic_us) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return model_.to_utc(monotonic_us);
}

bool SharedClock::observe(const ClockSyncModel::Observation& observation) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool accepted = model_.observe(observation);
    if (accepted) {
        ++observations_;
    }
    return accepted;
}

bool SharedClock::synchronized() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return model_.synchronized();
}

double SharedClock::drift_ppm() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return model_.drift_ppm();
}

std::uint32_t SharedClock::observations() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return observations_;
}

void start_time_sync(SharedClock& clock, const char* server, std::uint32_t uncertainty_us) {
    g_clock = &clock;
    g_uncertainty_us = uncertainty_us;
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(server);
    config.sync_cb = on_sntp_sync;
    esp_netif_sntp_init(&config);
}

}  // namespace thermolog::fw
