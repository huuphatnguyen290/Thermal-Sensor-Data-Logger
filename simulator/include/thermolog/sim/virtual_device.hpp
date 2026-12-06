#pragma once

#include <cstdint>
#include <utility>

#include "thermolog/device/device_pipeline.hpp"

namespace thermolog::sim {

// Fixed linear mapping from the device monotonic clock to UTC. Used by the
// virtual device in place of an SNTP-disciplined ClockSyncModel: the host
// clock is the reference, and in accelerated runs the UTC timeline is
// synthetic (frames are flagged kAcceleratedTime).
class LinearTimeMapper final : public ITimeMapper {
public:
    LinearTimeMapper(std::int64_t utc_minus_monotonic_us, std::uint32_t uncertainty_us,
                     ClockSyncStatus status)
        : offset_us_(utc_minus_monotonic_us), uncertainty_us_(uncertainty_us), status_(status) {}

    Mapping to_utc(std::int64_t monotonic_us) const override {
        return {monotonic_us + offset_us_, uncertainty_us_, status_};
    }

private:
    std::int64_t offset_us_;
    std::uint32_t uncertainty_us_;
    ClockSyncStatus status_;
};

using VirtualDeviceConfig = DevicePipelineConfig;
using VirtualDeviceStats = DevicePipelineStats;

std::uint64_t random_boot_id();

// The firmware's data path (DevicePipeline) on a host, with a random boot id
// when none is configured. Everything else is the shared implementation.
class VirtualDevice : public DevicePipeline {
public:
    VirtualDevice(VirtualDeviceConfig config, ISensorDriver& driver,
                  const CalibrationTable& calibration, const ITimeMapper* time_mapper = nullptr)
        : DevicePipeline(with_boot_id(std::move(config)), driver, calibration, time_mapper) {}

private:
    static VirtualDeviceConfig with_boot_id(VirtualDeviceConfig config) {
        if (config.boot_id == 0) {
            config.boot_id = random_boot_id();
        }
        return config;
    }
};

}  // namespace thermolog::sim
