#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "ads131m08_device.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "thermolog/acquisition/sensor_driver.hpp"
#include "thermolog/sensor/conversion_window.hpp"
#include "tmp117.hpp"

namespace thermolog::fw {

struct PhysicalDriverConfig {
    int pin_sclk, pin_mosi, pin_miso, pin_cs_a, pin_cs_b, pin_drdy, pin_sync_reset;
    int pin_sda, pin_scl;
    std::uint8_t tmp117_address = 0x48;
    int spi_hz = 8'000'000;
    double clkin_hz = 8'192'000.0;
    unsigned pga_gain = 16;
};

struct PhysicalDriverStats {
    std::uint32_t conversions = 0;      // DRDY events handled.
    std::uint32_t missed_drdy = 0;      // Gaps of more than 1.5 conversion periods.
    std::uint32_t crc_errors = 0;       // Frames failing the output CRC.
    std::uint32_t spi_errors = 0;
    std::uint32_t cold_junction_errors = 0;
};

// Sixteen Type K channels on two synchronised ADS131M08 (shared CLKIN and
// SYNC/RESET), cold junction from a TMP117 on the terminal block.
//
// The ADCs run continuously at OSR 16256 (~252 SPS). A DRDY interrupt wakes
// a reader task that pulls both frames into a ConversionWindow; each
// acquisition slot then averages the ~25 new conversions since the previous
// slot (shared conversion code). The acquisition period is therefore set by
// the hardware timer, and every reported value is built from new
// conversions only.
//
// Status: compiles against ESP-IDF; not yet validated on physical hardware.
class PhysicalThermocoupleDriver final : public ISensorDriver {
public:
    explicit PhysicalThermocoupleDriver(const PhysicalDriverConfig& config);

    bool initialize() override;
    bool read_frame(std::int64_t trigger_timestamp_us, DriverFrame& out) override;
    bool is_simulated() const override { return false; }
    const char* name() const override { return "ads131m08x2+tmp117"; }

    PhysicalDriverStats stats() const;
    TaskHandle_t reader_task() const { return reader_; }

private:
    static void drdy_isr(void* arg);
    static void reader_entry(void* arg);
    void reader_loop();
    esp_err_t configure(Ads131m08Device& adc);
    void pulse_sync();

    PhysicalDriverConfig config_;
    ThermocoupleFrontEnd front_end_;
    Ads131m08Device adc_a_;
    Ads131m08Device adc_b_;
    Tmp117 cold_junction_;
    TaskHandle_t reader_ = nullptr;
    volatile std::int64_t drdy_us_ = 0;
    std::int64_t last_drdy_us_ = 0;

    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    ConversionWindow window_;
    std::array<std::uint32_t, kChannelCount> conversion_counters_{};
    double last_cold_junction_c_ = 0.0;
    bool have_cold_junction_ = false;
    std::uint32_t cold_junction_failures_ = 0;

    std::atomic<std::uint32_t> conversions_{0};
    std::atomic<std::uint32_t> missed_drdy_{0};
    std::atomic<std::uint32_t> crc_errors_{0};
    std::atomic<std::uint32_t> spi_errors_{0};
    std::atomic<std::uint32_t> cold_junction_errors_{0};
};

}  // namespace thermolog::fw
