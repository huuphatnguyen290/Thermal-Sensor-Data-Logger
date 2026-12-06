#pragma once

#include <cmath>
#include <cstdint>

namespace thermolog::sim {

// Counter-based randomness: every random value is a pure function of
// (seed, stream, index). A simulation therefore produces identical noise for
// a given seed no matter how many frames were skipped, in which order the
// channels were read, or which standard library implementation is used
// (std::normal_distribution is implementation-defined, this is not).

inline constexpr std::uint64_t splitmix64(std::uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31U);
}

inline constexpr std::uint64_t hash_combine(std::uint64_t seed, std::uint64_t a, std::uint64_t b) {
    return splitmix64(splitmix64(seed ^ splitmix64(a)) ^ b);
}

// Uniform in (0, 1): never exactly 0, so log() below is always finite.
inline double unit_uniform(std::uint64_t bits) {
    return (static_cast<double>(bits >> 11U) + 0.5) * (1.0 / 9007199254740992.0);
}

// Standard normal deviate via Box-Muller from two hashed uniforms.
inline double standard_normal(std::uint64_t seed, std::uint64_t stream, std::uint64_t index) {
    const std::uint64_t h = hash_combine(seed, stream, index);
    const double u1 = unit_uniform(h);
    const double u2 = unit_uniform(splitmix64(h));
    constexpr double kTwoPi = 6.283185307179586;
    return std::sqrt(-2.0 * std::log(u1)) * std::cos(kTwoPi * u2);
}

inline double uniform(std::uint64_t seed, std::uint64_t stream, std::uint64_t index) {
    return unit_uniform(hash_combine(seed, stream, index));
}

}  // namespace thermolog::sim
