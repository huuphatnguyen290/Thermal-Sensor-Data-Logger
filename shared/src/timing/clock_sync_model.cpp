#include "thermolog/timing/clock_sync_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace thermolog {
namespace {

// (delta * slope) computed as delta + delta * (slope - 1) so the large
// integral part stays exact and only the small correction goes through double.
std::int64_t scale(std::int64_t delta_us, double slope) {
    return delta_us + std::llround(static_cast<double>(delta_us) * (slope - 1.0));
}

std::uint32_t saturate_u32(double value) {
    if (!(value > 0.0)) {
        return 0;
    }
    constexpr double kMax = static_cast<double>(std::numeric_limits<std::uint32_t>::max());
    return static_cast<std::uint32_t>(std::fmin(std::ceil(value), kMax));
}

}  // namespace

std::int64_t ClockSyncModel::evaluate(std::int64_t monotonic_us) const {
    if (monotonic_us <= slew_end_) {
        return utc0_ + scale(monotonic_us - m0_, slew_slope_);
    }
    const std::int64_t at_slew_end = utc0_ + scale(slew_end_ - m0_, slew_slope_);
    return at_slew_end + scale(monotonic_us - slew_end_, steady_slope_);
}

std::uint32_t ClockSyncModel::slew_residual_us(std::int64_t monotonic_us) const {
    if (monotonic_us >= slew_end_ || slew_end_ <= m0_) {
        return 0;
    }
    const double remaining = static_cast<double>(slew_end_ - std::max(monotonic_us, m0_)) /
                             static_cast<double>(slew_end_ - m0_);
    return saturate_u32(std::fabs(static_cast<double>(slew_error_us_)) * remaining);
}

bool ClockSyncModel::observe(const Observation& obs) {
    if (synced_ && obs.monotonic_us <= last_obs_.monotonic_us) {
        return false;
    }
    if (!synced_) {
        synced_ = true;
        m0_ = obs.monotonic_us;
        utc0_ = obs.utc_us;
        slew_slope_ = steady_slope_ = 1.0;
        slew_end_ = m0_;
        slew_error_us_ = 0;
        last_obs_ = drift_anchor_ = obs;
        source_ = obs.source;
        last_error_us_ = 0;
        ++steps_;
        return true;
    }

    const std::int64_t predicted = evaluate(obs.monotonic_us);
    const std::int64_t error = obs.utc_us - predicted;
    last_error_us_ = error;

    // Drift estimate from reference time elapsed vs local time elapsed since the
    // anchor. Model steps and slews do not affect it because both ends are
    // reference readings.
    const std::int64_t local_elapsed = obs.monotonic_us - drift_anchor_.monotonic_us;
    if (local_elapsed >= config_.min_drift_interval_us) {
        const std::int64_t ref_elapsed = obs.utc_us - drift_anchor_.utc_us;
        const double measured_ppm = std::clamp(static_cast<double>(ref_elapsed - local_elapsed) /
                                                   static_cast<double>(local_elapsed) * 1e6,
                                               -config_.max_drift_ppm, config_.max_drift_ppm);
        if (has_prior_drift_) {
            const auto w_prior = static_cast<double>(config_.drift_prior_weight_us);
            const auto w_now = static_cast<double>(local_elapsed);
            drift_ppm_ = (prior_drift_ppm_ * w_prior + measured_ppm * w_now) / (w_prior + w_now);
        } else {
            drift_ppm_ = measured_ppm;
        }
        if (local_elapsed >= config_.max_drift_baseline_us) {
            prior_drift_ppm_ = drift_ppm_;
            has_prior_drift_ = true;
            drift_anchor_ = obs;
        }
    }
    steady_slope_ = 1.0 + drift_ppm_ * 1e-6;

    m0_ = obs.monotonic_us;
    if (error > config_.step_threshold_us) {
        // Large forward error (e.g. first SNTP answer after a long outage):
        // stepping forward keeps UTC increasing.
        utc0_ = obs.utc_us;
        slew_slope_ = steady_slope_;
        slew_end_ = m0_;
        slew_error_us_ = 0;
        ++steps_;
    } else {
        // Slew from the current mapping, which keeps utc(m) continuous.
        const double max_rate = config_.max_slew_ppm * 1e-6;
        const auto needed = static_cast<std::int64_t>(
            std::ceil(std::fabs(static_cast<double>(error)) / max_rate));
        const std::int64_t duration = std::max(config_.min_slew_duration_us, needed);
        utc0_ = predicted;
        slew_slope_ = steady_slope_ + static_cast<double>(error) / static_cast<double>(duration);
        slew_end_ = m0_ + duration;
        slew_error_us_ = error;
        ++slews_;
    }
    last_obs_ = obs;
    source_ = obs.source;
    return true;
}

ITimeMapper::Mapping ClockSyncModel::to_utc(std::int64_t monotonic_us) const {
    Mapping mapping;
    if (!synced_) {
        return mapping;
    }
    const auto age = static_cast<double>(std::llabs(monotonic_us - last_obs_.monotonic_us));
    mapping.utc_us = evaluate(monotonic_us);
    mapping.uncertainty_us = saturate_u32(static_cast<double>(last_obs_.uncertainty_us) +
                                          age * config_.residual_drift_ppm * 1e-6 +
                                          static_cast<double>(slew_residual_us(monotonic_us)));
    if (age > static_cast<double>(config_.holdover_after_us)) {
        mapping.status = ClockSyncStatus::SntpHoldover;
    } else if (source_ == Source::ExternalReference) {
        mapping.status = ClockSyncStatus::ExternalReference;
    } else {
        mapping.status = ClockSyncStatus::SntpSynchronized;
    }
    return mapping;
}

}  // namespace thermolog
