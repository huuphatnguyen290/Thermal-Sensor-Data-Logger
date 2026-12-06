#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace thermolog {

// Device identifiers appear in MQTT topics and database keys, so they are
// restricted to a topic-safe alphabet: [A-Za-z0-9_-], 1..32 characters.
inline constexpr std::size_t kMaxDeviceIdLength = 32;

bool is_valid_device_id(std::string_view id);

// A boot id is a 64-bit random value chosen at power-up. Together with the
// per-boot sequence number it forms a stable frame identity:
//   (device_id, boot_id, sequence)
// Text form is exactly 16 lowercase hex digits.
inline constexpr std::size_t kBootIdTextLength = 16;

// Writes 16 hex digits plus NUL into `out` (must hold 17 bytes).
void format_boot_id(std::uint64_t boot_id, char* out);
bool parse_boot_id(std::string_view text, std::uint64_t& out);

}  // namespace thermolog
