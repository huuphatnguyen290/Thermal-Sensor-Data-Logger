#include "thermolog/sensor/adc_scaling.hpp"

#include <gtest/gtest.h>

namespace thermolog {
namespace {

TEST(AdcScaling, SignExtends24BitWords) {
    EXPECT_EQ(sign_extend(0x000000, 24), 0);
    EXPECT_EQ(sign_extend(0x7FFFFF, 24), 8'388'607);
    EXPECT_EQ(sign_extend(0x800000, 24), -8'388'608);
    EXPECT_EQ(sign_extend(0xFFFFFF, 24), -1);
    // Upper byte from a 32-bit SPI read is ignored.
    EXPECT_EQ(sign_extend(0xAB000001, 24), 1);
    EXPECT_EQ(sign_extend(0x8000, 16), -32'768);
}

TEST(AdcScaling, ConvertsCodesForGain32) {
    const AdcScale scale{24, 1.2, 32.0};
    EXPECT_DOUBLE_EQ(scale.full_scale_millivolts(), 37.5);
    EXPECT_NEAR(adc_code_to_millivolts(scale.max_code(), scale), 37.5, 1e-5);
    EXPECT_NEAR(adc_code_to_millivolts(scale.min_code(), scale), -37.5, 1e-12);
    EXPECT_NEAR(adc_code_to_millivolts(1 << 22, scale), 18.75, 1e-12);
    EXPECT_NEAR(scale.millivolts_per_code() * 1e6, 4.4703, 1e-3);  // nV per code
}

TEST(AdcScaling, FlagsRailCodesAsSaturated) {
    const AdcScale scale{24, 1.2, 32.0};
    EXPECT_TRUE(adc_code_is_saturated(scale.max_code(), scale));
    EXPECT_TRUE(adc_code_is_saturated(scale.min_code(), scale));
    EXPECT_FALSE(adc_code_is_saturated(scale.max_code() - 1, scale));
    EXPECT_FALSE(adc_code_is_saturated(0, scale));
}

}  // namespace
}  // namespace thermolog
