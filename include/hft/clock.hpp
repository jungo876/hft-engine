// Low-overhead timing.
//
// std::chrono::steady_clock costs ~20-30 ns per call on many systems (it may
// go through the OS). The CPU time-stamp counter (RDTSC) costs a few ns and is
// invariant (constant rate) on every modern x86 CPU, so we read raw cycles on
// the hot path and convert to nanoseconds only when reporting.
#pragma once

#include <chrono>
#include <cstdint>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#define HFT_HAS_RDTSC 1
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#else
#define HFT_HAS_RDTSC 0
#endif

namespace hft {

[[nodiscard]] inline std::int64_t wall_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// Raw cycle counter (or steady_clock ns on non-x86 targets).
[[nodiscard]] inline std::uint64_t cycles() noexcept {
#if HFT_HAS_RDTSC
    return __rdtsc();
#else
    return static_cast<std::uint64_t>(wall_ns());
#endif
}

/// Converts TSC cycles to nanoseconds. Calibrated once against steady_clock.
class TscClock {
public:
    static const TscClock& instance() {
        static const TscClock clock;  // thread-safe magic static
        return clock;
    }

    [[nodiscard]] double to_ns(std::uint64_t delta_cycles) const noexcept {
        return static_cast<double>(delta_cycles) * ns_per_cycle_;
    }
    [[nodiscard]] double ghz() const noexcept { return 1.0 / ns_per_cycle_; }

private:
    TscClock() {
#if HFT_HAS_RDTSC
        const auto t0 = wall_ns();
        const auto c0 = cycles();
        // Busy-wait ~100 ms: long enough to make clock granularity negligible.
        while (wall_ns() - t0 < 100'000'000) {
        }
        const auto t1 = wall_ns();
        const auto c1 = cycles();
        ns_per_cycle_ = static_cast<double>(t1 - t0) / static_cast<double>(c1 - c0);
#else
        ns_per_cycle_ = 1.0;
#endif
    }
    double ns_per_cycle_ = 1.0;
};

/// Spin-wait hint: tells the core we are in a busy loop (saves power, frees
/// execution resources for the sibling hyper-thread, avoids memory-order
/// mis-speculation penalties when the loop exits).
inline void cpu_relax() noexcept {
#if HFT_HAS_RDTSC
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

}  // namespace hft
