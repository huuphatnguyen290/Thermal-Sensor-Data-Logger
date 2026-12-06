#include "thermolog/sensor/adc_scaling.hpp"

namespace thermolog {

double AdcScale::millivolts_per_code() const {
    return full_scale_millivolts() / static_cast<double>(std::int64_t{1} << (bits - 1));
}

double AdcScale::full_scale_millivolts() const {
    return reference_volts * 1000.0 / pga_gain;
}

std::int32_t sign_extend(std::uint32_t raw, int bits) {
    const std::uint32_t mask = bits >= 32 ? 0xFFFFFFFFU : ((1U << bits) - 1U);
    const std::uint32_t sign_bit = 1U << (bits - 1);
    raw &= mask;
    // (raw ^ sign) - sign performs two's-complement sign extension without
    // implementation-defined shifts of negative values.
    return static_cast<std::int32_t>(static_cast<std::int64_t>(raw ^ sign_bit) -
                                     static_cast<std::int64_t>(sign_bit));
}

double adc_code_to_millivolts(std::int32_t code, const AdcScale& scale) {
    return static_cast<double>(code) * scale.millivolts_per_code();
}

bool adc_code_is_saturated(std::int32_t code, const AdcScale& scale) {
    return code >= scale.max_code() || code <= scale.min_code();
}

}  // namespace thermolog
