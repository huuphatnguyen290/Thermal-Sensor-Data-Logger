#include <gtest/gtest.h>

#include <set>

#include "thermolog/uplink/connection_manager.hpp"

namespace thermolog {
namespace {

using State = ConnectionManager::State;
using Action = ConnectionManager::Action;

constexpr std::int64_t kSec = 1'000'000;

ConnectionManager::Config config() {
    ConnectionManager::Config c;
    c.initial_backoff_us = 1 * kSec;
    c.max_backoff_us = 16 * kSec;
    c.connect_timeout_us = 10 * kSec;
    return c;
}

TEST(ConnectionManager, ConnectsImmediatelyWhenEnabled) {
    ConnectionManager m(config(), 1);
    EXPECT_EQ(m.state(), State::Disconnected);
    EXPECT_EQ(m.poll(0), Action::None);
    m.enable(0);
    EXPECT_EQ(m.poll(0), Action::StartConnect);
    EXPECT_EQ(m.state(), State::Connecting);
    m.on_connected(50'000);
    EXPECT_EQ(m.state(), State::Connected);
    EXPECT_EQ(m.stats().attempts, 1U);
    EXPECT_EQ(m.stats().successes, 1U);
}

TEST(ConnectionManager, BacksOffExponentiallyWithBoundedJitter) {
    ConnectionManager m(config(), 42);
    m.enable(0);
    std::int64_t now = 0;
    std::int64_t expected_backoff = kSec;
    for (int attempt = 0; attempt < 8; ++attempt) {
        // Advance until the next attempt is due.
        while (m.poll(now) != Action::StartConnect) {
            now += 10'000;
        }
        const std::int64_t attempt_time = now;
        m.on_attempt_failed(now);
        ASSERT_EQ(m.state(), State::Reconnecting);
        const std::int64_t delay = m.next_attempt_us() - attempt_time;
        EXPECT_GE(delay, expected_backoff / 2) << attempt;
        EXPECT_LE(delay, expected_backoff) << attempt;
        expected_backoff = std::min<std::int64_t>(expected_backoff * 2, 16 * kSec);
    }
    EXPECT_EQ(m.stats().consecutive_failures, 8U);
    EXPECT_EQ(m.current_backoff_us(), 16 * kSec);
}

TEST(ConnectionManager, JitterDiffersBetweenDevices) {
    std::set<std::int64_t> delays;
    for (std::uint64_t seed = 1; seed <= 20; ++seed) {
        ConnectionManager m(config(), seed);
        m.enable(0);
        m.poll(0);
        m.on_attempt_failed(0);
        m.poll(m.next_attempt_us());
        m.on_attempt_failed(m.next_attempt_us());
        delays.insert(m.next_attempt_us());
    }
    EXPECT_GT(delays.size(), 15U);
}

TEST(ConnectionManager, TimesOutHangingAttempts) {
    ConnectionManager m(config(), 7);
    m.enable(0);
    ASSERT_EQ(m.poll(0), Action::StartConnect);
    EXPECT_EQ(m.poll(9 * kSec), Action::None);
    EXPECT_EQ(m.poll(10 * kSec), Action::AbortAttempt);
    EXPECT_EQ(m.state(), State::Reconnecting);
    EXPECT_EQ(m.stats().timeouts, 1U);
}

TEST(ConnectionManager, LinkLossRestartsWithInitialBackoff) {
    ConnectionManager m(config(), 9);
    m.enable(0);
    for (int i = 0; i < 4; ++i) {  // grow the backoff
        std::int64_t t = m.next_attempt_us();
        ASSERT_EQ(m.poll(t), Action::StartConnect);
        m.on_attempt_failed(t);
    }
    const std::int64_t t = m.next_attempt_us();
    ASSERT_EQ(m.poll(t), Action::StartConnect);
    m.on_connected(t);
    m.on_disconnected(t + 100 * kSec);
    EXPECT_EQ(m.state(), State::Reconnecting);
    EXPECT_LE(m.next_attempt_us() - (t + 100 * kSec), kSec);
    EXPECT_EQ(m.stats().disconnects, 1U);
    EXPECT_EQ(m.stats().total_connected_us, 100 * kSec);
}

TEST(ConnectionManager, DisableStopsRetrying) {
    ConnectionManager m(config(), 3);
    m.enable(0);
    m.poll(0);
    m.on_attempt_failed(0);
    m.disable(1);
    EXPECT_EQ(m.state(), State::Disconnected);
    EXPECT_EQ(m.poll(100 * kSec), Action::None);
    m.on_connected(100 * kSec);  // late callback after disable is ignored
    EXPECT_EQ(m.state(), State::Disconnected);
}

}  // namespace
}  // namespace thermolog
