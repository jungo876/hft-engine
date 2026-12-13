// OS-specific helpers: thread pinning.
//
// Pinning the feed thread and the strategy thread to dedicated cores stops
// the scheduler from migrating them (which flushes L1/L2 and adds jitter).
// Production systems go further: isolcpus / nohz_full on Linux, IRQ affinity,
// and disabling C-states and frequency scaling.
#pragma once

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace hft {

/// Pins the *calling* thread to `core`. Returns false if unsupported/failed.
inline bool pin_current_thread(int core) noexcept {
    if (core < 0) return false;
#if defined(_WIN32)
    const DWORD_PTR mask = static_cast<DWORD_PTR>(1) << core;
    return SetThreadAffinityMask(GetCurrentThread(), mask) != 0;
#elif defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#else
    (void)core;
    return false;  // macOS has no hard affinity API
#endif
}

/// Best-effort: ask the OS not to preempt the calling (busy-spinning) thread.
/// Without this, a desktop OS will happily deschedule a hot thread for a full
/// scheduler quantum (~15.6 ms on Windows) — a latency disaster.
/// Linux needs CAP_SYS_NICE (or root) for SCHED_FIFO; failure is harmless.
inline bool boost_current_thread() noexcept {
#if defined(_WIN32)
    return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) != 0;
#elif defined(__linux__)
    sched_param sp{};
    sp.sched_priority = sched_get_priority_max(SCHED_FIFO);
    return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0;
#else
    return false;
#endif
}

}  // namespace hft
