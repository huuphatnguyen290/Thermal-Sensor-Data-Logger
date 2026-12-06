#include "thermolog/sensor/conversion_window.hpp"

#include <cmath>

#include <gtest/gtest.h>

#include "thermolog/sensor/thermocouple.hpp"

namespace thermolog {
namespace {

AdcScale gain16() {
    AdcScale s;
    s.bits = 24;
    s.reference_volts = 1.2;
    s.pga_gain = 16.0;
    return s;
}

// The code whose voltage is `mv` at the input.
std::int32_t code_for(double mv) {
    return static_cast<std::int32_t>(std::llround(mv / gain16().millivolts_per_code()));
}

class ConversionWindowTest : public ::testing::Test {
protected:
    ThermocoupleFrontEnd fe() const {
        ThermocoupleFrontEnd f;
        f.scale = gain16();
        f.group_delay_us = 5953.0;
        f.drdy_latency_us = 50;
        return f;
    }
    // Two ADCs, one conversion event: channels 0..7 and 8..15.
    void conversion(ConversionWindow& w, std::int32_t code, std::int64_t t, bool crc_ok = true) {
        std::int32_t codes[8];
        for (auto& c : codes) {
            c = code;
        }
        w.mark_conversion(t);
        w.add(0, codes, 8, crc_ok, t);
        w.add(8, codes, 8, true, t);
    }
    std::array<std::uint32_t, kChannelCount> counters_{};
    std::array<ChannelReading, kChannelCount> readings_{};
    std::int64_t ts_ = -1;
    std::uint32_t unc_ = 0;
};

TEST_F(ConversionWindowTest, AveragesConversionsAndCompensatesColdJunction) {
    ConversionWindow w(gain16());
    // 25 conversions ~3.97 ms apart, all at 2.0 mV, cold junction 25 C.
    for (int i = 0; i < 25; ++i) {
        conversion(w, code_for(2.0), 1'000'000 + i * 3969);
    }
    convert_window(w.take(), fe(), 25.0, true, counters_, readings_, ts_, unc_);
    double expected = 0.0;
    ASSERT_EQ(type_k_compensated_temperature(2.0, 25.0, expected), ConversionStatus::Ok);
    for (const ChannelReading& r : readings_) {
        EXPECT_EQ(r.hw_flags, 0);
        EXPECT_NEAR(r.temperature_celsius, expected, 1e-4);
        EXPECT_EQ(r.conversion_counter, 25U);
    }
    // Window centre (first + 24 * 3969 / 2) minus the filter group delay.
    EXPECT_EQ(ts_, 1'000'000 + 47'628 - 5953);
    EXPECT_EQ(unc_, 47'628U + 50U);
}

TEST_F(ConversionWindowTest, NoNewConversionMeansNoData) {
    ConversionWindow w(gain16());
    conversion(w, code_for(1.0), 0);
    convert_window(w.take(), fe(), 25.0, true, counters_, readings_, ts_, unc_);
    ts_ = 777;
    convert_window(w.take(), fe(), 25.0, true, counters_, readings_, ts_, unc_);
    EXPECT_EQ(readings_[0].hw_flags, hw_flags::kNoData);
    EXPECT_EQ(ts_, 777) << "timestamp left to the caller's trigger time";
}

TEST_F(ConversionWindowTest, PositiveSaturationIsAnOpenThermocouple) {
    ConversionWindow w(gain16());
    conversion(w, gain16().max_code(), 0);
    convert_window(w.take(), fe(), 25.0, true, counters_, readings_, ts_, unc_);
    EXPECT_EQ(readings_[3].hw_flags & (hw_flags::kSaturated | hw_flags::kOpenCircuit),
              hw_flags::kSaturated | hw_flags::kOpenCircuit);
}

TEST_F(ConversionWindowTest, CrcFailuresAreCommunicationErrors) {
    ConversionWindow w(gain16());
    conversion(w, code_for(1.0), 0, /*crc_ok=*/false);
    convert_window(w.take(), fe(), 25.0, true, counters_, readings_, ts_, unc_);
    EXPECT_EQ(readings_[0].hw_flags, hw_flags::kCommunicationError);
    EXPECT_EQ(readings_[8].hw_flags, 0) << "the second ADC's frame was intact";
}

TEST_F(ConversionWindowTest, MissingColdJunctionOrOutOfRangeVoltage) {
    ConversionWindow w(gain16());
    conversion(w, code_for(1.0), 0);
    convert_window(w.take(), fe(), 25.0, false, counters_, readings_, ts_, unc_);
    EXPECT_NE(readings_[0].hw_flags & hw_flags::kNoData, 0);

    conversion(w, code_for(-7.0), 0);  // Below E(-200 C): outside the inverse tables.
    convert_window(w.take(), fe(), 25.0, true, counters_, readings_, ts_, unc_);
    EXPECT_NE(readings_[0].hw_flags & hw_flags::kConversionRange, 0);
}

}  // namespace
}  // namespace thermolog
