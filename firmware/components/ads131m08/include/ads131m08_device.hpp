#pragma once

#include <cstdint>

#include "thermolog/sensor/ads131m08.hpp"

#include "driver/spi_master.h"
#include "esp_err.h"

namespace thermolog::fw {

// One ADS131M08 on the SPI bus (mode 1, 24-bit words). Register access uses
// the full-duplex frame protocol: a command's response arrives in the next
// frame, so every command is followed by a NULL frame.
class Ads131m08Device {
public:
    esp_err_t attach(spi_host_device_t host, int cs_pin, int clock_hz);

    esp_err_t read_register(std::uint8_t address, std::uint16_t& value);
    esp_err_t write_register(std::uint8_t address, std::uint16_t value);

    // Reads one conversion frame (status + 8 channels + CRC).
    esp_err_t read_frame(ads131m08::DataFrame& frame);

private:
    esp_err_t transfer(const std::uint8_t* tx, std::uint8_t* rx);

    spi_device_handle_t device_ = nullptr;
};

}  // namespace thermolog::fw
