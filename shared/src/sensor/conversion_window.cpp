#include "thermolog/sensor/conversion_window.hpp"

#include <cmath>

#include "thermolog/sensor/thermocouple.hpp"

namespace thermolog {

void ConversionWindow::add(std::size_t first_channel, const std::int32_t* codes, std::size_t count,
                           bool crc_ok, std::int64_t /*drdy_us*/) {
    for (std::size_t i = 0; i < count && first_channel + i < kChannelCount; ++i) {
        ChannelSum& ch = current_.channels[first_channel + i];
        if (!crc_ok) {
            ch.crc_error = true;
            continue;
        }
        const std::int32_t code = codes[i];
        if (code >= scale_.max_code()) {
            ch.saturated_high = true;
        } else if (code <= scale_.min_code()) {
            ch.saturated_low = true;
        }
        ch.code_sum += code;
        ++ch.count;
    }
}

void ConversionWindow::mark_conversion(std::int64_t drdy_us) {
    if (current_.conversions == 0) {
        current_.first_us = drdy_us;
    }
    current_.last_us = drdy_us;
    ++current_.conversions;
}

ConversionWindow::Snapshot ConversionWindow::take() {
    Snapshot s = current_;
    current_ = Snapshot{};
    return s;
}

void convert_window(const ConversionWindow::Snapshot& window, const ThermocoupleFrontEnd& fe,
                    double cold_junction_c, bool cold_junction_valid,
                    std::array<std::uint32_t, kChannelCount>& conversion_counters,
                    std::array<ChannelReading, kChannelCount>& readings,
                    std::int64_t& sample_timestamp_us, std::uint32_t& sample_uncertainty_us) {
    if (window.conversions == 0) {
        // Nothing new was converted: never re-report an old value.
        for (ChannelReading& r : readings) {
            r = ChannelReading{};
            r.hw_flags = hw_flags::kNoData;
        }
        return;
    }
    const double half_window_us = static_cast<double>(window.last_us - window.first_us) / 2.0;
    sample_timestamp_us = window.first_us + static_cast<std::int64_t>(
                                                std::llround(half_window_us - fe.group_delay_us));
    sample_uncertainty_us =
        static_cast<std::uint32_t>(std::lround(std::ceil(half_window_us))) + fe.drdy_latency_us;

    const double mv_per_code = fe.scale.millivolts_per_code();
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        const ConversionWindow::ChannelSum& sum = window.channels[ch];
        ChannelReading& r = readings[ch];
        r = ChannelReading{};
        if (sum.count == 0) {
            // Every frame for this channel failed its CRC (or it is unused).
            r.hw_flags = sum.crc_error ? hw_flags::kCommunicationError : hw_flags::kNoData;
            r.conversion_counter = conversion_counters[ch];
            continue;
        }
        conversion_counters[ch] += sum.count;
        r.conversion_counter = conversion_counters[ch];
        if (sum.saturated_high) {
            r.hw_flags |= hw_flags::kSaturated;
            if (fe.open_circuit_pulls_high) {
                r.hw_flags |= hw_flags::kOpenCircuit;
            }
        }
        if (sum.saturated_low) {
            r.hw_flags |= hw_flags::kSaturated;
        }
        if (!cold_junction_valid) {
            r.hw_flags |= hw_flags::kNoData;  // Cannot compensate without the reference.
            continue;
        }
        const double mean_code = static_cast<double>(sum.code_sum) / static_cast<double>(sum.count);
        double temperature = 0.0;
        if (type_k_compensated_temperature(mean_code * mv_per_code, cold_junction_c, temperature) !=
            ConversionStatus::Ok) {
            r.hw_flags |= hw_flags::kConversionRange;
            continue;
        }
        r.temperature_celsius = temperature;
    }
}

}  // namespace thermolog
