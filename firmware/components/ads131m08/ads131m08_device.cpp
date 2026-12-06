#include "ads131m08_device.hpp"

#include <cstring>

#include "esp_check.h"

namespace thermolog::fw {

namespace {
constexpr const char* kTag = "ads131m08";
using namespace thermolog::ads131m08;
}  // namespace

esp_err_t Ads131m08Device::attach(spi_host_device_t host, int cs_pin, int clock_hz) {
    spi_device_interface_config_t cfg = {};
    cfg.mode = 1;  // CPOL = 0, CPHA = 1
    cfg.clock_speed_hz = clock_hz;
    cfg.spics_io_num = cs_pin;
    cfg.queue_size = 2;
    return spi_bus_add_device(host, &cfg, &device_);
}

esp_err_t Ads131m08Device::transfer(const std::uint8_t* tx, std::uint8_t* rx) {
    spi_transaction_t t = {};
    t.length = kFrameBytes * 8;
    t.tx_buffer = tx;
    t.rx_buffer = rx;
    // Polling: ~30 us at 8 MHz, cheaper than an interrupt round trip.
    return spi_device_polling_transmit(device_, &t);
}

esp_err_t Ads131m08Device::read_register(std::uint8_t address, std::uint16_t& value) {
    const auto command = command_frame(read_register_command(address));
    const auto null = command_frame(kCmdNull);
    std::uint8_t rx[kFrameBytes];
    ESP_RETURN_ON_ERROR(transfer(command.data(), rx), kTag, "rreg");
    ESP_RETURN_ON_ERROR(transfer(null.data(), rx), kTag, "rreg response");
    value = static_cast<std::uint16_t>((rx[0] << 8) | rx[1]);
    return ESP_OK;
}

esp_err_t Ads131m08Device::write_register(std::uint8_t address, std::uint16_t value) {
    auto command = command_frame(write_register_command(address));
    command[3] = static_cast<std::uint8_t>(value >> 8);  // Data in the second word.
    command[4] = static_cast<std::uint8_t>(value & 0xFFU);
    const auto null = command_frame(kCmdNull);
    std::uint8_t rx[kFrameBytes];
    ESP_RETURN_ON_ERROR(transfer(command.data(), rx), kTag, "wreg");
    ESP_RETURN_ON_ERROR(transfer(null.data(), rx), kTag, "wreg response");
    // Response: 010a aaaa ammm mmmm (registers written - 1).
    const auto response = static_cast<std::uint16_t>((rx[0] << 8) | rx[1]);
    const auto expected = static_cast<std::uint16_t>(0x4000U | ((address & 0x3FU) << 7));
    return response == expected ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

esp_err_t Ads131m08Device::read_frame(ads131m08::DataFrame& frame) {
    static constexpr auto kNull = std::array<std::uint8_t, kFrameBytes>{};
    std::uint8_t rx[kFrameBytes];
    ESP_RETURN_ON_ERROR(transfer(kNull.data(), rx), kTag, "frame");
    frame = decode_frame(rx);
    return ESP_OK;
}

}  // namespace thermolog::fw
