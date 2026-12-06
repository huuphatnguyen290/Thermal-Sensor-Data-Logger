#include "physical_driver.hpp"

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

namespace thermolog::fw {

namespace {

constexpr const char* kTag = "tc_driver";
constexpr ads131m08::Osr kOsr = ads131m08::Osr::X16256;
constexpr int kReaderPriority = configMAX_PRIORITIES - 2;  // Above acquisition.

AdcScale scale_for(unsigned gain) {
    AdcScale s;
    s.bits = 24;
    s.reference_volts = 1.2;  // ADS131M08 internal reference.
    s.pga_gain = static_cast<double>(gain);
    return s;
}

}  // namespace

PhysicalThermocoupleDriver::PhysicalThermocoupleDriver(const PhysicalDriverConfig& config)
    : config_(config), window_(scale_for(config.pga_gain)) {
    front_end_.scale = scale_for(config.pga_gain);
    front_end_.open_circuit_pulls_high = true;
    front_end_.group_delay_us = ads131m08::group_delay_us(config.clkin_hz, kOsr);
    front_end_.drdy_latency_us = 50;
}

void PhysicalThermocoupleDriver::pulse_sync() {
    // A low pulse shorter than 2048 CLKIN periods (250 us at 8.192 MHz)
    // resynchronises both converters' digital filters without resetting.
    gpio_set_level(static_cast<gpio_num_t>(config_.pin_sync_reset), 0);
    esp_rom_delay_us(10);
    gpio_set_level(static_cast<gpio_num_t>(config_.pin_sync_reset), 1);
}

esp_err_t PhysicalThermocoupleDriver::configure(Ads131m08Device& adc) {
    std::uint16_t id = 0;
    esp_err_t err = adc.read_register(ads131m08::reg::kId, id);
    if (err != ESP_OK || !ads131m08::is_ads131m08_id(id)) {
        ESP_LOGE(kTag, "ADS131M08 not found (id 0x%04x, %s)", id, esp_err_to_name(err));
        return err != ESP_OK ? err : ESP_ERR_NOT_FOUND;
    }
    std::uint8_t gain = 0;
    if (!ads131m08::gain_code(config_.pga_gain, gain)) {
        return ESP_ERR_INVALID_ARG;
    }
    const std::uint16_t gains = ads131m08::gain_register(gain);
    if ((err = adc.write_register(ads131m08::reg::kGain1, gains)) != ESP_OK ||
        (err = adc.write_register(ads131m08::reg::kGain2, gains)) != ESP_OK) {
        return err;
    }
    return adc.write_register(
        ads131m08::reg::kClock,
        ads131m08::clock_register(0xFF, kOsr, ads131m08::PowerMode::HighResolution));
}

bool PhysicalThermocoupleDriver::initialize() {
    spi_bus_config_t bus = {};
    bus.mosi_io_num = config_.pin_mosi;
    bus.miso_io_num = config_.pin_miso;
    bus.sclk_io_num = config_.pin_sclk;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = 64;
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_DISABLED) != ESP_OK ||
        adc_a_.attach(SPI2_HOST, config_.pin_cs_a, config_.spi_hz) != ESP_OK ||
        adc_b_.attach(SPI2_HOST, config_.pin_cs_b, config_.spi_hz) != ESP_OK) {
        ESP_LOGE(kTag, "SPI setup failed");
        return false;
    }

    gpio_config_t sync = {};
    sync.pin_bit_mask = 1ULL << config_.pin_sync_reset;
    sync.mode = GPIO_MODE_OUTPUT;
    gpio_config(&sync);
    // Hardware reset: hold SYNC/RESET low for more than 2048 CLKIN periods.
    gpio_set_level(static_cast<gpio_num_t>(config_.pin_sync_reset), 0);
    esp_rom_delay_us(1000);
    gpio_set_level(static_cast<gpio_num_t>(config_.pin_sync_reset), 1);
    esp_rom_delay_us(1000);

    if (configure(adc_a_) != ESP_OK || configure(adc_b_) != ESP_OK) {
        return false;
    }
    if (cold_junction_.attach(config_.pin_sda, config_.pin_scl, config_.tmp117_address) !=
        ESP_OK) {
        // Continue: channels report no data until the reference recovers.
        ESP_LOGE(kTag, "TMP117 cold-junction sensor not available");
    }

    if (xTaskCreatePinnedToCore(&reader_entry, "adc_reader", 4096, this, kReaderPriority,
                                &reader_, 1) != pdPASS) {
        return false;
    }
    gpio_config_t drdy = {};
    drdy.pin_bit_mask = 1ULL << config_.pin_drdy;
    drdy.mode = GPIO_MODE_INPUT;
    drdy.pull_up_en = GPIO_PULLUP_ENABLE;
    drdy.intr_type = GPIO_INTR_NEGEDGE;
    gpio_config(&drdy);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(static_cast<gpio_num_t>(config_.pin_drdy), &drdy_isr, this);
    // Align both converters' conversions after configuration.
    pulse_sync();
    ESP_LOGI(kTag, "two ADS131M08 at %.2f SPS, gain %u, group delay %.0f us",
             ads131m08::data_rate_hz(config_.clkin_hz, kOsr), config_.pga_gain,
             front_end_.group_delay_us);
    return true;
}

void IRAM_ATTR PhysicalThermocoupleDriver::drdy_isr(void* arg) {
    auto* self = static_cast<PhysicalThermocoupleDriver*>(arg);
    self->drdy_us_ = esp_timer_get_time();
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(self->reader_, &woken);
    portYIELD_FROM_ISR(woken);
}

void PhysicalThermocoupleDriver::reader_entry(void* arg) {
    static_cast<PhysicalThermocoupleDriver*>(arg)->reader_loop();
}

void PhysicalThermocoupleDriver::reader_loop() {
    const double period_us = 1e6 / ads131m08::data_rate_hz(config_.clkin_hz, kOsr);
    ads131m08::DataFrame a;
    ads131m08::DataFrame b;
    while (true) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)) == 0) {
            continue;  // No DRDY: frames will report no data, never stale values.
        }
        const std::int64_t t = drdy_us_;
        if (last_drdy_us_ != 0 && static_cast<double>(t - last_drdy_us_) > 1.5 * period_us) {
            missed_drdy_.fetch_add(1, std::memory_order_relaxed);
        }
        last_drdy_us_ = t;
        const bool ok_a = adc_a_.read_frame(a) == ESP_OK;
        const bool ok_b = adc_b_.read_frame(b) == ESP_OK;
        if (!ok_a || !ok_b) {
            spi_errors_.fetch_add(1, std::memory_order_relaxed);
        }
        if (!a.crc_ok || !b.crc_ok) {
            crc_errors_.fetch_add(1, std::memory_order_relaxed);
        }
        portENTER_CRITICAL(&lock_);
        window_.mark_conversion(t);
        window_.add(0, a.codes.data(), ads131m08::kChannels, ok_a && a.crc_ok, t);
        window_.add(8, b.codes.data(), ads131m08::kChannels, ok_b && b.crc_ok, t);
        portEXIT_CRITICAL(&lock_);
        conversions_.fetch_add(1, std::memory_order_relaxed);
    }
}

bool PhysicalThermocoupleDriver::read_frame(std::int64_t /*trigger_timestamp_us*/,
                                            DriverFrame& out) {
    portENTER_CRITICAL(&lock_);
    const ConversionWindow::Snapshot snapshot = window_.take();
    portEXIT_CRITICAL(&lock_);

    double cj = 0.0;
    if (cold_junction_.read_celsius(cj) == ESP_OK) {
        last_cold_junction_c_ = cj;
        have_cold_junction_ = true;
        cold_junction_failures_ = 0;
    } else {
        cold_junction_errors_.fetch_add(1, std::memory_order_relaxed);
        // The terminal block changes slowly: a few failed reads keep the
        // previous value, but after ~3 s without one the reference is
        // unknown and every channel reports no data.
        if (++cold_junction_failures_ > 30) {
            have_cold_junction_ = false;
        }
    }
    out.cold_junction_celsius = last_cold_junction_c_;
    out.cold_junction_valid = have_cold_junction_;
    out.channel_skew_us = 0;  // Simultaneous sampling, shared CLKIN and SYNC.
    convert_window(snapshot, front_end_, last_cold_junction_c_, have_cold_junction_,
                   conversion_counters_, out.channels, out.sample_timestamp_us,
                   out.sample_uncertainty_us);
    return true;
}

PhysicalDriverStats PhysicalThermocoupleDriver::stats() const {
    PhysicalDriverStats s;
    s.conversions = conversions_.load(std::memory_order_relaxed);
    s.missed_drdy = missed_drdy_.load(std::memory_order_relaxed);
    s.crc_errors = crc_errors_.load(std::memory_order_relaxed);
    s.spi_errors = spi_errors_.load(std::memory_order_relaxed);
    s.cold_junction_errors = cold_junction_errors_.load(std::memory_order_relaxed);
    return s;
}

}  // namespace thermolog::fw
