#include "thermolog/uplink/connection_manager.hpp"

#include <algorithm>

namespace thermolog {

const char* to_string(ConnectionManager::State state) {
    switch (state) {
        case ConnectionManager::State::Disconnected:
            return "DISCONNECTED";
        case ConnectionManager::State::Connecting:
            return "CONNECTING";
        case ConnectionManager::State::Connected:
            return "CONNECTED";
        case ConnectionManager::State::Reconnecting:
            return "RECONNECTING";
    }
    return "UNKNOWN";
}

ConnectionManager::ConnectionManager(const Config& config, std::uint64_t jitter_seed)
    : config_(config),
      backoff_us_(config.initial_backoff_us),
      rng_state_(jitter_seed != 0 ? jitter_seed : 0x9E3779B97F4A7C15ULL) {
}

std::uint64_t ConnectionManager::next_random() {
    // xorshift64*: tiny, deterministic for tests, good enough for jitter.
    rng_state_ ^= rng_state_ >> 12;
    rng_state_ ^= rng_state_ << 25;
    rng_state_ ^= rng_state_ >> 27;
    return rng_state_ * 0x2545F4914F6CDD1DULL;
}

void ConnectionManager::enable(std::int64_t now_us) {
    if (state_ != State::Disconnected) {
        return;
    }
    state_ = State::Reconnecting;
    backoff_us_ = config_.initial_backoff_us;
    next_attempt_us_ = now_us;  // First attempt immediately.
}

void ConnectionManager::disable(std::int64_t now_us) {
    if (state_ == State::Connected && stats_.connected_since_us >= 0) {
        stats_.total_connected_us += now_us - stats_.connected_since_us;
    }
    stats_.connected_since_us = -1;
    state_ = State::Disconnected;
}

ConnectionManager::Action ConnectionManager::poll(std::int64_t now_us) {
    switch (state_) {
        case State::Reconnecting:
            if (now_us >= next_attempt_us_) {
                state_ = State::Connecting;
                attempt_started_us_ = now_us;
                ++stats_.attempts;
                return Action::StartConnect;
            }
            return Action::None;
        case State::Connecting:
            if (now_us - attempt_started_us_ >= config_.connect_timeout_us) {
                ++stats_.timeouts;
                ++stats_.failures;
                ++stats_.consecutive_failures;
                schedule_retry(now_us);
                return Action::AbortAttempt;
            }
            return Action::None;
        case State::Disconnected:
        case State::Connected:
            return Action::None;
    }
    return Action::None;
}

void ConnectionManager::on_connected(std::int64_t now_us) {
    if (state_ == State::Disconnected) {
        return;
    }
    state_ = State::Connected;
    ++stats_.successes;
    stats_.consecutive_failures = 0;
    stats_.connected_since_us = now_us;
    backoff_us_ = config_.initial_backoff_us;
}

void ConnectionManager::on_attempt_failed(std::int64_t now_us) {
    if (state_ != State::Connecting) {
        return;
    }
    ++stats_.failures;
    ++stats_.consecutive_failures;
    schedule_retry(now_us);
}

void ConnectionManager::on_disconnected(std::int64_t now_us) {
    if (state_ == State::Connected) {
        ++stats_.disconnects;
        if (stats_.connected_since_us >= 0) {
            stats_.total_connected_us += now_us - stats_.connected_since_us;
        }
        stats_.connected_since_us = -1;
        backoff_us_ = config_.initial_backoff_us;
        schedule_retry(now_us);
    } else if (state_ == State::Connecting) {
        on_attempt_failed(now_us);
    }
}

void ConnectionManager::schedule_retry(std::int64_t now_us) {
    // Equal jitter: wait between backoff/2 and backoff.
    const std::int64_t half = backoff_us_ / 2;
    const auto jitter =
        half > 0 ? static_cast<std::int64_t>(next_random() % static_cast<std::uint64_t>(half + 1))
                 : 0;
    next_attempt_us_ = now_us + half + jitter;
    state_ = State::Reconnecting;
    const double grown = static_cast<double>(backoff_us_) * config_.multiplier;
    backoff_us_ = std::min(config_.max_backoff_us, static_cast<std::int64_t>(grown));
}

}  // namespace thermolog
