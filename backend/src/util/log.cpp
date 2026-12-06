#include "thermolog/backend/log.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>

#include <unistd.h>

#include "thermolog/protocol/frame_json.hpp"

namespace thermolog::backend {
namespace {

std::atomic<int> g_level{static_cast<int>(LogLevel::Info)};

const char* level_name(LogLevel level) {
    switch (level) {
        case LogLevel::Debug:
            return "debug";
        case LogLevel::Info:
            return "info";
        case LogLevel::Warn:
            return "warn";
        case LogLevel::Error:
            return "error";
    }
    return "info";
}

}  // namespace

LogValue::LogValue(double v) : quoted(false) {
    if (!std::isfinite(v)) {
        text = "null";
        return;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.6g", v);
    text = buf;
}

void set_log_level(LogLevel level) {
    g_level.store(static_cast<int>(level));
}

std::int64_t now_utc_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}

void log(LogLevel level, std::string_view event, std::initializer_list<LogField> fields) {
    if (static_cast<int>(level) < g_level.load()) {
        return;
    }
    const std::int64_t us = now_utc_us();
    const std::time_t seconds = static_cast<std::time_t>(us / 1'000'000);
    std::tm tm{};
    gmtime_r(&seconds, &tm);
    char ts[96];
    std::snprintf(ts, sizeof(ts), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                  static_cast<int>((us / 1000) % 1000));

    std::string line = "{\"ts\":\"";
    line += ts;
    line += "\",\"level\":\"";
    line += level_name(level);
    line += "\",\"event\":";
    append_json_string(line, event);
    for (const auto& [key, value] : fields) {
        line += ',';
        append_json_string(line, key);
        line += ':';
        if (value.quoted) {
            append_json_string(line, value.text);
        } else {
            line += value.text;
        }
    }
    line += "}\n";
    // One write() per line keeps concurrent log lines intact.
    const ssize_t ignored = ::write(STDERR_FILENO, line.data(), line.size());
    (void)ignored;
}

}  // namespace thermolog::backend
