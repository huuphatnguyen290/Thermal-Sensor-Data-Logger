#pragma once

#include <cstdint>

namespace thermolog {

// Reconnection policy for one link (Wi-Fi association or MQTT session).
//
//   DISCONNECTED --enable--> CONNECTING --success--> CONNECTED
//                               |  ^                     |
//                  fail/timeout |  | backoff elapsed     | link lost
//                               v  |                     |
//                            RECONNECTING <--------------+
//
// The platform layer performs the actual connect calls when poll() returns
// StartConnect and reports outcomes back. Retry delays grow exponentially
// with "equal jitter" (half fixed, half random) so many devices recovering
// from the same access point or broker restart do not reconnect in lockstep.
// Losing the link never restarts the device; acquisition and storage keep
// running independently.
class ConnectionManager {
public:
    enum class State { Disconnected, Connecting, Connected, Reconnecting };
    enum class Action { None, StartConnect, AbortAttempt };

    struct Config {
        std::int64_t initial_backoff_us = 1'000'000;
        std::int64_t max_backoff_us = 60'000'000;
        double multiplier = 2.0;
        std::int64_t connect_timeout_us = 15'000'000;
    };

    struct Stats {
        std::uint64_t attempts = 0;
        std::uint64_t successes = 0;
        std::uint64_t failures = 0;  // Explicit failures and timeouts.
        std::uint64_t timeouts = 0;
        std::uint64_t disconnects = 0;
        std::uint32_t consecutive_failures = 0;
        std::int64_t connected_since_us = -1;
        std::int64_t total_connected_us = 0;
    };

    ConnectionManager(const Config& config, std::uint64_t jitter_seed);

    // Starts trying to connect (no-op unless Disconnected).
    void enable(std::int64_t now_us);
    // Stops and stays Disconnected until enable() is called again.
    void disable(std::int64_t now_us);

    // Call periodically. StartConnect: begin a connection attempt now.
    // AbortAttempt: the current attempt timed out; cancel it (a retry is scheduled).
    Action poll(std::int64_t now_us);

    void on_connected(std::int64_t now_us);
    void on_attempt_failed(std::int64_t now_us);
    void on_disconnected(std::int64_t now_us);

    State state() const { return state_; }
    const Stats& stats() const { return stats_; }
    std::int64_t next_attempt_us() const { return next_attempt_us_; }
    std::int64_t current_backoff_us() const { return backoff_us_; }

private:
    void schedule_retry(std::int64_t now_us);
    std::uint64_t next_random();

    Config config_;
    State state_ = State::Disconnected;
    std::int64_t backoff_us_;
    std::int64_t next_attempt_us_ = 0;
    std::int64_t attempt_started_us_ = 0;
    std::uint64_t rng_state_;
    Stats stats_;
};

const char* to_string(ConnectionManager::State state);

}  // namespace thermolog
