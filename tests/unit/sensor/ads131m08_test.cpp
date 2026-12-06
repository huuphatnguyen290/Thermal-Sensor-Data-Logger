#include "thermolog/sensor/ads131m08.hpp"

#include <cstring>
#include <string>

#include <gtest/gtest.h>

namespace thermolog {
namespace {

using namespace ads131m08;

TEST(Ads131m08, RegisterCommandEncoding) {
    EXPECT_EQ(read_register_command(reg::kId), 0xA000);
    EXPECT_EQ(read_register_command(reg::kStatus), 0xA080);
    EXPECT_EQ(write_register_command(reg::kClock), 0x6180);
    EXPECT_EQ(write_register_command(reg::kGain1, 2), 0x6201);
    EXPECT_EQ(reg::channel_cfg(0), 0x09);
    EXPECT_EQ(reg::channel_cfg(7), 0x2C);
}

TEST(Ads131m08, IdentifiesEightChannelParts) {
    EXPECT_TRUE(is_ads131m08_id(0x2820));
    EXPECT_FALSE(is_ads131m08_id(0x2420));  // ADS131M04
    EXPECT_FALSE(is_ads131m08_id(0x0000));
}

TEST(Ads131m08, ClockRegisterMatchesTheResetDefault) {
    // Reset value of CLOCK: all channels on, OSR 1024, high-resolution mode.
    EXPECT_EQ(clock_register(0xFF, Osr::X1024, PowerMode::HighResolution), 0xFF0E);
    EXPECT_EQ(clock_register(0x0F, Osr::X16256, PowerMode::HighResolution), 0x0F1E);
}

TEST(Ads131m08, DataRateAndGroupDelay) {
    const double clkin = 8.192e6;
    EXPECT_DOUBLE_EQ(data_rate_hz(clkin, Osr::X1024), 4000.0);
    EXPECT_NEAR(data_rate_hz(clkin, Osr::X16256), 251.97, 0.01);
    EXPECT_NEAR(group_delay_us(clkin, Osr::X16256), 5953.1, 0.1);
}

TEST(Ads131m08, GainCodes) {
    std::uint8_t code = 0;
    ASSERT_TRUE(gain_code(16, code));
    EXPECT_EQ(code, 4);
    EXPECT_EQ(gain_register(code), 0x4444);
    EXPECT_FALSE(gain_code(3, code));
    EXPECT_FALSE(gain_code(256, code));
}

TEST(Ads131m08, CrcMatchesTheStandardCheckValue) {
    // CRC-16/CCITT-FALSE check value for "123456789".
    const char* text = "123456789";
    EXPECT_EQ(crc16_ccitt(reinterpret_cast<const std::uint8_t*>(text), std::strlen(text)),
              0x29B1);
}

TEST(Ads131m08, DecodesFrameAndVerifiesCrc) {
    std::uint8_t frame[kFrameBytes] = {};
    auto put = [&](std::size_t word, std::uint32_t value) {
        frame[word * 3] = static_cast<std::uint8_t>(value >> 16);
        frame[word * 3 + 1] = static_cast<std::uint8_t>(value >> 8);
        frame[word * 3 + 2] = static_cast<std::uint8_t>(value);
    };
    put(0, 0x050000);  // Status 0x0500 in the upper 16 bits of the word.
    put(1, 0x000001);
    put(2, 0xFFFFFF);  // -1
    put(3, 0x7FFFFF);  // positive full scale
    put(4, 0x800000);  // negative full scale
    const std::uint16_t crc = crc16_ccitt(frame, (kFrameWords - 1) * kWordBytes);
    put(kFrameWords - 1, static_cast<std::uint32_t>(crc) << 8);

    DataFrame d = decode_frame(frame);
    EXPECT_TRUE(d.crc_ok);
    EXPECT_EQ(d.status, 0x0500);
    EXPECT_EQ(d.codes[0], 1);
    EXPECT_EQ(d.codes[1], -1);
    EXPECT_EQ(d.codes[2], 8388607);
    EXPECT_EQ(d.codes[3], -8388608);
    EXPECT_EQ(d.codes[7], 0);

    frame[10] ^= 0x01;  // One flipped bit in channel data.
    EXPECT_FALSE(decode_frame(frame).crc_ok);
}

TEST(Ads131m08, CommandFramePutsTheCommandInTheFirstWord) {
    const auto f = command_frame(kCmdReset);
    EXPECT_EQ(f[0], 0x00);
    EXPECT_EQ(f[1], 0x11);
    for (std::size_t i = 2; i < f.size(); ++i) {
        EXPECT_EQ(f[i], 0) << i;
    }
}

TEST(Tmp117, ConvertsTwosComplementResults) {
    EXPECT_DOUBLE_EQ(tmp117::raw_to_celsius(0x0C80), 25.0);
    EXPECT_DOUBLE_EQ(tmp117::raw_to_celsius(0xFF80), -1.0);
    EXPECT_DOUBLE_EQ(tmp117::raw_to_celsius(0x0001), 0.0078125);
}

}  // namespace
}  // namespace thermolog
