#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <vector>

namespace thermolog::backend {

// Blocking multi-producer / multi-consumer queue with a hard capacity.
// try_push never blocks (MQTT callbacks must return quickly); consumers wait.
template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(std::size_t capacity) : capacity_(capacity) {}

    bool try_push(T item) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_ || items_.size() >= capacity_) {
                return false;
            }
            items_.push_back(std::move(item));
            high_water_ = std::max(high_water_, items_.size());
        }
        cv_.notify_one();
        return true;
    }

    // Waits up to `first_wait` for one item, then collects whatever else
    // arrives within `gather` (up to `max_items`). Returns an empty vector on
    // timeout or when closed and drained.
    std::vector<T> pop_batch(std::size_t max_items, std::chrono::milliseconds first_wait,
                             std::chrono::milliseconds gather) {
        std::vector<T> out;
        std::unique_lock<std::mutex> lock(mutex_);
        if (!cv_.wait_for(lock, first_wait, [&] { return closed_ || !items_.empty(); })) {
            return out;
        }
        const auto deadline = std::chrono::steady_clock::now() + gather;
        while (out.size() < max_items) {
            while (!items_.empty() && out.size() < max_items) {
                out.push_back(std::move(items_.front()));
                items_.pop_front();
            }
            if (out.size() >= max_items || closed_ ||
                !cv_.wait_until(lock, deadline, [&] { return closed_ || !items_.empty(); })) {
                break;
            }
        }
        return out;
    }

    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    bool closed_and_empty() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return closed_ && items_.empty();
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return items_.size();
    }

    std::size_t high_water_mark() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return high_water_;
    }

    std::size_t capacity() const { return capacity_; }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<T> items_;
    std::size_t high_water_ = 0;
    bool closed_ = false;
};

}  // namespace thermolog::backend
