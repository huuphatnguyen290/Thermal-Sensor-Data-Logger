#pragma once

#include <cstdint>

namespace thermolog {

// Scaling of bipolar two's-complement delta-sigma ADC codes to input voltage.
//
// For an N-bit converter with reference V_ref and programmable gain G the
// differential full-scale range is +/- V_ref / G and
//   V_in = code * (V_ref / G) / 2^(N-1).
// For the ADS131M08 (N = 24, internal V_ref = 1.2 V) at G = 32 that is
// +/- 37.5 mV full scale and ~4.47 nV per code, i.e. far below the noise
// floor: the code resolution is not the measurement resolution.
struct AdcScale {
    int bits = 24;
    double reference_volts = 1.2;
    double pga_gain = 1.0;

    std::int32_t max_code() const { return (std::int32_t{1} << (bits - 1)) - 1; }
    std::int32_t min_code() const { return -(std::int32_t{1} << (bits - 1)); }

    double millivolts_per_code() const;
    double full_scale_millivolts() const;
};

// Sign-extend the low `bits` bits of `raw` (e.g. a 24-bit word read over SPI).
std::int32_t sign_extend(std::uint32_t raw, int bits);

// Convert a code to millivolts at the ADC input.
double adc_code_to_millivolts(std::int32_t code, const AdcScale& scale);

// A code pinned at either rail means the input exceeded the full-scale range;
// the converted value is then a bound, not a measurement.
bool adc_code_is_saturated(std::int32_t code, const AdcScale& scale);

}  // namespace thermolog
