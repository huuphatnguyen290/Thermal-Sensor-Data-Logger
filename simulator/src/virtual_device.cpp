#include "thermolog/sim/virtual_device.hpp"

#include <random>

namespace thermolog::sim {

std::uint64_t random_boot_id() {
    std::random_device rd;
    std::uint64_t id = 0;
    while (id == 0) {
        id = (static_cast<std::uint64_t>(rd()) << 32U) ^ rd();
    }
    return id;
}

}  // namespace thermolog::sim
