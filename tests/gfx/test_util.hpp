// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal test harness for the gfx host tests (no framework dependency).
#pragma once
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

namespace ngbt {

struct Case {
    const char* name;
    std::function<void()> fn;
};
inline std::vector<Case>& cases() { static std::vector<Case> c; return c; }
inline int& failures() { static int f = 0; return f; }
inline long& checks() { static long c = 0; return c; }
inline const char*& current() { static const char* c = ""; return c; }

struct Reg {
    Reg(const char* n, std::function<void()> f) { cases().push_back({n, std::move(f)}); }
};

inline void fail(const char* file, int line, const std::string& msg) {
    ++failures();
    std::fprintf(stderr, "FAIL [%s] %s:%d: %s\n", current(), file, line, msg.c_str());
}

inline int run_all(const char* suite) {
    int failed_cases = 0;
    for (auto& c : cases()) {
        current() = c.name;
        int before = failures();
        c.fn();
        if (failures() != before) ++failed_cases;
    }
    std::printf("%s: %zu cases, %ld checks, %d failed cases, %d failed checks\n", suite, cases().size(), checks(),
                failed_cases, failures());
    return failures() == 0 ? 0 : 1;
}

}  // namespace ngbt

#define NGBT_CAT2(a, b) a##b
#define NGBT_CAT(a, b) NGBT_CAT2(a, b)
#define TEST(name)                                                              \
    static void name();                                                         \
    static ::ngbt::Reg NGBT_CAT(reg_, name)(#name, name);                       \
    static void name()

#define CHECK(cond)                                                             \
    do {                                                                        \
        ++::ngbt::checks();                                                     \
        if (!(cond)) ::ngbt::fail(__FILE__, __LINE__, "CHECK(" #cond ")");      \
    } while (0)

#define CHECK_MSG(cond, msg)                                                    \
    do {                                                                        \
        ++::ngbt::checks();                                                     \
        if (!(cond)) ::ngbt::fail(__FILE__, __LINE__, std::string("CHECK(" #cond ") ") + (msg)); \
    } while (0)

#define CHECK_EQ(a, b)                                                          \
    do {                                                                        \
        ++::ngbt::checks();                                                     \
        auto _va = (a); auto _vb = (b);                                         \
        if (!(_va == _vb))                                                      \
            ::ngbt::fail(__FILE__, __LINE__, std::string(#a " == " #b " (") + std::to_string(_va) + " vs " + std::to_string(_vb) + ")"); \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                   \
    do {                                                                        \
        ++::ngbt::checks();                                                     \
        double _va = (a), _vb = (b);                                            \
        if (!(std::fabs(_va - _vb) <= (eps)))                                   \
            ::ngbt::fail(__FILE__, __LINE__, std::string(#a " ~= " #b " (") + std::to_string(_va) + " vs " + std::to_string(_vb) + ")"); \
    } while (0)

#define TEST_MAIN(suite) \
    int main() { return ::ngbt::run_all(suite); }
