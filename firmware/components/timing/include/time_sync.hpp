#pragma once

#include <cstdint>
#include <mutex>

#include "thermolog/acquisition/frame_assembler.hpp"
#include "thermolog/timing/clock_sync_model.hpp"

namespace thermolog::fw {

// Thread-safe wrapper around the shared ClockSyncModel: the SNTP callback
// feeds observations, the acquisition task maps monotonic sample times to
// UTC. Frames keep their monotonic timestamps regardless; UTC is derived and
// carries the model's status and uncertainty.
class SharedClock final : public ITimeMapper {
public:
    Mapping to_utc(std::int64_t monotonic_us) const override;
    bool observe(const ClockSyncModel::Observation& observation);
    bool synchronized() const;
    double drift_ppm() const;
    std::uint32_t observations() const;

private:
    mutable std::mutex mutex_;
    ClockSyncModel model_;
    std::uint32_t observations_ = 0;
};

// Starts SNTP; every completed synchronisation becomes one observation
// (monotonic time of the update, UTC from SNTP, the configured uncertainty).
void start_time_sync(SharedClock& clock, const char* server, std::uint32_t uncertainty_us);

}  // namespace thermolog::fw
