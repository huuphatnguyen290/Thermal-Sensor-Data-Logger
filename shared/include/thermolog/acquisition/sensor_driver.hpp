#pragma once

#include <array>
#include <cstdint>

#include "thermolog/protocol/frame.hpp"
#include "thermolog/sensor/channel_reading.hpp"

namespace thermolog {

// Everything a driver produces for one acquisition slot.
struct DriverFrame {
    std::array<ChannelReading, kChannelCount> channels{};

    // Cold-junction (terminal block) temperature used for compensation, if
    // the driver measured one. Reported in the frame for traceability.
    double cold_junction_celsius = 0.0;
    bool cold_junction_valid = false;

    // Best estimate of when the physical sample was taken, on the device
    // monotonic clock, and a bound on the error of that estimate. For a
    // delta-sigma ADC this accounts for the digital filter group delay and
    // the averaging window, not just the instant the SPI read happened.
    std::int64_t sample_timestamp_us = 0;
    std::uint32_t sample_uncertainty_us = 0;

    // Worst-case time between the earliest and latest channel sample in this
    // frame (inter-channel skew). Zero for simultaneous-sampling ADCs.
    std::uint32_t channel_skew_us = 0;
};

// Hardware abstraction for a 16-channel thermocouple front end. The physical
// ADC driver and the simulated driver both implement this, and everything
// downstream (calibration, validation, framing, storage, transport) is shared.
class ISensorDriver {
public:
    virtual ~ISensorDriver() = default;

    virtual bool initialize() = 0;

    // Produce readings for the slot triggered at `trigger_timestamp_us`.
    // Must not block for longer than a fraction of the acquisition period.
    // Returns false only if the driver could not run at all; per-channel
    // problems are reported through ChannelReading::hw_flags.
    virtual bool read_frame(std::int64_t trigger_timestamp_us, DriverFrame& out) = 0;

    // True for simulated drivers; frames are then tagged frame_flags::kSimulated
    // so simulated data can never be mistaken for physical measurements.
    virtual bool is_simulated() const = 0;

    virtual const char* name() const = 0;
};

}  // namespace thermolog
