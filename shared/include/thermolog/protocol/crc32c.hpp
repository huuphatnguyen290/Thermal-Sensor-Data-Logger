#pragma once

#include <cstddef>
#include <cstdint>

namespace thermolog {

// CRC-32C (Castagnoli, reflected polynomial 0x82F63B78), as used by iSCSI and
// ext4. Table driven so it is cheap enough to run on every journal record on
// the ESP32. Chain calls by passing the previous result as `crc`.
std::uint32_t crc32c(const void* data, std::size_t length, std::uint32_t crc = 0);

}  // namespace thermolog
