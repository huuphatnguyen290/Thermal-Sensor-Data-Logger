#pragma once

#include <cstdint>
#include <string>

#include "thermolog/device/device_pipeline.hpp"

namespace thermolog::fw {

struct TaskWatermark {
    const char* name;
    std::uint32_t free_stack_bytes;
};

// Everything the monitoring task reports. Field names under "acquisition",
// "storage" and "uplink" match the simulator's health report, so the backend
// and API treat physical and simulated devices alike.
struct HealthInputs {
    const char* device_id = "";
    std::uint64_t boot_id = 0;
    bool simulated = false;
    const char* driver = "";
    const char* firmware_version = "";
    std::int64_t utc_us = 0;  // kUtcUnknown before the first SNTP sync.
    bool clock_synchronized = false;
    double clock_drift_ppm = 0.0;

    DevicePipelineStats pipeline;
    std::uint32_t timer_alarms = 0;
    std::int64_t max_wake_latency_us = 0;   // Since the previous report.
    std::int64_t mean_wake_latency_us = 0;

    bool adc_present = false;
    std::uint32_t adc_conversions = 0;
    std::uint32_t adc_missed_drdy = 0;
    std::uint32_t adc_crc_errors = 0;
    std::uint32_t adc_spi_errors = 0;
    std::uint32_t cold_junction_errors = 0;

    const char* storage_medium = "";
    std::uint64_t storage_free_bytes = 0;

    bool wifi_connected = false;
    int wifi_rssi = 0;
    std::uint64_t wifi_attempts = 0;
    std::uint64_t wifi_disconnects = 0;
    bool mqtt_connected = false;
    std::uint32_t mqtt_connects = 0;
    std::uint32_t mqtt_disconnects = 0;
    std::uint32_t mqtt_enqueue_refused = 0;
    std::uint32_t mqtt_ack_decode_errors = 0;

    TaskWatermark tasks[6] = {};
    std::size_t task_count = 0;
};

std::string build_health_json(const HealthInputs& in);

}  // namespace thermolog::fw
