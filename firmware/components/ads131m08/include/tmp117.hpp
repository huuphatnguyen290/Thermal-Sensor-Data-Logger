#pragma once

#include <cstdint>

#include "driver/i2c_master.h"
#include "esp_err.h"

namespace thermolog::fw {

// TMP117 cold-junction reference on the terminal block (+/-0.1 C typical).
class Tmp117 {
public:
    esp_err_t attach(int sda_pin, int scl_pin, std::uint8_t address);
    // Latest completed conversion; fails before the first one.
    esp_err_t read_celsius(double& celsius);

private:
    esp_err_t read_register(std::uint8_t reg, std::uint16_t& value);

    i2c_master_bus_handle_t bus_ = nullptr;
    i2c_master_dev_handle_t device_ = nullptr;
};

}  // namespace thermolog::fw
