#include "tmp117.hpp"

#include "thermolog/sensor/ads131m08.hpp"

#include "esp_check.h"

namespace thermolog::fw {

namespace {
constexpr const char* kTag = "tmp117";
constexpr int kTimeoutMs = 10;
}  // namespace

esp_err_t Tmp117::attach(int sda_pin, int scl_pin, std::uint8_t address) {
    i2c_master_bus_config_t bus = {};
    bus.i2c_port = I2C_NUM_0;
    bus.sda_io_num = static_cast<gpio_num_t>(sda_pin);
    bus.scl_io_num = static_cast<gpio_num_t>(scl_pin);
    bus.clk_source = I2C_CLK_SRC_DEFAULT;
    bus.glitch_ignore_cnt = 7;
    bus.flags.enable_internal_pullup = true;  // External 4.7k recommended.
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus, &bus_), kTag, "bus");

    i2c_device_config_t dev = {};
    dev.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev.device_address = address;
    dev.scl_speed_hz = 400'000;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus_, &dev, &device_), kTag, "device");

    std::uint16_t id = 0;
    ESP_RETURN_ON_ERROR(read_register(tmp117::kRegDeviceId, id), kTag, "device id");
    if ((id & 0x0FFFU) != tmp117::kDeviceId) {
        ESP_LOGE(kTag, "unexpected device id 0x%04x", id);
        return ESP_ERR_NOT_FOUND;
    }
    // Power-on default: continuous conversion, 8-sample averaging, 1 s cycle.
    // The cold junction changes slowly; a fresh value every second suffices.
    return ESP_OK;
}

esp_err_t Tmp117::read_register(std::uint8_t reg, std::uint16_t& value) {
    std::uint8_t rx[2] = {};
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(device_, &reg, 1, rx, 2, kTimeoutMs), kTag,
                        "read");
    value = static_cast<std::uint16_t>((rx[0] << 8) | rx[1]);
    return ESP_OK;
}

esp_err_t Tmp117::read_celsius(double& celsius) {
    std::uint16_t raw = 0;
    ESP_RETURN_ON_ERROR(read_register(tmp117::kRegTemperature, raw), kTag, "temperature");
    if (raw == tmp117::kResetValue) {
        return ESP_ERR_INVALID_STATE;  // No conversion completed yet.
    }
    celsius = tmp117::raw_to_celsius(raw);
    return ESP_OK;
}

}  // namespace thermolog::fw
