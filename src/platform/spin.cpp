// SPDX-License-Identifier: GPL-3.0-or-later
#include "spin.hpp"

namespace ngb::platform {

uint64_t spin_workload(uint64_t iterations) {
    uint64_t x = 0x9E3779B97F4A7C15ull;
    for (uint64_t i = 0; i < iterations; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        x = x * 0xD6E8FEB86659FD93ull + i;
    }
    return x;
}

}  // namespace ngb::platform
