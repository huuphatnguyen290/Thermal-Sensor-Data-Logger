#include "thermolog/sensor/calibration.hpp"

#include <cmath>
#include <limits>

namespace thermolog {

const char* to_string(CalibrationStatus status) {
    switch (status) {
        case CalibrationStatus::Uncalibrated:
            return "uncalibrated";
        case CalibrationStatus::Calibrated:
            return "calibrated";
        case CalibrationStatus::Provisional:
            return "provisional";
        case CalibrationStatus::Expired:
            return "expired";
    }
    return "unknown";
}

const char* to_string(SensorType type) {
    switch (type) {
        case SensorType::TypeK:
            return "K";
    }
    return "unknown";
}

std::int32_t ChannelCalibration::apply_millicelsius(std::int32_t measured_mc) const {
    if (measured_mc == kNoTemperature) {
        return kNoTemperature;
    }
    const double corrected =
        gain * static_cast<double>(measured_mc) + offset_celsius * 1000.0;
    // Clamp away from the sentinel so a corrected value can never be mistaken
    // for "no value".
    constexpr double kMin = static_cast<double>(std::numeric_limits<std::int32_t>::min()) + 1.0;
    constexpr double kMax = static_cast<double>(std::numeric_limits<std::int32_t>::max());
    return static_cast<std::int32_t>(std::lround(std::fmin(std::fmax(corrected, kMin), kMax)));
}

CalibrationTable::CalibrationTable() {
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        channels_[i].channel_id = static_cast<std::uint8_t>(i);
        channels_[i].name = "S" + std::string(i + 1 < 10 ? "0" : "") + std::to_string(i + 1);
    }
}

std::uint16_t CalibrationTable::enabled_mask() const {
    std::uint16_t mask = 0;
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        if (channels_[i].enabled) {
            mask = static_cast<std::uint16_t>(mask | (1U << i));
        }
    }
    return mask;
}

namespace {

bool parse_status(const std::string& text, CalibrationStatus& out) {
    if (text == "uncalibrated") {
        out = CalibrationStatus::Uncalibrated;
    } else if (text == "calibrated") {
        out = CalibrationStatus::Calibrated;
    } else if (text == "provisional") {
        out = CalibrationStatus::Provisional;
    } else if (text == "expired") {
        out = CalibrationStatus::Expired;
    } else {
        return false;
    }
    return true;
}

bool parse_channel(const JsonValue& entry, ChannelCalibration& cal, std::string& error) {
    if (entry.get_string("sensorType", "K") != "K") {
        error = "only Type K thermocouples are supported";
        return false;
    }
    cal.sensor_type = SensorType::TypeK;
    cal.name = entry.get_string("name", cal.name);
    cal.enabled = entry.get_bool("enabled", true);
    cal.offset_celsius = entry.get_number("offsetCelsius", 0.0);
    cal.gain = entry.get_number("gain", 1.0);
    if (!(cal.gain >= kMinCalibrationGain && cal.gain <= kMaxCalibrationGain)) {
        error = "gain outside plausible range";
        return false;
    }
    if (!(std::fabs(cal.offset_celsius) <= kMaxCalibrationOffsetCelsius)) {
        error = "offset outside plausible range";
        return false;
    }

    const JsonValue* meta = entry.find("calibration");
    if (meta == nullptr) {
        cal.status = (cal.gain == 1.0 && cal.offset_celsius == 0.0)
                         ? CalibrationStatus::Uncalibrated
                         : CalibrationStatus::Provisional;
        return true;
    }
    if (!meta->is_object()) {
        error = "calibration metadata must be an object";
        return false;
    }
    cal.calibration_date = meta->get_string("date", "");
    cal.method = meta->get_string("method", "");
    if (const JsonValue* ref = meta->find("referenceTemperatureCelsius");
        ref != nullptr && ref->is_number()) {
        cal.reference_temperature_celsius = ref->as_number();
        cal.has_reference_temperature = true;
    }
    if (const JsonValue* range = meta->find("rangeCelsius"); range != nullptr) {
        const auto& values = range->as_array();
        if (values.size() != 2 || !values[0].is_number() || !values[1].is_number() ||
            values[0].as_number() >= values[1].as_number()) {
            error = "rangeCelsius must be [min, max] with min < max";
            return false;
        }
        cal.range_min_celsius = values[0].as_number();
        cal.range_max_celsius = values[1].as_number();
    }
    if (!parse_status(meta->get_string("status", "provisional"), cal.status)) {
        error = "unknown calibration status";
        return false;
    }
    if (cal.status == CalibrationStatus::Calibrated && cal.calibration_date.empty()) {
        error = "calibrated channels must record a calibration date";
        return false;
    }
    return true;
}

}  // namespace

bool CalibrationTable::load_json(const JsonValue& document, std::string& error) {
    const JsonValue* list = document.find("channels");
    if (list == nullptr || !list->is_array()) {
        error = "missing \"channels\" array";
        return false;
    }
    CalibrationTable updated = *this;
    std::uint32_t seen = 0;
    for (const JsonValue& entry : list->as_array()) {
        bool ok = true;
        const std::int64_t id = entry.get_int("channelId", -1, &ok);
        if (!ok || id < 0 || id >= static_cast<std::int64_t>(kChannelCount)) {
            error = "channelId must be an integer 0..15";
            return false;
        }
        if ((seen & (1U << id)) != 0) {
            error = "duplicate channelId " + std::to_string(id);
            return false;
        }
        seen |= 1U << id;
        ChannelCalibration cal = updated.channels_[static_cast<std::size_t>(id)];
        if (!parse_channel(entry, cal, error)) {
            error = "channel " + std::to_string(id) + ": " + error;
            return false;
        }
        updated.channels_[static_cast<std::size_t>(id)] = std::move(cal);
    }
    *this = std::move(updated);
    return true;
}

}  // namespace thermolog
