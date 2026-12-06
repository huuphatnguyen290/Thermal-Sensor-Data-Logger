#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace thermolog {

// Bounded single-producer / single-consumer ring buffer.
//
// Used as the level-1 in-memory buffer between the acquisition task
// (producer) and the storage task (consumer). Capacity is fixed at compile
// time so memory use is predictable, push never blocks and never allocates,
// and a full queue is reported to the producer instead of overwriting data.
//
// Only one thread may call try_push and only one thread may call try_pop.
// Counters are readable from any thread for monitoring.
template <typename T, std::size_t Capacity>
class SpscRing {
    static_assert(Capacity >= 2, "capacity must be at least 2");
    static_assert((Capacity & (Capacity - 1)) == 0, "capacity must be a power of two");

public:
    static constexpr std::size_t capacity() { return Capacity; }

    bool try_push(const T& item) {
        const std::uint32_t head = head_.load(std::memory_order_relaxed);
        const std::uint32_t tail = tail_.load(std::memory_order_acquire);
        if (head - tail >= Capacity) {
            overflows_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        slots_[head & kMask] = item;
        head_.store(head + 1, std::memory_order_release);
        const std::uint32_t used = head + 1 - tail;
        std::uint32_t hw = high_water_.load(std::memory_order_relaxed);
        while (used > hw &&
               !high_water_.compare_exchange_weak(hw, used, std::memory_order_relaxed)) {
        }
        return true;
    }

    bool try_pop(T& out) {
        const std::uint32_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint32_t head = head_.load(std::memory_order_acquire);
        if (head == tail) {
            return false;
        }
        out = slots_[tail & kMask];
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    std::size_t size() const {
        return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
    }
    bool empty() const { return size() == 0; }

    // Number of rejected pushes since construction.
    std::uint32_t overflow_count() const { return overflows_.load(std::memory_order_relaxed); }
    // Largest number of queued items ever observed.
    std::uint32_t high_water_mark() const { return high_water_.load(std::memory_order_relaxed); }

private:
    static constexpr std::uint32_t kMask = static_cast<std::uint32_t>(Capacity - 1);

    // 32-bit indices wrap naturally; unsigned subtraction stays correct as long
    // as Capacity < 2^31. 32-bit atomics are lock-free on the ESP32 (Xtensa/RISC-V).
    std::atomic<std::uint32_t> head_{0};
    std::atomic<std::uint32_t> tail_{0};
    std::atomic<std::uint32_t> overflows_{0};
    std::atomic<std::uint32_t> high_water_{0};
    std::array<T, Capacity> slots_{};
};

}  // namespace thermolog
