#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "thermolog/protocol/frame.hpp"
#include "thermolog/util/json.hpp"

namespace thermolog {

enum class SensorType : std::uint8_t {
    TypeK = 0,
};

enum class CalibrationStatus : std::uint8_t {
    Uncalibrated = 0,  // Nominal gain 1 / offset 0; accuracy is the thermocouple tolerance.
    Calibrated = 1,    // Correction derived from a documented comparison.
    Provisional = 2,   // Correction applied but not yet verified.
    Expired = 3,       // Correction older than its validity period; still applied.
};

const char* to_string(CalibrationStatus status);
const char* to_string(SensorType type);

// Linear per-channel correction applied in the temperature domain after
// thermocouple conversion and cold-junction compensation:
//   corrected = gain * measured + offset
//
// Channel ids are 0-based (channel 0 is labelled S01).
struct ChannelCalibration {
    std::uint8_t channel_id = 0;
    SensorType sensor_type = SensorType::TypeK;
    std::string name;
    bool enabled = true;
    double offset_celsius = 0.0;
    double gain = 1.0;

    // Metadata describing where the correction came from. The correction is
    // only claimed to be valid within [range_min_celsius, range_max_celsius].
    std::string calibration_date;  // ISO-8601 date, empty if never calibrated.
    std::string method;
    double reference_temperature_celsius = 0.0;
    bool has_reference_temperature = false;
    double range_min_celsius = -200.0;
    double range_max_celsius = 1372.0;
    CalibrationStatus status = CalibrationStatus::Uncalibrated;

    double apply(double measured_celsius) const { return gain * measured_celsius + offset_celsius; }

    // Applies the correction to a fixed-point value. kNoTemperature passes
    // through untouched.
    std::int32_t apply_millicelsius(std::int32_t measured_mc) const;

    bool in_calibrated_range(double celsius) const {
        return celsius >= range_min_celsius && celsius <= range_max_celsius;
    }
};

// Plausibility limits for loaded corrections. A gain or offset outside these
// bounds indicates a configuration error rather than a real sensor deviation.
inline constexpr double kMinCalibrationGain = 0.9;
inline constexpr double kMaxCalibrationGain = 1.1;
inline constexpr double kMaxCalibrationOffsetCelsius = 10.0;

class CalibrationTable {
public:
    CalibrationTable();

    const ChannelCalibration& channel(std::size_t index) const { return channels_.at(index); }
    ChannelCalibration& channel(std::size_t index) { return channels_.at(index); }

    // Parses
    //   {"channels": [{"channelId": 3, "sensorType": "K", "offsetCelsius": -0.15,
    //                  "gain": 1.002, "enabled": true,
    //                  "calibration": {"date": "...", "referenceTemperatureCelsius": 100,
    //                                  "method": "...", "rangeCelsius": [0, 400],
    //                                  "status": "calibrated"}}]}
    // Channels not listed keep nominal (uncalibrated) settings. Returns false
    // and fills `error` on any invalid entry; the table is left unchanged.
    bool load_json(const JsonValue& document, std::string& error);

    std::uint16_t enabled_mask() const;

private:
    std::array<ChannelCalibration, kChannelCount> channels_;
};

}  // namespace thermolog
