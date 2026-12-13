// Lock-free single-producer / single-consumer ring buffer.
//
// The classic building block between a feed-handler thread and a strategy
// thread. Key details:
//   * Power-of-two capacity: index wrap is a bitwise AND, not a modulo.
//   * Monotonic 64-bit counters: full/empty never ambiguous, no wasted slot.
//   * Producer and consumer state live on separate cache lines, so the two
//     cores never false-share.
//   * Each side caches the other side's counter and only re-reads the shared
//     atomic when the cache says "full"/"empty". In steady state this removes
//     most cross-core cache-line transfers.
//   * acquire/release ordering only: no locks, no seq_cst fences.
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <type_traits>

#include "hft/types.hpp"

namespace hft {

template <typename T, std::size_t Capacity>
class SpscQueue {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>);

public:
    SpscQueue() : buffer_(std::make_unique<T[]>(Capacity)) {}

    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;

    /// Producer thread only.
    [[nodiscard]] bool try_push(const T& value) noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - cached_head_ == Capacity) {
            cached_head_ = head_.load(std::memory_order_acquire);
            if (tail - cached_head_ == Capacity) return false;  // genuinely full
        }
        buffer_[tail & kMask] = value;
        tail_.store(tail + 1, std::memory_order_release);  // publish the slot
        return true;
    }

    /// Consumer thread only.
    [[nodiscard]] bool try_pop(T& out) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        if (head == cached_tail_) {
            cached_tail_ = tail_.load(std::memory_order_acquire);
            if (head == cached_tail_) return false;  // genuinely empty
        }
        out = buffer_[head & kMask];
        head_.store(head + 1, std::memory_order_release);  // free the slot
        return true;
    }

    /// Approximate; exact only when called from a quiescent state.
    [[nodiscard]] std::size_t size_approx() const noexcept {
        return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire);
    }

    static constexpr std::size_t capacity() noexcept { return Capacity; }

private:
    static constexpr std::size_t kMask = Capacity - 1;

    // Producer-owned cache line.
    alignas(kCacheLine) std::atomic<std::size_t> tail_{0};
    std::size_t cached_head_ = 0;

    // Consumer-owned cache line.
    alignas(kCacheLine) std::atomic<std::size_t> head_{0};
    std::size_t cached_tail_ = 0;

    // Read-mostly after construction.
    alignas(kCacheLine) std::unique_ptr<T[]> buffer_;
};

}  // namespace hft
