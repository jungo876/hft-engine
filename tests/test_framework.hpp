// Minimal zero-dependency test harness (keeps the build hermetic: no network
// fetch of GoogleTest/Catch2 required).
#pragma once

#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

namespace tf {

struct Case {
    const char* name;
    void (*fn)();
};

inline std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}
inline int& failures() {
    static int f = 0;
    return f;
}
inline long& checks() {
    static long c = 0;
    return c;
}

struct Registrar {
    Registrar(const char* name, void (*fn)()) { registry().push_back({name, fn}); }
};

struct AbortTest {};

template <typename A, typename B>
bool check_eq(const A& a, const B& b, const char* ea, const char* eb, const char* file, int line) {
    ++checks();
    if (a == b) return true;
    ++failures();
    std::ostringstream os;
    os << "    FAIL " << file << ":" << line << ": " << ea << " == " << eb << "  (" << a << " vs "
       << b << ")\n";
    std::fputs(os.str().c_str(), stdout);
    return false;
}

}  // namespace tf

#define TEST_CASE(name)                                         \
    static void name();                                         \
    static const tf::Registrar name##_registrar(#name, &name); \
    static void name()

#define CHECK(cond)                                                               \
    do {                                                                          \
        ++tf::checks();                                                           \
        if (!(cond)) {                                                            \
            ++tf::failures();                                                     \
            std::printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
        }                                                                         \
    } while (0)

#define CHECK_EQ(a, b) tf::check_eq((a), (b), #a, #b, __FILE__, __LINE__)

#define REQUIRE(cond)                                                             \
    do {                                                                          \
        ++tf::checks();                                                           \
        if (!(cond)) {                                                            \
            ++tf::failures();                                                     \
            std::printf("    FAIL (fatal) %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            throw tf::AbortTest{};                                                \
        }                                                                         \
    } while (0)
