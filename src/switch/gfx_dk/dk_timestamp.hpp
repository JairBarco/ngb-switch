// SPDX-License-Identifier: GPL-3.0-or-later
// GPU timestamps on deko3d (dkCmdBufReportCounter with DkCounter_Timestamp): each report is 16 bytes, a 64-bit value
// and a 64-bit timestamp. The Switch GPU's timestamps tick at 384/625 of a nanosecond rate (NVN converts with
// 625/384; [untested] here until a console log shows plausible gpu_ms). Host-tested (tests/pgraph/test_dksh_info.cpp).
#pragma once
#include <cstdint>
#include <cstring>

namespace ngb::sw::dkts {

constexpr std::uint32_t kReportBytes = 16;

// The timestamp word of a report at `p`.
inline std::uint64_t stamp(const void* p) {
    std::uint64_t v[2];
    std::memcpy(v, p, sizeof v);
    return v[1];
}
// Milliseconds between two timestamps; 0 when they run backwards (a report not written).
inline double elapsed_ms(std::uint64_t start, std::uint64_t end) {
    if (end <= start) return 0.0;
    return static_cast<double>(end - start) * 625.0 / 384.0 / 1e6;
}

}  // namespace ngb::sw::dkts
