#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "thermolog/protocol/frame.hpp"

namespace thermolog {

// Human-readable JSON rendering of records for logs, debugging tools and the
// monitoring API. The binary record format remains the source of truth; this
// is not parsed back anywhere.
//
// Temperatures are emitted as integer millidegrees (`temperaturesMc`) so no
// precision is invented or lost; channels without a value are `null`.
std::string frame_to_json(std::string_view device_id, std::uint64_t boot_id,
                          const AcquisitionFrame& frame);
std::string gap_to_json(std::string_view device_id, std::uint64_t boot_id, const GapRecord& gap);

// Appends `text` to `out` as a JSON string literal (quotes and escapes).
void append_json_string(std::string& out, std::string_view text);

}  // namespace thermolog
