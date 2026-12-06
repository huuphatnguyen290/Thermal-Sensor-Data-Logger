#include "thermolog/acquisition/frame_assembler.hpp"

namespace thermolog {

FrameAssembler::FrameAssembler(ISensorDriver& driver, const CalibrationTable& calibration,
                               SensorValidator& validator, const ITimeMapper* time_mapper)
    : driver_(driver), calibration_(calibration), validator_(validator), time_mapper_(time_mapper) {
}

void FrameAssembler::assemble(const DeadlineScheduler::Slot& slot, std::int64_t trigger_us,
                              AcquisitionFrame& frame) {
    scratch_ = DriverFrame{};
    scratch_.sample_timestamp_us = trigger_us;
    const bool driver_ok = driver_.read_frame(trigger_us, scratch_);
    if (!driver_ok) {
        ++counters_.driver_failures;
        for (auto& ch : scratch_.channels) {
            ch.hw_flags |= hw_flags::kCommunicationError;
        }
        scratch_.cold_junction_valid = false;
    }

    frame = AcquisitionFrame{};
    frame.sequence = slot.sequence;
    frame.scheduled_monotonic_us = slot.scheduled_us;
    frame.acquired_monotonic_us = scratch_.sample_timestamp_us;
    // Half the skew bounds the distance of any channel from the frame timestamp.
    frame.timestamp_uncertainty_us = scratch_.sample_uncertainty_us + scratch_.channel_skew_us / 2;
    if (driver_.is_simulated()) {
        frame.flags |= frame_flags::kSimulated;
    }
    if (slot.late) {
        frame.flags |= frame_flags::kDeadlineMissed;
        ++counters_.late_frames;
    }
    frame.cold_junction_mc = scratch_.cold_junction_valid
                                 ? to_millicelsius(scratch_.cold_junction_celsius)
                                 : kNoTemperature;

    for (std::size_t i = 0; i < kChannelCount; ++i) {
        const ChannelReading& reading = scratch_.channels[i];
        const ChannelCalibration& cal = calibration_.channel(i);
        const double calibrated = cal.apply(reading.temperature_celsius);
        const auto result =
            validator_.validate(i, cal.enabled, reading, calibrated, frame.acquired_monotonic_us);
        frame.temperatures_mc[i] = result.temperature_mc;
        frame.status[i] = result.status;
        ++counters_.readings_by_status[static_cast<std::size_t>(result.status)];
    }

    if (time_mapper_ != nullptr) {
        const ITimeMapper::Mapping m = time_mapper_->to_utc(frame.acquired_monotonic_us);
        frame.utc_timestamp_us = m.utc_us;
        frame.clock_status = m.status;
        frame.timestamp_uncertainty_us += m.uncertainty_us;
    }
    ++counters_.frames;
}

}  // namespace thermolog
