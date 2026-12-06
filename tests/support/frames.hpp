#pragma once

#include "thermolog/protocol/frame.hpp"

namespace thermolog::test {

// Deterministic synthetic frame for storage/transport tests.
inline AcquisitionFrame make_frame(std::uint64_t sequence) {
    AcquisitionFrame f;
    f.sequence = sequence;
    f.scheduled_monotonic_us = static_cast<std::int64_t>(sequence) * 100'000;
    f.acquired_monotonic_us = f.scheduled_monotonic_us + 120;
    f.flags = frame_flags::kSimulated;
    f.cold_junction_mc = 23'000;
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        f.temperatures_mc[i] = 20'000 + static_cast<std::int32_t>(i) * 100 +
                               static_cast<std::int32_t>(sequence % 1000);
        f.status[i] = SensorStatus::Valid;
    }
    return f;
}

}  // namespace thermolog::test
