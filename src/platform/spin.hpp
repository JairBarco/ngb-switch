// SPDX-License-Identifier: GPL-3.0-or-later
// Fixed-length CPU workload for the relative-speed estimate in ngb-diag. Deterministic (the checksum is part of the
// tests) and dependency-chained so the compiler cannot elide or vectorise it away.
#pragma once
#include <cstdint>

namespace ngb::platform {
uint64_t spin_workload(uint64_t iterations);
}
