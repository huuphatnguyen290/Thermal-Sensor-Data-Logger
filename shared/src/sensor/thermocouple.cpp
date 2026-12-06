#include "thermolog/sensor/thermocouple.hpp"

#include <array>
#include <cmath>
#include <cstddef>

namespace thermolog {
namespace {

// NIST ITS-90 Type K reference function coefficients (E in mV, t in C).
constexpr std::array<double, 11> kEBelowZero = {
    0.000000000000E+00,  0.394501280250E-01,  0.236223735980E-04,  -0.328589067840E-06,
    -0.499048287770E-08, -0.675090591730E-10, -0.574103274280E-12, -0.310888728940E-14,
    -0.104516093650E-16, -0.198892668780E-19, -0.163226974860E-22,
};

constexpr std::array<double, 10> kEAboveZero = {
    -0.176004136860E-01, 0.389212049750E-01,  0.185587700320E-04,  -0.994575928740E-07,
    0.318409457190E-09,  -0.560728448890E-12, 0.560750590590E-15,  -0.320207200030E-18,
    0.971511471520E-22,  -0.121047212750E-25,
};

// Exponential term a0 * exp(a1 * (t - a2)^2), applied for t >= 0 C.
constexpr double kA0 = 0.118597600000E+00;
constexpr double kA1 = -0.118343200000E-03;
constexpr double kA2 = 0.126968600000E+03;

// NIST ITS-90 Type K inverse coefficients (t in C, E in mV).
constexpr std::array<double, 9> kTNegative = {
    0.0000000E+00,  2.5173462E+01,  -1.1662878E+00, -1.0833638E+00, -8.9773540E-01,
    -3.7342377E-01, -8.6632643E-02, -1.0450598E-02, -5.1920577E-04,
};

constexpr std::array<double, 10> kTLow = {
    0.000000E+00,  2.508355E+01,  7.860106E-02, -2.503131E-01, 8.315270E-02,
    -1.228034E-02, 9.804036E-04,  -4.413030E-05, 1.057734E-06, -1.052755E-08,
};

constexpr std::array<double, 7> kTHigh = {
    -1.318058E+02, 4.830222E+01,  -1.646031E+00, 5.464731E-02,
    -9.650715E-04, 8.802193E-06, -3.110810E-08,
};

constexpr double kLowHighBoundaryMillivolts = 20.644;  // E(500 C)

// Horner evaluation of sum(c[i] * x^i).
template <std::size_t N>
double polynomial(const std::array<double, N>& coefficients, double x) {
    double result = 0.0;
    for (std::size_t i = N; i-- > 0;) {
        result = result * x + coefficients[i];
    }
    return result;
}

}  // namespace

ConversionStatus type_k_temperature_to_millivolts(double temperature_c, double& millivolts) {
    if (!(temperature_c >= kTypeKMinTemperatureC && temperature_c <= kTypeKMaxTemperatureC)) {
        return ConversionStatus::OutOfRange;
    }
    if (temperature_c < 0.0) {
        millivolts = polynomial(kEBelowZero, temperature_c);
    } else {
        const double d = temperature_c - kA2;
        millivolts = polynomial(kEAboveZero, temperature_c) + kA0 * std::exp(kA1 * d * d);
    }
    return ConversionStatus::Ok;
}

ConversionStatus type_k_millivolts_to_temperature(double millivolts, double& temperature_c) {
    if (!(millivolts >= kTypeKInverseMinMillivolts && millivolts <= kTypeKInverseMaxMillivolts)) {
        return ConversionStatus::OutOfRange;
    }
    if (millivolts < 0.0) {
        temperature_c = polynomial(kTNegative, millivolts);
    } else if (millivolts < kLowHighBoundaryMillivolts) {
        temperature_c = polynomial(kTLow, millivolts);
    } else {
        temperature_c = polynomial(kTHigh, millivolts);
    }
    return ConversionStatus::Ok;
}

ConversionStatus type_k_compensated_temperature(double measured_millivolts, double cold_junction_c,
                                                double& temperature_c) {
    double cold_junction_mv = 0.0;
    if (type_k_temperature_to_millivolts(cold_junction_c, cold_junction_mv) !=
        ConversionStatus::Ok) {
        return ConversionStatus::OutOfRange;
    }
    return type_k_millivolts_to_temperature(measured_millivolts + cold_junction_mv, temperature_c);
}

}  // namespace thermolog
