#include <gtest/gtest.h>

#include <cmath>

#include "thermolog/sensor/thermocouple.hpp"

namespace thermolog {
namespace {

struct TablePoint {
    double temperature_c;
    double millivolts;
};

// Values from the NIST ITS-90 Type K reference table (mV, 0 C reference),
// tabulated to 1 uV. These are independent of the polynomial coefficients and
// therefore catch transcription errors in them.
constexpr TablePoint kNistTable[] = {
    {-200.0, -5.891}, {-100.0, -3.554}, {0.0, 0.000},    {100.0, 4.096},
    {200.0, 8.138},   {300.0, 12.209},  {400.0, 16.397}, {500.0, 20.644},
    {600.0, 24.905},  {800.0, 33.275},  {1000.0, 41.276}, {1200.0, 48.838},
    {1372.0, 54.886},
};

TEST(TypeK, ReferenceFunctionMatchesNistTable) {
    for (const auto& p : kNistTable) {
        double mv = 0.0;
        ASSERT_EQ(type_k_temperature_to_millivolts(p.temperature_c, mv), ConversionStatus::Ok);
        EXPECT_NEAR(mv, p.millivolts, 0.0006) << "t=" << p.temperature_c;
    }
}

TEST(TypeK, InverseMatchesNistTableWithinPublishedError) {
    for (const auto& p : kNistTable) {
        double t = 0.0;
        ASSERT_EQ(type_k_millivolts_to_temperature(p.millivolts, t), ConversionStatus::Ok);
        // Table rounding (0.5 uV ~ 0.02 C) plus inverse fit error (<= 0.06 C).
        EXPECT_NEAR(t, p.temperature_c, 0.08) << "E=" << p.millivolts;
    }
}

TEST(TypeK, InverseRoundTripsReferenceFunctionAcrossRange) {
    double worst = 0.0;
    // Covers both range endpoints exactly.
    for (double t = -200.0; t <= 1372.0; t += 0.5) {
        double mv = 0.0;
        double back = 0.0;
        ASSERT_EQ(type_k_temperature_to_millivolts(t, mv), ConversionStatus::Ok);
        ASSERT_EQ(type_k_millivolts_to_temperature(mv, back), ConversionStatus::Ok);
        worst = std::fmax(worst, std::fabs(back - t));
    }
    // NIST: inverse error range is within -0.05..+0.06 C.
    EXPECT_LT(worst, 0.061);
}

TEST(TypeK, RejectsOutOfRange) {
    double out = 0.0;
    EXPECT_EQ(type_k_temperature_to_millivolts(-271.0, out), ConversionStatus::OutOfRange);
    EXPECT_EQ(type_k_temperature_to_millivolts(1373.0, out), ConversionStatus::OutOfRange);
    EXPECT_EQ(type_k_temperature_to_millivolts(std::nan(""), out), ConversionStatus::OutOfRange);
    EXPECT_EQ(type_k_millivolts_to_temperature(-6.0, out), ConversionStatus::OutOfRange);
    EXPECT_EQ(type_k_millivolts_to_temperature(55.0, out), ConversionStatus::OutOfRange);
}

TEST(TypeK, ColdJunctionCompensationUsesVoltageDomain) {
    // Hot junction at 300 C, terminals at 25 C: the measured voltage is
    // E(300) - E(25).
    double e300 = 0.0;
    double e25 = 0.0;
    ASSERT_EQ(type_k_temperature_to_millivolts(300.0, e300), ConversionStatus::Ok);
    ASSERT_EQ(type_k_temperature_to_millivolts(25.0, e25), ConversionStatus::Ok);
    double t = 0.0;
    ASSERT_EQ(type_k_compensated_temperature(e300 - e25, 25.0, t), ConversionStatus::Ok);
    EXPECT_NEAR(t, 300.0, 0.05);

    // Naively adding temperatures would be off because the Seebeck coefficient
    // varies with temperature; confirm the two methods actually differ at 1000 C.
    double e1000 = 0.0;
    ASSERT_EQ(type_k_temperature_to_millivolts(1000.0, e1000), ConversionStatus::Ok);
    double naive = 0.0;
    ASSERT_EQ(type_k_millivolts_to_temperature(e1000 - e25, naive), ConversionStatus::Ok);
    ASSERT_EQ(type_k_compensated_temperature(e1000 - e25, 25.0, t), ConversionStatus::Ok);
    EXPECT_NEAR(t, 1000.0, 0.07);
    EXPECT_GT(std::fabs((naive + 25.0) - 1000.0), 0.5);
}

TEST(TypeK, ZeroVoltageEqualsColdJunctionTemperature) {
    double t = 0.0;
    ASSERT_EQ(type_k_compensated_temperature(0.0, 22.5, t), ConversionStatus::Ok);
    EXPECT_NEAR(t, 22.5, 0.05);
}

}  // namespace
}  // namespace thermolog
