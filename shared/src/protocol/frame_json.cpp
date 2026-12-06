#include "thermolog/protocol/frame_json.hpp"

#include <cstdio>

#include "thermolog/protocol/identity.hpp"

namespace thermolog {
namespace {

void append_int(std::string& out, long long value) {
    char buf[24];
    const int n = std::snprintf(buf, sizeof(buf), "%lld", value);
    out.append(buf, static_cast<std::size_t>(n));
}

void append_uint(std::string& out, unsigned long long value) {
    char buf[24];
    const int n = std::snprintf(buf, sizeof(buf), "%llu", value);
    out.append(buf, static_cast<std::size_t>(n));
}

void append_header(std::string& out, std::string_view device_id, std::uint64_t boot_id) {
    char boot_text[kBootIdTextLength + 1];
    format_boot_id(boot_id, boot_text);
    out.append("{\"deviceId\":");
    append_json_string(out, device_id);
    out.append(",\"bootId\":\"");
    out.append(boot_text);
    out.push_back('"');
}

}  // namespace

void append_json_string(std::string& out, std::string_view text) {
    out.push_back('"');
    for (const char c : text) {
        switch (c) {
            case '"':
                out.append("\\\"");
                break;
            case '\\':
                out.append("\\\\");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out.append(buf);
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
}

std::string frame_to_json(std::string_view device_id, std::uint64_t boot_id,
                          const AcquisitionFrame& frame) {
    std::string out;
    out.reserve(640);
    append_header(out, device_id, boot_id);
    out.append(",\"type\":\"frame\",\"sequence\":");
    append_uint(out, frame.sequence);
    out.append(",\"scheduledMonotonicUs\":");
    append_int(out, frame.scheduled_monotonic_us);
    out.append(",\"acquiredMonotonicUs\":");
    append_int(out, frame.acquired_monotonic_us);
    out.append(",\"utcUs\":");
    if (frame.utc_timestamp_us == kUtcUnknown) {
        out.append("null");
    } else {
        append_int(out, frame.utc_timestamp_us);
    }
    out.append(",\"uncertaintyUs\":");
    append_uint(out, frame.timestamp_uncertainty_us);
    out.append(",\"clock\":\"");
    out.append(to_string(frame.clock_status));
    out.append("\",\"simulated\":");
    out.append((frame.flags & frame_flags::kSimulated) != 0 ? "true" : "false");
    out.append(",\"deadlineMissed\":");
    out.append((frame.flags & frame_flags::kDeadlineMissed) != 0 ? "true" : "false");
    out.append(",\"coldJunctionMc\":");
    if (frame.cold_junction_mc == kNoTemperature) {
        out.append("null");
    } else {
        append_int(out, frame.cold_junction_mc);
    }
    out.append(",\"validMask\":");
    append_uint(out, frame.valid_channel_mask());
    out.append(",\"faultMask\":");
    append_uint(out, frame.fault_channel_mask);
    out.append(",\"temperaturesMc\":[");
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        if (frame.temperatures_mc[i] == kNoTemperature) {
            out.append("null");
        } else {
            append_int(out, frame.temperatures_mc[i]);
        }
    }
    out.append("],\"status\":[");
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        out.push_back('"');
        out.append(to_string(frame.status[i]));
        out.push_back('"');
    }
    out.append("]}");
    return out;
}

std::string gap_to_json(std::string_view device_id, std::uint64_t boot_id, const GapRecord& gap) {
    std::string out;
    append_header(out, device_id, boot_id);
    out.append(",\"type\":\"gap\",\"firstSequence\":");
    append_uint(out, gap.first_sequence);
    out.append(",\"count\":");
    append_uint(out, gap.count);
    out.append(",\"reason\":\"");
    out.append(to_string(gap.reason));
    out.append("\"}");
    return out;
}

}  // namespace thermolog
