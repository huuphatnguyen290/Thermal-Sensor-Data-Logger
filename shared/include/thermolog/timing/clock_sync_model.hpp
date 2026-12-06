#pragma once

#include <cstdint>

#include "thermolog/acquisition/frame_assembler.hpp"

namespace thermolog {

// Monotonic -> UTC mapping built from discrete synchronisation observations.
//
// Model
// -----
// Acquisition always timestamps with the device monotonic clock (esp_timer on
// the ESP32), which never jumps. UTC is *derived* from it through a piecewise
// linear, continuous and strictly increasing function
//
//     utc(m) = utc0 + (m - m0) * slope
//
// rebuilt at every observation (SNTP response, or GNSS PPS edge + time of day):
//
//   * The first observation steps the mapping onto the observed time.
//   * Later observations measure the offset error e = observed - predicted.
//     Forward errors larger than `step_threshold_us` are stepped. Everything
//     else - including every backward correction - is slewed: the slope is
//     temporarily changed by at most `max_slew_ppm` until the error is
//     absorbed. UTC therefore never decreases and elapsed time derived from it
//     is never negative, so wall-clock corrections cannot reorder frames.
//   * The oscillator rate error (drift) is measured over a growing baseline
//     from an anchor observation, so SNTP jitter is divided by the baseline
//     length rather than by the polling interval. After `max_drift_baseline_us`
//     the anchor moves forward and the previous estimate is kept as a prior
//     weighted like `drift_prior_weight_us` of baseline, which lets slow
//     temperature-driven changes through. Estimates are clamped to
//     +/-`max_drift_ppm`.
//
// Uncertainty reported for a mapped time is
//     observation uncertainty
//   + residual drift bound * time since the observation
//   + error not yet absorbed by an ongoing slew.
//
// This bounds the *software model*. It is not a measurement of absolute
// accuracy: that requires comparison against an independent reference.
class ClockSyncModel final : public ITimeMapper {
public:
    struct Config {
        std::int64_t step_threshold_us = 500'000;
        double max_slew_ppm = 500.0;
        std::int64_t min_slew_duration_us = 10'000'000;
        double max_drift_ppm = 200.0;
        std::int64_t min_drift_interval_us = 300'000'000;        // 5 min
        std::int64_t max_drift_baseline_us = 14'400'000'000LL;   // 4 h
        std::int64_t drift_prior_weight_us = 3'600'000'000LL;    // 1 h
        double residual_drift_ppm = 20.0;
        std::int64_t holdover_after_us = 3'600'000'000LL;  // 1 h without sync.
    };

    enum class Source { Sntp, ExternalReference };

    struct Observation {
        std::int64_t monotonic_us = 0;  // Local monotonic time of the observation.
        std::int64_t utc_us = 0;        // Reference UTC at that instant.
        std::uint32_t uncertainty_us = 0;
        Source source = Source::Sntp;
    };

    ClockSyncModel() : ClockSyncModel(Config{}) {}
    explicit ClockSyncModel(const Config& config) : config_(config) {}

    // Observations must arrive in increasing monotonic order; older ones are
    // ignored. Returns false if the observation was rejected.
    bool observe(const Observation& obs);

    Mapping to_utc(std::int64_t monotonic_us) const override;

    bool synchronized() const { return synced_; }
    double drift_ppm() const { return drift_ppm_; }
    std::uint64_t steps() const { return steps_; }
    std::uint64_t slews() const { return slews_; }
    // Offset error measured at the most recent observation (observed - predicted).
    std::int64_t last_offset_error_us() const { return last_error_us_; }

private:
    std::int64_t evaluate(std::int64_t monotonic_us) const;
    std::uint32_t slew_residual_us(std::int64_t monotonic_us) const;

    Config config_;
    bool synced_ = false;
    Source source_ = Source::Sntp;

    // Current segment.
    std::int64_t m0_ = 0;
    std::int64_t utc0_ = 0;
    double slew_slope_ = 1.0;  // Applied for m in [m0, slew_end)
    std::int64_t slew_end_ = 0;
    double steady_slope_ = 1.0;  // Applied after slew_end.
    std::int64_t slew_error_us_ = 0;

    // Last observation, for uncertainty and drift estimation.
    Observation last_obs_{};
    Observation drift_anchor_{};
    double drift_ppm_ = 0.0;
    double prior_drift_ppm_ = 0.0;
    bool has_prior_drift_ = false;
    std::int64_t last_error_us_ = 0;
    std::uint64_t steps_ = 0;
    std::uint64_t slews_ = 0;
};

}  // namespace thermolog
