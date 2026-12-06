#include "thermolog/sensor/validation.hpp"

#include <cmath>

#include <gtest/gtest.h>

namespace thermolog {
namespace {

constexpr std::int64_t kPeriodUs = 100'000;

class ValidatorTest : public ::testing::Test {
protected:
    // Feeds one fresh reading on channel 0 and returns the result.
    SensorValidator::Result feed(double celsius, std::uint16_t hw = 0, bool fresh = true,
                                 bool enabled = true) {
        if (fresh) {
            ++counter_;
        }
        now_us_ += kPeriodUs;
        ChannelReading r;
        r.temperature_celsius = celsius;
        r.conversion_counter = counter_;
        r.hw_flags = hw;
        return validator_.validate(0, enabled, r, celsius, now_us_);
    }

    SensorValidator validator_;
    std::uint32_t counter_ = 0;
    std::int64_t now_us_ = 0;
};

TEST_F(ValidatorTest, AcceptsNormalReadings) {
    const auto r = feed(25.375);
    EXPECT_EQ(r.status, SensorStatus::Valid);
    EXPECT_EQ(r.temperature_mc, 25'375);
    EXPECT_EQ(feed(25.4).status, SensorStatus::Valid);
}

TEST_F(ValidatorTest, MarksRepeatedConversionAsStaleButKeepsValue) {
    feed(30.0);
    const auto stale = feed(30.0, 0, /*fresh=*/false);
    EXPECT_EQ(stale.status, SensorStatus::StaleReading);
    EXPECT_EQ(stale.temperature_mc, 30'000);
    EXPECT_EQ(feed(30.1).status, SensorStatus::Valid);
}

TEST_F(ValidatorTest, EscalatesPersistentOpenCircuitToDisconnected) {
    for (int i = 1; i < 10; ++i) {
        EXPECT_EQ(feed(0, hw_flags::kOpenCircuit).status, SensorStatus::OpenCircuit) << i;
    }
    EXPECT_EQ(feed(0, hw_flags::kOpenCircuit).status, SensorStatus::Disconnected);
    EXPECT_EQ(feed(25.0).status, SensorStatus::Valid);
    EXPECT_EQ(feed(0, hw_flags::kOpenCircuit).status, SensorStatus::OpenCircuit);
}

TEST_F(ValidatorTest, CommunicationErrorHasNoValue) {
    const auto r = feed(0, hw_flags::kCommunicationError);
    EXPECT_EQ(r.status, SensorStatus::CommunicationError);
    EXPECT_EQ(r.temperature_mc, kNoTemperature);
}

TEST_F(ValidatorTest, ClassifiesHardwareFaults) {
    EXPECT_EQ(feed(25, hw_flags::kShortCircuit).status, SensorStatus::ShortCircuit);
    EXPECT_EQ(feed(25, hw_flags::kSaturated).status, SensorStatus::Saturated);
    EXPECT_EQ(feed(25, hw_flags::kConversionRange).status, SensorStatus::OutOfRange);
    // Precedence: communication error wins over everything else.
    EXPECT_EQ(feed(25, hw_flags::kCommunicationError | hw_flags::kOpenCircuit).status,
              SensorStatus::CommunicationError);
}

TEST_F(ValidatorTest, MarksImplausibleValuesOutOfRange) {
    const auto hot = feed(1300.0);
    EXPECT_EQ(hot.status, SensorStatus::OutOfRange);
    EXPECT_EQ(hot.temperature_mc, 1'300'000);  // value preserved, not zeroed
    EXPECT_EQ(feed(-250.0).status, SensorStatus::OutOfRange);
    EXPECT_EQ(feed(std::nan("")).status, SensorStatus::OutOfRange);
}

TEST_F(ValidatorTest, FlagsImplausibleRateOfChangeOnce) {
    feed(25.0);
    // 25 C -> 45 C in 100 ms = 200 C/s, above the 100 C/s default.
    EXPECT_EQ(feed(45.0).status, SensorStatus::RateOfChangeExceeded);
    // Subsequent readings at the new level are valid again.
    EXPECT_EQ(feed(45.1).status, SensorStatus::Valid);
    // 9 C in 100 ms = 90 C/s is under the limit.
    EXPECT_EQ(feed(54.1).status, SensorStatus::Valid);
}

TEST_F(ValidatorTest, DisabledChannelsCarryNoValue) {
    const auto r = feed(25.0, 0, true, /*enabled=*/false);
    EXPECT_EQ(r.status, SensorStatus::Disabled);
    EXPECT_EQ(r.temperature_mc, kNoTemperature);
}

TEST(ToMillicelsius, RoundsAndGuardsSentinel) {
    EXPECT_EQ(to_millicelsius(25.3754), 25'375);
    EXPECT_EQ(to_millicelsius(-0.0005), -1);  // lround rounds half away from zero
    EXPECT_EQ(to_millicelsius(std::nan("")), kNoTemperature);
    EXPECT_NE(to_millicelsius(-1e12), kNoTemperature);
}

}  // namespace
}  // namespace thermolog
