#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>

#include "test_framework.hpp"

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int ran = 0, failed_cases = 0;
    for (const auto& tc : tf::registry()) {
        if (filter && std::strstr(tc.name, filter) == nullptr) continue;
        const int before = tf::failures();
        const auto t0 = std::chrono::steady_clock::now();
        try {
            tc.fn();
        } catch (const tf::AbortTest&) {
        } catch (const std::exception& e) {
            ++tf::failures();
            std::printf("    FAIL: uncaught exception: %s\n", e.what());
        }
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const bool ok = tf::failures() == before;
        failed_cases += !ok;
        ++ran;
        std::printf("[%s] %-45s %8.1f ms\n", ok ? " OK " : "FAIL", tc.name, ms);
    }
    std::printf("\n%d test cases, %ld checks, %d failed\n", ran, tf::checks(), failed_cases);
    return failed_cases == 0 ? 0 : 1;
}
