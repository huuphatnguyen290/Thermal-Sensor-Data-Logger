#include "thermolog/timing/clock_sync_model.hpp"

#include <cmath>
#include <cstdlib>
#include <random>

#include <gtest/gtest.h>

namespace thermolog {
namespace {

constexpr std::int64_t kEpoch = 1'780'000'000'000'000LL;  // arbitrary UTC base (us)
constexpr std::int64_t kSecond = 1'000'000;

ClockSyncModel::Observation sntp(std::int64_t mono, std::int64_t utc, std::uint32_t unc = 2'000) {
    return {mono, utc, unc, ClockSyncModel::Source::Sntp};
}

TEST(ClockSync, UnknownUntilFirstObservation) {
    ClockSyncModel model;
    const auto m = model.to_utc(123);
    EXPECT_EQ(m.utc_us, kUtcUnknown);
    EXPECT_EQ(m.status, ClockSyncStatus::Unsynchronized);
}

TEST(ClockSync, FirstObservationStepsOntoReference) {
    ClockSyncModel model;
    ASSERT_TRUE(model.observe(sntp(10 * kSecond, kEpoch)));
    const auto m = model.to_utc(12 * kSecond);
    EXPECT_EQ(m.utc_us, kEpoch + 2 * kSecond);
    EXPECT_EQ(m.status, ClockSyncStatus::SntpSynchronized);
    // 2 ms observation + 2 s * 20 ppm = 40 us of residual drift.
    EXPECT_EQ(m.uncertainty_us, 2'040U);
}

TEST(ClockSync, BackwardCorrectionIsSlewedNeverStepped) {
    // Two observations 100 s apart would otherwise also update the drift
    // estimate; disable that to observe the slew in isolation.
    ClockSyncModel::Config config;
    config.min_drift_interval_us = 1'000'000 * kSecond;
    ClockSyncModel model(config);
    ASSERT_TRUE(model.observe(sntp(0, kEpoch)));
    // Reference says we are 50 ms ahead at t = 100 s.
    ASSERT_TRUE(model.observe(sntp(100 * kSecond, kEpoch + 100 * kSecond - 50'000)));
    EXPECT_EQ(model.last_offset_error_us(), -50'000);
    EXPECT_EQ(model.slews(), 1U);

    // Strictly increasing across the correction, sampled at the frame rate.
    std::int64_t previous = model.to_utc(100 * kSecond - 100'000).utc_us;
    for (std::int64_t m = 100 * kSecond; m < 300 * kSecond; m += 100'000) {
        const std::int64_t utc = model.to_utc(m).utc_us;
        ASSERT_GT(utc, previous) << "m=" << m;
        // At most 500 ppm faster or slower than real time.
        EXPECT_NEAR(static_cast<double>(utc - previous), 100'000.0, 51.0);
        previous = utc;
    }
    // Slew of 50 ms at 500 ppm takes 100 s; afterwards the error is absorbed.
    EXPECT_EQ(model.to_utc(250 * kSecond).utc_us, kEpoch + 250 * kSecond - 50'000);
}

TEST(ClockSync, UncertaintyIncludesUnabsorbedSlew) {
    ClockSyncModel model;
    ASSERT_TRUE(model.observe(sntp(0, kEpoch, 1'000)));
    ASSERT_TRUE(model.observe(sntp(10 * kSecond, kEpoch + 10 * kSecond + 20'000, 1'000)));
    // Right after the observation the full 20 ms has not been applied yet.
    EXPECT_GE(model.to_utc(10 * kSecond).uncertainty_us, 21'000U);
    // After the 40 s slew only observation + drift terms remain.
    EXPECT_LT(model.to_utc(60 * kSecond).uncertainty_us, 2'500U);
}

TEST(ClockSync, LargeForwardErrorIsStepped) {
    ClockSyncModel model;
    ASSERT_TRUE(model.observe(sntp(0, kEpoch)));
    ASSERT_TRUE(model.observe(sntp(5 * kSecond, kEpoch + 65 * kSecond)));
    EXPECT_EQ(model.steps(), 2U);
    EXPECT_EQ(model.to_utc(5 * kSecond).utc_us, kEpoch + 65 * kSecond);
}

TEST(ClockSync, EstimatesOscillatorDrift) {
    ClockSyncModel model;
    // Local oscillator runs 40 ppm slow: reference advances 1.00004 s per local second.
    for (int k = 0; k <= 10; ++k) {
        const std::int64_t mono = k * 600 * kSecond;
        const auto utc = kEpoch + mono +
                         static_cast<std::int64_t>(std::llround(static_cast<double>(mono) * 40e-6));
        ASSERT_TRUE(model.observe(sntp(mono, utc)));
    }
    EXPECT_NEAR(model.drift_ppm(), 40.0, 0.01);
    // Prediction 10 minutes ahead is within a few microseconds.
    const std::int64_t mono = 6'600 * kSecond;
    const auto truth =
        kEpoch + mono + static_cast<std::int64_t>(std::llround(static_cast<double>(mono) * 40e-6));
    EXPECT_LT(std::llabs(model.to_utc(mono).utc_us - truth), 20);
}

TEST(ClockSync, ClampsImplausibleDrift) {
    ClockSyncModel model;
    ASSERT_TRUE(model.observe(sntp(0, kEpoch)));
    ASSERT_TRUE(
        model.observe(sntp(400 * kSecond, kEpoch + 400 * kSecond + 1'200'000)));  // 3000 ppm
    EXPECT_DOUBLE_EQ(model.drift_ppm(), 200.0);
}

TEST(ClockSync, RejectsOutOfOrderObservations) {
    ClockSyncModel model;
    ASSERT_TRUE(model.observe(sntp(10 * kSecond, kEpoch)));
    EXPECT_FALSE(model.observe(sntp(5 * kSecond, kEpoch)));
    EXPECT_FALSE(model.observe(sntp(10 * kSecond, kEpoch)));
}

TEST(ClockSync, ReportsHoldoverAndExternalReference) {
    ClockSyncModel model;
    ASSERT_TRUE(model.observe({0, kEpoch, 5, ClockSyncModel::Source::ExternalReference}));
    EXPECT_EQ(model.to_utc(kSecond).status, ClockSyncStatus::ExternalReference);
    EXPECT_EQ(model.to_utc(2 * 3600 * kSecond).status, ClockSyncStatus::SntpHoldover);
}

TEST(ClockSync, StaysStrictlyIncreasingUnderNoisyObservations) {
    std::mt19937_64 rng(20261205);
    std::normal_distribution<double> noise_us(0.0, 15'000.0);  // ~15 ms SNTP jitter
    ClockSyncModel model;
    std::int64_t previous = kUtcUnknown;
    std::int64_t next_obs = 0;
    // Two simulated hours at 10 Hz with an SNTP exchange every 64 s, oscillator 25 ppm fast.
    for (std::int64_t m = 0; m < 7'200 * kSecond; m += 100'000) {
        if (m >= next_obs) {
            const auto truth =
                kEpoch + m - static_cast<std::int64_t>(static_cast<double>(m) * 25e-6);
            const auto observed = truth + static_cast<std::int64_t>(noise_us(rng));
            ASSERT_TRUE(model.observe(sntp(m, observed, 20'000)));
            next_obs += 64 * kSecond;
        }
        const std::int64_t utc = model.to_utc(m).utc_us;
        if (previous != kUtcUnknown) {
            ASSERT_GT(utc, previous) << "m=" << m;
        }
        previous = utc;
    }
    // 20 ms of observation noise over a ~2 h baseline is a few ppm.
    EXPECT_NEAR(model.drift_ppm(), -25.0, 5.0);
}

}  // namespace
}  // namespace thermolog
