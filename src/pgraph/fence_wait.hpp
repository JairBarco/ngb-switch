// SPDX-License-Identifier: GPL-3.0-or-later
// Fence wait budget of the Vulkan renderer and the offscreen backend: 5 s, the same on hardware drivers.
// NGB_VK_FENCE_WAIT_MS=<ms> raises it (CI sets it for Mesa lavapipe, a software rasterizer that can take longer than 5 s
// on a slow or loaded runner; a real hang still times out, just later). Values below the default are ignored, so the
// variable can only relax the wait, never weaken it.
#pragma once
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace ngb::pgraph {

constexpr std::uint64_t kDefaultFenceWaitNs = 5000000000ull;

inline std::uint64_t fence_wait_ns() {
    static const std::uint64_t ns = [] {
        const char* e = std::getenv("NGB_VK_FENCE_WAIT_MS");
        if (!e || !*e) return kDefaultFenceWaitNs;
        char* end = nullptr;
        const unsigned long long ms = std::strtoull(e, &end, 10);
        if (end == e || *end != '\0' || ms > 600000ull) return kDefaultFenceWaitNs;
        const std::uint64_t v = static_cast<std::uint64_t>(ms) * 1000000ull;
        return v > kDefaultFenceWaitNs ? v : kDefaultFenceWaitNs;
    }();
    return ns;
}

// A timed-out wait says how long it waited, so a slow software rasterizer is told apart from a hang.
inline void report_fence_timeout(const char* where, std::chrono::steady_clock::time_point t0) {
    std::fprintf(stderr, "[pgraph] %s: fence wait timed out after %.0f ms (budget %.0f ms; NGB_VK_FENCE_WAIT_MS raises it)\n",
                 where, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
                 static_cast<double>(fence_wait_ns()) / 1e6);
}

}  // namespace ngb::pgraph
