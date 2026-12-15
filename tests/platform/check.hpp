// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal test harness (no dependencies). Each test binary includes this once and defines TEST() cases.
// Output ends with "<name>: N tests, M checks, F failed" so CI logs and the PR report real counts.
#pragma once
#include <cstdio>
#include <vector>

namespace ngbtest {
struct Case { const char* name; void (*fn)(); };
inline std::vector<Case>& cases() { static std::vector<Case> v; return v; }
inline int& passes() { static int n = 0; return n; }
inline int& fails() { static int n = 0; return n; }
struct Reg { Reg(const char* n, void (*f)()) { cases().push_back({n, f}); } };
}  // namespace ngbtest

#define CHECK(c) do { if (c) ++ngbtest::passes(); else { ++ngbtest::fails(); std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define TEST(name) static void name(); static ngbtest::Reg reg_##name(#name, name); static void name()

#ifndef NGB_TEST_NAME
#define NGB_TEST_NAME "test"
#endif
int main() {
    for (auto& c : ngbtest::cases()) {
        const int before = ngbtest::fails();
        c.fn();
        std::printf("[%s] %s\n", ngbtest::fails() == before ? " ok " : "FAIL", c.name);
    }
    std::printf("%s: %zu tests, %d checks, %d failed\n", NGB_TEST_NAME, ngbtest::cases().size(),
                ngbtest::passes() + ngbtest::fails(), ngbtest::fails());
    return ngbtest::fails() ? 1 : 0;
}
