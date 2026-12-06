#include "thermolog/backend/api/params.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>

namespace thermolog::backend::api {

namespace {

constexpr std::int64_t kUsPerSecond = 1'000'000;
constexpr std::int64_t kSecondsPerDay = 86'400;

// Howard Hinnant's days_from_civil / civil_from_days (proleptic Gregorian).
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned mp = m > 2 ? m - 3 : m + 9;  // March-based month.
    const unsigned doy = (153 * mp + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

void civil_from_days(std::int64_t z, std::int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<std::int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2 ? 1 : 0;
}

bool digits(std::string_view text, std::size_t pos, std::size_t n, unsigned& out) {
    if (pos + n > text.size()) {
        return false;
    }
    out = 0;
    for (std::size_t i = pos; i < pos + n; ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        out = out * 10 + static_cast<unsigned>(text[i] - '0');
    }
    return true;
}

bool is_leap(std::int64_t y) {
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

unsigned days_in_month(std::int64_t y, unsigned m) {
    static constexpr unsigned kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && is_leap(y) ? 29 : kDays[m - 1];
}

}  // namespace

std::optional<std::int64_t> parse_utc_time(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    if (text.find('T') == std::string_view::npos) {
        return parse_int(text, 0, std::int64_t{253402300799} * kUsPerSecond);
    }
    // YYYY-MM-DDTHH:MM:SS[.f{1,6}](Z|+00:00)
    unsigned year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!digits(text, 0, 4, year) || text.size() < 19 || text[4] != '-' ||
        !digits(text, 5, 2, month) || text[7] != '-' || !digits(text, 8, 2, day) ||
        text[10] != 'T' || !digits(text, 11, 2, hour) || text[13] != ':' ||
        !digits(text, 14, 2, minute) || text[16] != ':' || !digits(text, 17, 2, second)) {
        return std::nullopt;
    }
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > days_in_month(year, month) ||
        hour > 23 || minute > 59 || second > 59) {
        return std::nullopt;
    }
    std::size_t pos = 19;
    std::int64_t fraction_us = 0;
    if (pos < text.size() && text[pos] == '.') {
        ++pos;
        std::size_t n = 0;
        std::int64_t scale = 100'000;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            if (++n > 6) {
                return std::nullopt;  // Sub-microsecond precision is not representable.
            }
            fraction_us += (text[pos] - '0') * scale;
            scale /= 10;
            ++pos;
        }
        if (n == 0) {
            return std::nullopt;
        }
    }
    const std::string_view zone = text.substr(pos);
    if (zone != "Z" && zone != "+00:00") {
        return std::nullopt;  // Only UTC: the API never guesses a local zone.
    }
    const std::int64_t days = days_from_civil(year, month, day);
    return (days * kSecondsPerDay + hour * 3600 + minute * 60 + second) * kUsPerSecond +
           fraction_us;
}

std::string format_utc_time(std::int64_t utc_us) {
    std::int64_t seconds = utc_us / kUsPerSecond;
    std::int64_t micros = utc_us % kUsPerSecond;
    if (micros < 0) {
        micros += kUsPerSecond;
        --seconds;
    }
    std::int64_t days = seconds / kSecondsPerDay;
    std::int64_t rem = seconds % kSecondsPerDay;
    if (rem < 0) {
        rem += kSecondsPerDay;
        --days;
    }
    std::int64_t y = 0;
    unsigned m = 0, d = 0;
    civil_from_days(days, y, m, d);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%04lld-%02u-%02uT%02lld:%02lld:%02lld.%06lldZ",
                  static_cast<long long>(y), m, d, static_cast<long long>(rem / 3600),
                  static_cast<long long>((rem / 60) % 60), static_cast<long long>(rem % 60),
                  static_cast<long long>(micros));
    return buf;
}

std::optional<std::uint16_t> parse_channel_mask(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    std::uint16_t mask = 0;
    while (true) {
        const std::size_t comma = text.find(',');
        const std::string_view item = text.substr(0, comma);
        const std::size_t dash = item.find('-');
        const auto first = parse_int(item.substr(0, dash), 0, 15);
        const auto last =
            dash == std::string_view::npos ? first : parse_int(item.substr(dash + 1), 0, 15);
        if (!first || !last || *last < *first) {
            return std::nullopt;
        }
        for (std::int64_t ch = *first; ch <= *last; ++ch) {
            mask = static_cast<std::uint16_t>(mask | (1U << ch));
        }
        if (comma == std::string_view::npos) {
            return mask;
        }
        text.remove_prefix(comma + 1);
    }
}

std::optional<std::int64_t> parse_int(std::string_view text, std::int64_t min, std::int64_t max) {
    if (text.empty() || text.front() == '+') {
        return std::nullopt;
    }
    std::int64_t value = 0;
    const auto r = std::from_chars(text.data(), text.data() + text.size(), value);
    if (r.ec != std::errc{} || r.ptr != text.data() + text.size() || value < min || value > max) {
        return std::nullopt;
    }
    return value;
}

std::optional<std::int64_t> parse_seconds(std::string_view text, std::int64_t min_us,
                                          std::int64_t max_us) {
    if (text.empty() || text.front() == '+' || text.front() == '-') {
        return std::nullopt;
    }
    double seconds = 0.0;
    const auto r = std::from_chars(text.data(), text.data() + text.size(), seconds);
    if (r.ec != std::errc{} || r.ptr != text.data() + text.size() || !std::isfinite(seconds)) {
        return std::nullopt;
    }
    const double us = std::round(seconds * 1e6);
    if (us < static_cast<double>(min_us) || us > static_cast<double>(max_us)) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(us);
}

std::string encode_cursor(const FrameCursor& cursor) {
    return std::to_string(cursor.utc_us) + "." + std::to_string(cursor.boot_key) + "." +
           std::to_string(cursor.sequence);
}

std::optional<FrameCursor> decode_cursor(std::string_view text) {
    const std::size_t a = text.find('.');
    const std::size_t b = a == std::string_view::npos ? a : text.find('.', a + 1);
    if (b == std::string_view::npos) {
        return std::nullopt;
    }
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    const auto utc = parse_int(text.substr(0, a), 0, kMax);
    const auto boot = parse_int(text.substr(a + 1, b - a - 1), 0, kMax);
    const auto seq = parse_int(text.substr(b + 1), 0, kMax);
    if (!utc || !boot || !seq) {
        return std::nullopt;
    }
    return FrameCursor{*utc, *boot, *seq};
}

}  // namespace thermolog::backend::api
