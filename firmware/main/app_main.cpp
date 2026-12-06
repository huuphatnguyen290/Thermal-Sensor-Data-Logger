// ThermoLog ESP32 firmware entry point.
//
// Tasks (priorities from high to low):
//   adc_reader   ADS131M08 data-ready -> ConversionWindow (physical driver only)
//   acquisition  hardware timer -> DevicePipeline::acquire (one frame / 100 ms)
//   storage      DevicePipeline::store (journal append + fsync)
//   uplink       Wi-Fi policy + DevicePipeline::poll_uplink (replay over MQTT)
//   monitor      health report every CONFIG_THERMOLOG_HEALTH_INTERVAL_S
//
// Acquisition never waits for storage or the network: frames pass through a
// bounded lock-free ring, and a full ring is reported as a gap, not hidden.

#include <cinttypes>
#include <cstdio>
#include <memory>
#include <string>

#include "acquisition_timer.hpp"
#include "bootloader_random.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "health_report.hpp"
#include "mqtt_uplink.hpp"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "storage.hpp"
#include "thermolog/device/device_pipeline.hpp"
#include "thermolog/protocol/identity.hpp"
#include "time_sync.hpp"
#include "wifi_manager.hpp"

#if CONFIG_THERMOLOG_DRIVER_ADS131M08
#include "physical_driver.hpp"
#else
#include "thermolog/sim/simulated_driver.hpp"
#include "thermolog/sim/thermal_model.hpp"
#endif

namespace {

using namespace thermolog;
using namespace thermolog::fw;

constexpr const char* kTag = "thermolog";
constexpr std::int64_t kPeriodUs = 100'000;  // 10 Hz

// Long-lived objects. Created once in app_main and never destroyed.
struct App {
    std::string device_id;
    std::uint64_t boot_id = 0;
    StorageInfo storage;
    SharedClock clock;
    CalibrationTable calibration;
    std::unique_ptr<ISensorDriver> driver;
#if CONFIG_THERMOLOG_DRIVER_ADS131M08
    PhysicalThermocoupleDriver* physical = nullptr;
#else
    std::unique_ptr<sim::ThermalModel> scene;
#endif
    std::unique_ptr<DevicePipeline> pipeline;
    AcquisitionTimer timer;
    WifiManager wifi;
    MqttUplink uplink;
    bool network_enabled = false;

    TaskHandle_t acquisition_task = nullptr;
    TaskHandle_t storage_task = nullptr;
    TaskHandle_t uplink_task = nullptr;
    TaskHandle_t monitor_task = nullptr;

    // Wake-up latency of the acquisition task relative to its deadline,
    // accumulated between health reports (acquisition task writes, monitor
    // reads; torn reads only affect one report).
    volatile std::int64_t wake_latency_max_us = 0;
    volatile std::int64_t wake_latency_sum_us = 0;
    volatile std::uint32_t wake_count = 0;
};

App* g_app = nullptr;

std::string resolve_device_id() {
    std::string id = CONFIG_THERMOLOG_DEVICE_ID;
    if (!id.empty()) {
        return id;
    }
    std::uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "tl-%02x%02x%02x", mac[3], mac[4], mac[5]);
    return buf;
}

std::uint64_t new_boot_id() {
    // Before Wi-Fi starts the RNG has no RF entropy source; enable the
    // bootloader entropy source while drawing the boot id.
    bootloader_random_enable();
    std::uint64_t id = 0;
    while (id == 0) {
        id = (static_cast<std::uint64_t>(esp_random()) << 32) | esp_random();
    }
    bootloader_random_disable();
    return id;
}

[[noreturn]] void restart_after(const char* reason) {
    ESP_LOGE(kTag, "%s; restarting in 10 s", reason);
    vTaskDelay(pdMS_TO_TICKS(10'000));
    esp_restart();
}

void acquisition_loop(void*) {
    App& app = *g_app;
    esp_task_wdt_add(nullptr);
    while (true) {
        // The timer ISR notifies once per period; 200 ms without one means
        // the timer stopped, which the watchdog and the gap records expose.
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
        const std::int64_t deadline = app.pipeline->next_deadline_us();
        const std::int64_t now = esp_timer_get_time();
        if (app.pipeline->acquire(now)) {
            const std::int64_t latency = now - deadline;
            if (latency > app.wake_latency_max_us) {
                app.wake_latency_max_us = latency;
            }
            app.wake_latency_sum_us = app.wake_latency_sum_us + latency;
            app.wake_count = app.wake_count + 1;
            xTaskNotifyGive(app.storage_task);
        }
        esp_task_wdt_reset();
    }
}

void storage_loop(void*) {
    App& app = *g_app;
    esp_task_wdt_add(nullptr);
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        app.pipeline->store();
        esp_task_wdt_reset();
    }
}

void uplink_loop(void*) {
    App& app = *g_app;
    esp_task_wdt_add(nullptr);
    while (true) {
        if (app.network_enabled) {
            app.wifi.poll();
            app.pipeline->poll_uplink(esp_timer_get_time(), app.uplink);
        }
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void monitor_loop(void*) {
    App& app = *g_app;
    const esp_app_desc_t* desc = esp_app_get_description();
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(CONFIG_THERMOLOG_HEALTH_INTERVAL_S * 1000));
        HealthInputs in;
        in.device_id = app.device_id.c_str();
        in.boot_id = app.boot_id;
        in.simulated = app.driver->is_simulated();
        in.driver = app.driver->name();
        in.firmware_version = desc->version;
        const auto now_utc = app.clock.to_utc(esp_timer_get_time());
        in.utc_us = now_utc.utc_us;
        in.clock_synchronized = app.clock.synchronized();
        in.clock_drift_ppm = app.clock.drift_ppm();
        in.pipeline = app.pipeline->stats();
        in.timer_alarms = app.timer.alarms();
        const std::uint32_t wakes = app.wake_count;
        in.max_wake_latency_us = app.wake_latency_max_us;
        in.mean_wake_latency_us = wakes > 0 ? app.wake_latency_sum_us / wakes : 0;
        app.wake_latency_max_us = 0;
        app.wake_latency_sum_us = 0;
        app.wake_count = 0;
#if CONFIG_THERMOLOG_DRIVER_ADS131M08
        const PhysicalDriverStats adc = app.physical->stats();
        in.adc_present = true;
        in.adc_conversions = adc.conversions;
        in.adc_missed_drdy = adc.missed_drdy;
        in.adc_crc_errors = adc.crc_errors;
        in.adc_spi_errors = adc.spi_errors;
        in.cold_junction_errors = adc.cold_junction_errors;
#endif
        storage_usage(app.storage);
        in.storage_medium = app.storage.medium;
        in.storage_free_bytes = app.storage.free_bytes;
        const auto wifi = app.wifi.stats();
        in.wifi_connected = app.wifi.connected();
        in.wifi_rssi = app.wifi.rssi();
        in.wifi_attempts = wifi.attempts;
        in.wifi_disconnects = wifi.disconnects;
        const MqttUplinkStats mqtt = app.uplink.stats();
        in.mqtt_connected = app.uplink.connected();
        in.mqtt_connects = mqtt.connects;
        in.mqtt_disconnects = mqtt.disconnects;
        in.mqtt_enqueue_refused = mqtt.enqueue_refused;
        in.mqtt_ack_decode_errors = mqtt.ack_decode_errors;
        const struct {
            const char* name;
            TaskHandle_t handle;
        } tasks[] = {{"acquisition", app.acquisition_task},
                     {"storage", app.storage_task},
                     {"uplink", app.uplink_task},
                     {"monitor", app.monitor_task}};
        for (const auto& t : tasks) {
            if (t.handle != nullptr) {
                in.tasks[in.task_count++] = {
                    t.name,
                    static_cast<std::uint32_t>(uxTaskGetStackHighWaterMark(t.handle))};
            }
        }
        const std::string json = build_health_json(in);
        ESP_LOGI(kTag, "health: slots=%" PRIu64 " skipped=%" PRIu64 " pending=%" PRIu64
                       " heap=%u mqtt=%d",
                 in.pipeline.slots_acquired, in.pipeline.slots_skipped,
                 in.pipeline.pending.pending_sequences,
                 static_cast<unsigned>(esp_get_free_heap_size()), in.mqtt_connected ? 1 : 0);
        app.uplink.publish_health(json);
    }
}

std::unique_ptr<ISensorDriver> make_driver(App& app) {
#if CONFIG_THERMOLOG_DRIVER_ADS131M08
    PhysicalDriverConfig c;
    c.pin_sclk = CONFIG_THERMOLOG_PIN_ADC_SCLK;
    c.pin_mosi = CONFIG_THERMOLOG_PIN_ADC_MOSI;
    c.pin_miso = CONFIG_THERMOLOG_PIN_ADC_MISO;
    c.pin_cs_a = CONFIG_THERMOLOG_PIN_ADC_CS_A;
    c.pin_cs_b = CONFIG_THERMOLOG_PIN_ADC_CS_B;
    c.pin_drdy = CONFIG_THERMOLOG_PIN_ADC_DRDY;
    c.pin_sync_reset = CONFIG_THERMOLOG_PIN_ADC_SYNC_RESET;
    c.pin_sda = CONFIG_THERMOLOG_PIN_I2C_SDA;
    c.pin_scl = CONFIG_THERMOLOG_PIN_I2C_SCL;
    c.tmp117_address = CONFIG_THERMOLOG_TMP117_ADDRESS;
    c.spi_hz = CONFIG_THERMOLOG_ADC_SPI_HZ;
    c.clkin_hz = CONFIG_THERMOLOG_ADC_CLKIN_HZ;
    c.pga_gain = CONFIG_THERMOLOG_ADC_GAIN;
    auto driver = std::make_unique<PhysicalThermocoupleDriver>(c);
    app.physical = driver.get();
    return driver;
#else
    sim::ThermalModelConfig scene;
    scene.seed = app.boot_id;
    scene.cycle_amplitude_celsius = 0.5;
    app.scene = std::make_unique<sim::ThermalModel>(scene);
    sim::SimulatedDriverConfig c;
    c.time_origin_us = esp_timer_get_time();
    return std::make_unique<sim::SimulatedThermocoupleDriver>(*app.scene, c);
#endif
}

}  // namespace

extern "C" void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    static App app;
    g_app = &app;
    app.device_id = resolve_device_id();
    app.boot_id = new_boot_id();
    if (!is_valid_device_id(app.device_id)) {
        restart_after("invalid device id");
    }
    char boot[kBootIdTextLength + 1];
    format_boot_id(app.boot_id, boot);
    ESP_LOGI(kTag, "device %s boot %s", app.device_id.c_str(), boot);

    if (mount_journal_storage(app.storage) != ESP_OK) {
        restart_after("journal storage unavailable");
    }
    app.driver = make_driver(app);

    DevicePipelineConfig config;
    config.device_id = app.device_id;
    config.boot_id = app.boot_id;
    config.period_us = kPeriodUs;
    config.start_us = esp_timer_get_time() + 2 * kPeriodUs;
    config.late_tolerance_us = 20'000;
    config.journal.root = app.storage.journal_root;
    config.journal.capacity_bytes =
        static_cast<std::uint64_t>(CONFIG_THERMOLOG_JOURNAL_CAPACITY_KB) * 1024;
    config.journal.segment_max_bytes = 256 * 1024;
    config.replay.max_records_per_batch = 40;  // Fits the 8 KB MQTT out buffer.
    app.pipeline =
        std::make_unique<DevicePipeline>(config, *app.driver, app.calibration, &app.clock);
    std::string error;
    if (!app.pipeline->open(error)) {
        ESP_LOGE(kTag, "%s", error.c_str());
        restart_after("pipeline did not open");
    }

    // Network: optional. Without credentials the device keeps journaling and
    // uploads everything once it is configured and connected.
    const char* ssid = CONFIG_THERMOLOG_WIFI_SSID;
    if (ssid[0] != '\0') {
        app.wifi.start(ssid, CONFIG_THERMOLOG_WIFI_PASSWORD);
        start_time_sync(app.clock, CONFIG_THERMOLOG_SNTP_SERVER,
                        static_cast<std::uint32_t>(CONFIG_THERMOLOG_SNTP_UNCERTAINTY_MS) * 1000);
        MqttUplinkConfig mqtt;
        mqtt.uri = CONFIG_THERMOLOG_MQTT_URI;
        mqtt.device_id = app.device_id;
        mqtt.username = CONFIG_THERMOLOG_MQTT_USERNAME;
        mqtt.password = CONFIG_THERMOLOG_MQTT_PASSWORD;
        app.network_enabled = app.uplink.start(mqtt, *app.pipeline) == ESP_OK;
    } else {
        ESP_LOGW(kTag, "no Wi-Fi SSID configured: journaling offline only");
    }

    // Core 1: acquisition (and the ADC reader); core 0: Wi-Fi/lwIP, storage,
    // uplink and monitoring, so network bursts do not share a core with the
    // time-critical path.
    xTaskCreatePinnedToCore(&storage_loop, "storage", 8192, nullptr, 10, &app.storage_task, 0);
    xTaskCreatePinnedToCore(&uplink_loop, "uplink", 8192, nullptr, 8, &app.uplink_task, 0);
    xTaskCreatePinnedToCore(&monitor_loop, "monitor", 6144, nullptr, 3, &app.monitor_task, 0);
    xTaskCreatePinnedToCore(&acquisition_loop, "acquisition", 6144, nullptr,
                            configMAX_PRIORITIES - 3, &app.acquisition_task, 1);
    ESP_ERROR_CHECK(app.timer.start(app.acquisition_task, static_cast<std::uint32_t>(kPeriodUs)));
    ESP_LOGI(kTag, "acquisition started with driver %s", app.driver->name());
}
