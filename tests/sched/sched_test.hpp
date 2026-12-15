// SPDX-License-Identifier: GPL-3.0-or-later
// Shared helpers for the scheduler tests. Every behavioural test runs once per available fiber backend; the
// environment variable NGB_SCHED_BACKENDS ("asm", "threads" or "asm,threads") narrows the set.
#pragma once
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../platform/check.hpp"
#include "scenarios.hpp"
#include "scheduler.hpp"

namespace schedtest {
using namespace ngb::sched;

inline std::vector<BackendKind> backends() {
    std::vector<BackendKind> out;
    const char* env = std::getenv("NGB_SCHED_BACKENDS");
    for (BackendKind k : {BackendKind::Asm, BackendKind::Threads}) {
        if (!backend_available(k)) continue;
        if (env && !std::strstr(env, to_string(k))) continue;
        out.push_back(k);
    }
    return out;
}

inline Config cfg(BackendKind b) {
    Config c;
    c.backend = b;
    c.trace = true;
    return c;
}

constexpr int64_t ms(int64_t v) { return v * 1'000'000; }
constexpr int64_t us(int64_t v) { return v * 1'000; }

// Ordered log written by guest code (only one guest thread runs at a time, so no locking is needed).
struct Log {
    std::vector<std::string> v;
    void add(const std::string& s) { v.push_back(s); }
    std::string str() const {
        std::string o;
        for (const auto& s : v) { if (!o.empty()) o += ' '; o += s; }
        return o;
    }
};

// Count Switch records with a reason.
inline int count_switches(const Scheduler& s, Reason r) {
    int n = 0;
    for (const auto& rec : s.trace().records())
        if (rec.kind == TraceKind::Switch && rec.reason == r) ++n;
    return n;
}

}  // namespace schedtest

#define FOR_EACH_BACKEND(b) for (ngb::sched::BackendKind b : schedtest::backends())
