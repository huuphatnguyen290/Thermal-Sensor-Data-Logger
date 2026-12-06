#include "thermolog/sensor/validation.hpp"

#include <cmath>
#include <limits>

namespace thermolog {

std::int32_t to_millicelsius(double celsius) {
    if (!std::isfinite(celsius)) {
        return kNoTemperature;
    }
    constexpr double kMin = static_cast<double>(std::numeric_limits<std::int32_t>::min()) + 1.0;
    constexpr double kMax = static_cast<double>(std::numeric_limits<std::int32_t>::max());
    const double mc = std::fmin(std::fmax(celsius * 1000.0, kMin), kMax);
    return static_cast<std::int32_t>(std::lround(mc));
}

void SensorValidator::reset() {
    state_ = {};
}

SensorValidator::Result SensorValidator::validate(std::size_t channel, bool enabled,
                                                  const ChannelReading& reading,
                                                  double calibrated_celsius,
                                                  std::int64_t timestamp_us) {
    ChannelState& s = state_.at(channel);
    Result result;

    if (!enabled) {
        result.status = SensorStatus::Disabled;
        return result;
    }

    const std::uint16_t hw = reading.hw_flags;
    const bool has_value = (hw & (hw_flags::kNoData | hw_flags::kCommunicationError)) == 0 &&
                           std::isfinite(calibrated_celsius);
    if (has_value) {
        result.temperature_mc = to_millicelsius(calibrated_celsius);
    }

    // Stale detection: the conversion counter must advance every frame.
    const bool fresh = !s.has_counter || reading.conversion_counter != s.last_counter;
    s.has_counter = true;
    s.last_counter = reading.conversion_counter;

    if ((hw & hw_flags::kOpenCircuit) != 0) {
        ++s.open_frames;
    } else {
        s.open_frames = 0;
    }

    if ((hw & hw_flags::kCommunicationError) != 0 || (hw & hw_flags::kNoData) != 0) {
        result.status = SensorStatus::CommunicationError;
    } else if ((hw & hw_flags::kOpenCircuit) != 0) {
        result.status = s.open_frames >= config_.disconnect_after_frames
                            ? SensorStatus::Disconnected
                            : SensorStatus::OpenCircuit;
    } else if ((hw & hw_flags::kShortCircuit) != 0) {
        result.status = SensorStatus::ShortCircuit;
    } else if ((hw & hw_flags::kSaturated) != 0) {
        result.status = SensorStatus::Saturated;
    } else if ((hw & hw_flags::kConversionRange) != 0 || !has_value ||
               calibrated_celsius < config_.min_celsius ||
               calibrated_celsius > config_.max_celsius) {
        result.status = SensorStatus::OutOfRange;
    } else if (!fresh) {
        result.status = SensorStatus::StaleReading;
    } else {
        result.status = SensorStatus::Valid;
        if (s.has_last_valid && timestamp_us > s.last_valid_timestamp_us) {
            const double dt_s =
                static_cast<double>(timestamp_us - s.last_valid_timestamp_us) * 1e-6;
            const double rate = std::fabs(calibrated_celsius - s.last_valid_celsius) / dt_s;
            if (rate > config_.max_rate_celsius_per_second) {
                result.status = SensorStatus::RateOfChangeExceeded;
            }
        }
        // Track the latest measured value even after a flagged jump, so a real
        // step change is flagged once rather than on every following frame.
        s.has_last_valid = true;
        s.last_valid_celsius = calibrated_celsius;
        s.last_valid_timestamp_us = timestamp_us;
    }
    return result;
}

}  // namespace thermolog
