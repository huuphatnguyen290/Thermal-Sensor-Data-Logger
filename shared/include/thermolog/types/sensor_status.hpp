#pragma once

#include <cstdint>

namespace thermolog {

// Per-channel classification attached to every reading. Invalid readings are
// never replaced by zero or by the previous value: the channel keeps whatever
// raw temperature was available (or kNoTemperature) and carries one of these
// statuses so downstream consumers can decide how to treat it.
enum class SensorStatus : std::uint8_t {
    Valid = 0,
    Disconnected = 1,
    OpenCircuit = 2,
    ShortCircuit = 3,
    OutOfRange = 4,
    StaleReading = 5,
    CommunicationError = 6,
    DriftDetected = 7,
    Saturated = 8,
    RateOfChangeExceeded = 9,
    Disabled = 10,
    Missing = 11,
};

inline constexpr std::uint8_t kMaxSensorStatusValue = 11;

constexpr bool is_valid_sensor_status(std::uint8_t raw) {
    return raw <= kMaxSensorStatusValue;
}

// A reading is usable as a temperature when the channel measured successfully.
// DriftDetected readings are still physically measured values; consumers that
// want to exclude suspected sensors check the status explicitly.
constexpr bool has_usable_temperature(SensorStatus status) {
    return status == SensorStatus::Valid || status == SensorStatus::DriftDetected ||
           status == SensorStatus::RateOfChangeExceeded;
}

const char* to_string(SensorStatus status);

}  // namespace thermolog
