#pragma once

// Validation of monitoring API query parameters. Every parser returns an
// error message instead of guessing: a typo in a filter must not silently
// widen a query.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace thermolog::backend::api {

// UTC timestamp in microseconds since the Unix epoch, from either an integer
// ("1765000000000000") or ISO 8601 in UTC ("2026-12-06T10:15:30Z", optional
// fraction up to microseconds, "Z" or "+00:00").
std::optional<std::int64_t> parse_utc_time(std::string_view text);

// "2026-12-06T10:15:30.250000Z" (always six fraction digits).
std::string format_utc_time(std::int64_t utc_us);

// Channel list such as "0,3,5-7" into a 16-bit mask. Rejects empty items,
// reversed ranges and channels outside 0..15.
std::optional<std::uint16_t> parse_channel_mask(std::string_view text);

std::optional<std::int64_t> parse_int(std::string_view text, std::int64_t min, std::int64_t max);

// Positive duration in seconds ("10", "0.5") to whole microseconds.
std::optional<std::int64_t> parse_seconds(std::string_view text, std::int64_t min_us,
                                          std::int64_t max_us);

// Keyset pagination position for time-ordered frames. Opaque to clients.
struct FrameCursor {
    std::int64_t utc_us = 0;
    std::int64_t boot_key = 0;
    std::int64_t sequence = 0;
};
std::string encode_cursor(const FrameCursor& cursor);
std::optional<FrameCursor> decode_cursor(std::string_view text);

}  // namespace thermolog::backend::api
