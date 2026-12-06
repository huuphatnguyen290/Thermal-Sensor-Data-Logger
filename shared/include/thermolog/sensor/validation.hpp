#pragma once

#include <array>
#include <cstdint>

#include "thermolog/protocol/frame.hpp"
#include "thermolog/sensor/channel_reading.hpp"

namespace thermolog {

struct ValidationConfig {
    // Plausible measurement range for this installation. Readings outside are
    // kept but marked OutOfRange.
    double min_celsius = -200.0;
    double max_celsius = 1250.0;

    // Largest physically plausible rate of change. A thermocouple bead in air
    // or on a fixture cannot move faster than this; a larger step indicates
    // noise pickup or an intermittent connection. The value is kept and marked.
    double max_rate_celsius_per_second = 100.0;

    // Consecutive open-circuit frames after which the channel is reported as
    // Disconnected rather than a transient OpenCircuit.
    std::uint32_t disconnect_after_frames = 10;
};

// Classifies each channel of each frame. Holds a small fixed amount of state
// per channel (no allocation) so it can run inside the acquisition task.
//
// Precedence when several conditions apply:
//   Disabled > CommunicationError > Disconnected/OpenCircuit > ShortCircuit >
//   Saturated > OutOfRange > StaleReading > RateOfChangeExceeded > Valid
class SensorValidator {
public:
    explicit SensorValidator(const ValidationConfig& config = {}) : config_(config) {}

    struct Result {
        SensorStatus status = SensorStatus::Valid;
        std::int32_t temperature_mc = kNoTemperature;
    };

    // `calibrated_celsius` is the calibrated temperature for this reading
    // (ignored when the hardware reported no value). `timestamp_us` is the
    // acquisition timestamp on the monotonic clock.
    Result validate(std::size_t channel, bool enabled, const ChannelReading& reading,
                    double calibrated_celsius, std::int64_t timestamp_us);

    void reset();
    const ValidationConfig& config() const { return config_; }

private:
    struct ChannelState {
        bool has_counter = false;
        std::uint32_t last_counter = 0;
        bool has_last_valid = false;
        double last_valid_celsius = 0.0;
        std::int64_t last_valid_timestamp_us = 0;
        std::uint32_t open_frames = 0;
    };

    ValidationConfig config_;
    std::array<ChannelState, kChannelCount> state_{};
};

// Rounds Celsius to millidegrees, clamping away from the kNoTemperature sentinel.
std::int32_t to_millicelsius(double celsius);

}  // namespace thermolog
