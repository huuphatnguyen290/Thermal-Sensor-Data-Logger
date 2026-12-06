#pragma once

namespace thermolog {

// Type K thermocouple reference functions, ITS-90.
//
// Coefficients are taken verbatim from NIST Monograph 175 (Burns et al., 1993)
// as published in the NIST ITS-90 Thermocouple Database (srdata.nist.gov/its90):
//   * E(t) reference function, -270 C .. 0 C and 0 C .. 1372 C (with the
//     exponential correction term above 0 C)
//   * inverse t(E) polynomials for -200 C .. 0 C, 0 C .. 500 C, 500 C .. 1372 C
//
// NIST states the inverse polynomials reproduce the reference function to
// within -0.02..+0.04 C (-200..0), -0.05..+0.04 C (0..500) and -0.05..+0.06 C
// (500..1372). That is the *conversion* error only; it says nothing about the
// tolerance of a real thermocouple (standard-limit Type K is +/-2.2 C or 0.75%).
//
// All voltages are in millivolts, temperatures in degrees Celsius.

inline constexpr double kTypeKMinTemperatureC = -270.0;
inline constexpr double kTypeKMaxTemperatureC = 1372.0;
// Inverse functions are only defined from -200 C upward. NIST quotes the
// range as -5.891..54.886 mV (rounded to 1 uV); the bounds below admit the
// unrounded reference values E(-200 C) = -5.89140 mV and E(1372 C) = 54.88636 mV.
inline constexpr double kTypeKInverseMinMillivolts = -5.8915;
inline constexpr double kTypeKInverseMaxMillivolts = 54.8864;

enum class ConversionStatus {
    Ok,
    OutOfRange,
};

// Thermoelectric voltage of a Type K junction at `temperature_c` relative to a
// 0 C reference junction. Returns OutOfRange outside -270..1372 C.
ConversionStatus type_k_temperature_to_millivolts(double temperature_c, double& millivolts);

// Inverse: temperature of a junction producing `millivolts` relative to 0 C.
// Returns OutOfRange outside the inverse range (-200..1372 C).
ConversionStatus type_k_millivolts_to_temperature(double millivolts, double& temperature_c);

// Cold-junction compensation.
//
// A thermocouple measures the difference between hot and cold (terminal)
// junction. Converting the cold-junction temperature to its equivalent
// voltage, adding it to the measured voltage and inverting gives the hot
// junction temperature. Adding *temperatures* instead is wrong because the
// Seebeck coefficient is not constant.
//
// Only use this when the front end delivers raw thermocouple voltage. Chips
// such as the MAX31855/MAX31856 already apply cold-junction compensation and
// must not be compensated a second time.
ConversionStatus type_k_compensated_temperature(double measured_millivolts, double cold_junction_c,
                                                double& temperature_c);

}  // namespace thermolog
