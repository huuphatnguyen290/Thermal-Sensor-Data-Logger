#include "thermolog/protocol/identity.hpp"

namespace thermolog {

bool is_valid_device_id(std::string_view id) {
    if (id.empty() || id.size() > kMaxDeviceIdLength) {
        return false;
    }
    for (const char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

void format_boot_id(std::uint64_t boot_id, char* out) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < kBootIdTextLength; ++i) {
        const auto shift = 4U * static_cast<unsigned>(kBootIdTextLength - 1 - i);
        out[i] = kHex[(boot_id >> shift) & 0xFU];
    }
    out[kBootIdTextLength] = '\0';
}

bool parse_boot_id(std::string_view text, std::uint64_t& out) {
    if (text.size() != kBootIdTextLength) {
        return false;
    }
    std::uint64_t value = 0;
    for (const char c : text) {
        std::uint64_t digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<std::uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<std::uint64_t>(c - 'a' + 10);
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }
    out = value;
    return true;
}

}  // namespace thermolog
