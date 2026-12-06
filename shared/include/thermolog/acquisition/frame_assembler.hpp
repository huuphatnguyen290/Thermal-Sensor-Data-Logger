#pragma once

#include <array>
#include <cstdint>

#include "thermolog/acquisition/deadline_scheduler.hpp"
#include "thermolog/acquisition/sensor_driver.hpp"
#include "thermolog/protocol/frame.hpp"
#include "thermolog/sensor/calibration.hpp"
#include "thermolog/sensor/validation.hpp"

namespace thermolog {

// Maps device monotonic time to UTC. Implemented by the clock synchronisation
// model; the assembler only needs the mapping, not how it was obtained.
class ITimeMapper {
public:
    virtual ~ITimeMapper() = default;

    struct Mapping {
        std::int64_t utc_us = kUtcUnknown;
        std::uint32_t uncertainty_us = 0;  // Added to the sample-time uncertainty.
        ClockSyncStatus status = ClockSyncStatus::Unsynchronized;
    };

    virtual Mapping to_utc(std::int64_t monotonic_us) const = 0;
};

// Per-status reading counters, kept separately from missing frames so invalid
// sensor data, acquisition loss and transport loss are never conflated.
struct AcquisitionCounters {
    std::uint64_t frames = 0;
    std::uint64_t driver_failures = 0;
    std::uint64_t late_frames = 0;
    std::array<std::uint64_t, kMaxSensorStatusValue + 1> readings_by_status{};
};

// Turns one scheduled slot into a complete AcquisitionFrame:
//   driver readings -> calibration -> validation -> timestamps -> frame.
// Runs in the acquisition task; performs no allocation and no I/O beyond the
// driver call.
class FrameAssembler {
public:
    FrameAssembler(ISensorDriver& driver, const CalibrationTable& calibration,
                   SensorValidator& validator, const ITimeMapper* time_mapper = nullptr);

    // Always produces a frame for the slot. If the driver fails entirely every
    // channel is marked CommunicationError; the frame is still emitted so the
    // slot is accounted for.
    void assemble(const DeadlineScheduler::Slot& slot, std::int64_t trigger_us,
                  AcquisitionFrame& frame);

    const AcquisitionCounters& counters() const { return counters_; }
    void set_time_mapper(const ITimeMapper* mapper) { time_mapper_ = mapper; }

private:
    ISensorDriver& driver_;
    const CalibrationTable& calibration_;
    SensorValidator& validator_;
    const ITimeMapper* time_mapper_;
    AcquisitionCounters counters_;
    DriverFrame scratch_;
};

}  // namespace thermolog
