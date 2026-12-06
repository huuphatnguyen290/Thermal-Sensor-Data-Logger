#pragma once

// Bus-independent protocol logic for the TI ADS131M08 (8-channel,
// simultaneous-sampling, 24-bit delta-sigma ADC). The firmware's SPI driver
// moves bytes; everything here is plain data manipulation and is unit-tested
// on the host.
//
// Reference: TI ADS131M08 datasheet (SBAS950). Values below follow the
// datasheet register map; they have not yet been exercised against a physical
// device in this project (see docs/hardware.md).

#include <array>
#include <cstddef>
#include <cstdint>

namespace thermolog::ads131m08 {

inline constexpr std::size_t kChannels = 8;
// Word size after reset is 24 bits. A full-duplex frame is one status (or
// command response) word, eight channel words and a CRC word.
inline constexpr std::size_t kWordBytes = 3;
inline constexpr std::size_t kFrameWords = 1 + kChannels + 1;
inline constexpr std::size_t kFrameBytes = kFrameWords * kWordBytes;

// Commands (16 bits, sent MSB-aligned in the first 24-bit word).
inline constexpr std::uint16_t kCmdNull = 0x0000;
inline constexpr std::uint16_t kCmdReset = 0x0011;
inline constexpr std::uint16_t kCmdStandby = 0x0022;
inline constexpr std::uint16_t kCmdWakeup = 0x0033;
inline constexpr std::uint16_t kCmdLock = 0x0555;
inline constexpr std::uint16_t kCmdUnlock = 0x0655;
// Response to RESET once the device is ready (0xFF20 | channel count).
inline constexpr std::uint16_t kResetAcknowledge = 0xFF28;

// Register addresses.
namespace reg {
inline constexpr std::uint8_t kId = 0x00;
inline constexpr std::uint8_t kStatus = 0x01;
inline constexpr std::uint8_t kMode = 0x02;
inline constexpr std::uint8_t kClock = 0x03;
inline constexpr std::uint8_t kGain1 = 0x04;  // Channels 0..3, 4 bits each.
inline constexpr std::uint8_t kGain2 = 0x05;  // Channels 4..7.
inline constexpr std::uint8_t kCfg = 0x06;
// Per-channel block of five registers starting at CH0_CFG.
constexpr std::uint8_t channel_cfg(std::size_t channel) {
    return static_cast<std::uint8_t>(0x09 + 5 * channel);
}
}  // namespace reg

// RREG / WREG opcodes for `count` consecutive registers from `address`.
std::uint16_t read_register_command(std::uint8_t address, std::uint8_t count = 1);
std::uint16_t write_register_command(std::uint8_t address, std::uint8_t count = 1);

// ID register: upper byte 0x28 identifies an eight-channel ADS131M0x.
bool is_ads131m08_id(std::uint16_t id_register);

// Oversampling ratio (CLOCK.OSR). Output data rate = f_MOD / OSR with
// f_MOD = f_CLKIN / 2.
enum class Osr : std::uint8_t {
    X128 = 0,
    X256 = 1,
    X512 = 2,
    X1024 = 3,
    X2048 = 4,
    X4096 = 5,
    X8192 = 6,
    X16256 = 7,
};
std::uint32_t osr_value(Osr osr);
double data_rate_hz(double clkin_hz, Osr osr);
// Group delay of the sinc3 decimation filter: 1.5 output periods, the
// centre of the filter's linear-phase impulse response.
double group_delay_us(double clkin_hz, Osr osr);

enum class PowerMode : std::uint8_t { VeryLowPower = 0, LowPower = 1, HighResolution = 2 };

// CLOCK register: channel enables in bits 15..8, OSR in bits 4..2, power
// mode in bits 1..0.
std::uint16_t clock_register(std::uint8_t channel_enable_mask, Osr osr, PowerMode power);

// PGA gain codes: gain = 2^code for code 0..7 (1..128).
bool gain_code(unsigned gain, std::uint8_t& code);
// GAIN1 (channels 0..3) or GAIN2 (4..7) value with every channel at `code`.
std::uint16_t gain_register(std::uint8_t code);

// CRC-16-CCITT (polynomial 0x1021, initial value 0xFFFF), as used for the
// ADS131M08 input and output frame CRC.
std::uint16_t crc16_ccitt(const std::uint8_t* data, std::size_t length,
                          std::uint16_t initial = 0xFFFF);

// Builds a full-duplex frame whose first word carries `command` (24-bit
// words, remaining words zero; input CRC not enabled).
std::array<std::uint8_t, kFrameBytes> command_frame(std::uint16_t command);

struct DataFrame {
    std::uint16_t status = 0;  // STATUS register or command response.
    std::array<std::int32_t, kChannels> codes{};
    bool crc_ok = false;
};

// Decodes a 24-bit-word output frame. The CRC covers the status and channel
// words. Codes are sign-extended two's complement.
DataFrame decode_frame(const std::uint8_t (&bytes)[kFrameBytes]);

// STATUS register bits.
namespace status {
inline constexpr std::uint16_t kLock = 1U << 15;
inline constexpr std::uint16_t kFrameResync = 1U << 14;  // F_RESYNC: clock resynchronised.
inline constexpr std::uint16_t kRegMap = 1U << 13;       // Register map CRC changed.
inline constexpr std::uint16_t kCrcError = 1U << 12;     // Input CRC error.
inline constexpr std::uint16_t kDrdyMask = 0x00FF;       // Per-channel data-ready bits.
}  // namespace status

}  // namespace thermolog::ads131m08

namespace thermolog::tmp117 {

// TI TMP117 digital temperature sensor (cold-junction reference).
inline constexpr std::uint8_t kRegTemperature = 0x00;
inline constexpr std::uint8_t kRegConfiguration = 0x01;
inline constexpr std::uint8_t kRegDeviceId = 0x0F;
inline constexpr std::uint16_t kDeviceId = 0x0117;  // Bits 11..0 of DEVICE_ID.
// Result register value 0x8000 after reset, before the first conversion.
inline constexpr std::uint16_t kResetValue = 0x8000;

// 7.8125 m°C per LSB, two's complement.
double raw_to_celsius(std::uint16_t raw);

}  // namespace thermolog::tmp117
