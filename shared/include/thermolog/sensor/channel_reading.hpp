#pragma once

#include <cstdint>

namespace thermolog {

// Hardware-level condition bits reported by a sensor driver for one channel.
namespace hw_flags {
inline constexpr std::uint16_t kNoData = 1U << 0;              // Driver could not produce a value.
inline constexpr std::uint16_t kCommunicationError = 1U << 1;  // Bus/CRC/protocol failure.
inline constexpr std::uint16_t kOpenCircuit = 1U << 2;         // Burn-out / open thermocouple.
inline constexpr std::uint16_t kShortCircuit = 1U << 3;        // Short to supply or ground.
inline constexpr std::uint16_t kSaturated = 1U << 4;           // ADC code pinned at a rail.
inline constexpr std::uint16_t kConversionRange = 1U << 5;     // Outside the thermocouple tables.
}  // namespace hw_flags

// What a driver hands to the acquisition pipeline for one channel of one
// frame. Temperatures are already linearised and cold-junction compensated
// (by the driver or by the front-end hardware) but not yet calibrated.
struct ChannelReading {
    double temperature_celsius = 0.0;

    // Monotonic count of genuinely new conversions for this channel. If it has
    // not advanced since the previous frame the value is a re-read of an old
    // conversion and is classified StaleReading, never counted as new data.
    std::uint32_t conversion_counter = 0;

    std::uint16_t hw_flags = 0;
};

}  // namespace thermolog
