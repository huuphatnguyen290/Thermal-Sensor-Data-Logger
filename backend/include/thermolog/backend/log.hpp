#pragma once

#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

namespace thermolog::backend {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

// A log field value: rendered as a JSON number or string.
struct LogValue {
    LogValue(std::int64_t v) : text(std::to_string(v)), quoted(false) {}   // NOLINT
    LogValue(std::uint64_t v) : text(std::to_string(v)), quoted(false) {}  // NOLINT
    LogValue(int v) : text(std::to_string(v)), quoted(false) {}            // NOLINT
    LogValue(unsigned v) : text(std::to_string(v)), quoted(false) {}       // NOLINT
    LogValue(double v);                                                    // NOLINT
    LogValue(bool v) : text(v ? "true" : "false"), quoted(false) {}        // NOLINT
    LogValue(const char* v) : text(v), quoted(true) {}                     // NOLINT
    LogValue(std::string v) : text(std::move(v)), quoted(true) {}          // NOLINT
    LogValue(std::string_view v) : text(v), quoted(true) {}                // NOLINT

    std::string text;
    bool quoted;
};

using LogField = std::pair<const char*, LogValue>;

// Structured logging: one JSON object per line on stderr, e.g.
//   {"ts":"2026-12-05T21:14:03.120Z","level":"info","event":"tx_committed","frames":50}
// Thread-safe. Lines are written with a single write so they do not interleave.
void set_log_level(LogLevel level);
void log(LogLevel level, std::string_view event, std::initializer_list<LogField> fields = {});

inline void log_info(std::string_view event, std::initializer_list<LogField> fields = {}) {
    log(LogLevel::Info, event, fields);
}
inline void log_warn(std::string_view event, std::initializer_list<LogField> fields = {}) {
    log(LogLevel::Warn, event, fields);
}
inline void log_error(std::string_view event, std::initializer_list<LogField> fields = {}) {
    log(LogLevel::Error, event, fields);
}

// Current wall-clock time in microseconds since the Unix epoch.
std::int64_t now_utc_us();

}  // namespace thermolog::backend
