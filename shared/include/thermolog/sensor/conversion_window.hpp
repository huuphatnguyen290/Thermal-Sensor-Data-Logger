#pragma once

// Turns the continuous conversions of a delta-sigma ADC front end into one
// reading per channel per acquisition frame.
//
// At OSR 16256 the ADS131M08 delivers ~252 conversions per second, so a
// 100 ms frame spans ~25 genuinely new conversions per channel. They are
// averaged (a further noise reduction on top of the sinc3 filter), and the
// frame is timestamped at the centre of the averaging window minus the
// filter group delay. A frame with no new conversion reports kNoData rather
// than repeating the previous value.

#include <array>
#include <cstdint>

#include "thermolog/protocol/frame.hpp"
#include "thermolog/sensor/adc_scaling.hpp"
#include "thermolog/sensor/channel_reading.hpp"

namespace thermolog {

// Not thread-safe: the firmware guards it with a spinlock shared by the
// conversion reader and the acquisition task.
class ConversionWindow {
public:
    struct ChannelSum {
        std::int64_t code_sum = 0;
        std::uint32_t count = 0;
        bool saturated_high = false;
        bool saturated_low = false;
        bool crc_error = false;
    };

    struct Snapshot {
        std::array<ChannelSum, kChannelCount> channels{};
        std::uint32_t conversions = 0;  // Conversion events in the window.
        std::int64_t first_us = 0;      // Data-ready time of the first one.
        std::int64_t last_us = 0;       // And of the last one.
    };

    explicit ConversionWindow(const AdcScale& scale) : scale_(scale) {}

    // One conversion event (data-ready at `drdy_us`) for channels
    // [first_channel, first_channel + count). A frame failing its CRC marks
    // the channels but contributes no codes.
    void add(std::size_t first_channel, const std::int32_t* codes, std::size_t count,
             bool crc_ok, std::int64_t drdy_us);

    // Marks a new conversion event; call once per data-ready even when two
    // ADCs report it (they share CLKIN and SYNC).
    void mark_conversion(std::int64_t drdy_us);

    // Returns the window collected so far and starts a new one.
    Snapshot take();

private:
    AdcScale scale_;
    Snapshot current_;
};

struct ThermocoupleFrontEnd {
    AdcScale scale;
    // A thermocouple bias network pulls an open input to the positive rail,
    // so positive saturation is reported as an open circuit.
    bool open_circuit_pulls_high = true;
    // Sinc3 group delay of the configured OSR, subtracted from the window
    // centre to estimate when the input was actually sampled.
    double group_delay_us = 0.0;
    // Bound on data-ready interrupt latency (ISR entry to timestamp).
    std::uint32_t drdy_latency_us = 50;
};

// Converts a snapshot into per-channel readings (cold-junction compensated
// Type K temperatures) plus the frame's sample time and its uncertainty.
// `conversion_counters` keeps per-channel running totals across frames.
void convert_window(const ConversionWindow::Snapshot& window, const ThermocoupleFrontEnd& fe,
                    double cold_junction_c, bool cold_junction_valid,
                    std::array<std::uint32_t, kChannelCount>& conversion_counters,
                    std::array<ChannelReading, kChannelCount>& readings,
                    std::int64_t& sample_timestamp_us, std::uint32_t& sample_uncertainty_us);

}  // namespace thermolog
