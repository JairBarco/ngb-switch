// SPDX-License-Identifier: GPL-3.0-or-later
// LOAD_IO (src/switch/boot/load_io.hpp): per-scene deltas of the cumulative IO summary. Synthetic summary strings only.
#include <cstdio>
#include <cstring>
#include <string>

#include "load_io.hpp"

namespace {
int failures = 0;
#define CHECK(c) \
    do { \
        if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } \
    } while (0)

std::string io(int opens, double open_ms, double max_ms, double res, double st, double vfs, int reads, double mb_bytes,
               double blocked, int switches) {
    char b[900];
    std::snprintf(b, sizeof b,
                  "reads=%d bytes=%.0f blocked_ms=%.3f opens=%d open_ms=%.3f max_open_ms=%.3f open_resolve_ms=%.3f "
                  "open_stat_ms=%.3f open_vfs_ms=%.3f open_lists=3 open_list_ms=1.5 zp_decode_ms=2.0 scene_switches=%d",
                  reads, mb_bytes, blocked, opens, open_ms, max_ms, res, st, vfs, switches);
    return b;
}
}  // namespace

int main() {
    using namespace ngb::loadio;
    // Parsing: known keys, unknown ones ignored, missing ones 0.
    const Counters c = parse_io_summary(io(10, 50, 9, 20, 10, 15, 4, 8388608, 7, 2) + " unknown=5 weird");
    CHECK(c.opens == 10 && c.open_ms == 50 && c.max_open_ms == 9 && c.resolve_ms == 20 && c.vfs_ms == 15);
    CHECK(c.bytes == 8388608 && c.scene_switches == 2 && c.lists == 3 && c.zp_decode_ms == 2.0 && c.query_dirs == 0);
    CHECK(parse_io_summary("").opens == 0);
    CHECK(enabled_from_env(nullptr) && enabled_from_env("1") && enabled_from_env("") && !enabled_from_env("0"));

    Scenes s;
    auto l1 = s.sample(io(10, 50, 9, 20, 10, 15, 4, 8388608, 7, 0), "Files", 1000);   // scene 0, first block
    CHECK(l1.size() == 1 && l1[0].find("LOAD_IO scene=0 stage=Files") == 0 && l1[0].find("closed=0") != std::string::npos);
    CHECK(l1[0].find("opens=10 open_ms=50.0 max_open_ms=9.00") != std::string::npos);
    CHECK(l1[0].find("kshim_ms=5.0") != std::string::npos);   // 50 - 20 - 10 - 15
    auto l2 = s.sample(io(10, 50, 9, 20, 10, 15, 4, 8388608, 7, 0), "Files", 2000);   // quiet block: nothing logged
    CHECK(l2.empty());
    auto l3 = s.sample(io(30, 90, 12, 40, 20, 25, 10, 20971520, 17, 0), "Kernel", 3000);   // stage change: closes scene 0
    CHECK(l3.size() == 1 && l3[0].find("closed=1") != std::string::npos && l3[0].find("opens=30 ") != std::string::npos);
    CHECK(l3[0].find("max_open_ms=12.00") != std::string::npos);   // the max rose in this scene: exact, no "<="
    CHECK(s.scenes().size() == 2 && s.scenes().back().stage == "Kernel" && s.scenes().back().d.opens == 0);
    auto l4 = s.sample(io(35, 100, 12, 42, 22, 28, 12, 25165824, 20, 0), "Kernel", 4000);   // scene 1 gets its own deltas
    CHECK(l4.size() == 1 && l4[0].find("LOAD_IO scene=1 stage=Kernel") == 0 && l4[0].find("opens=5 ") != std::string::npos);
    CHECK(l4[0].find("max_open_ms=<=12.00") != std::string::npos);   // the cumulative max did not rise here: a bound
    auto l5 = s.sample(io(40, 110, 12, 44, 24, 30, 14, 29360128, 22, 1), "Kernel", 5000);   // a zpack scene switch
    CHECK(l5.size() == 1 && l5[0].find("closed=1") != std::string::npos);
    CHECK(s.scenes().size() == 3 && s.scenes().back().id == 2);
    // A counter that goes back (restart of the counters) counts 0, not a negative delta.
    auto l6 = s.sample(io(2, 3, 1, 1, 1, 1, 1, 100, 1, 1), "Kernel", 6000);
    CHECK(l6.size() == 1 || l6.empty());
    for (const Scene& sc : s.scenes()) CHECK(sc.d.opens >= 0 && sc.d.open_ms >= 0);
    Scenes off;
    off.set_enabled(false);
    CHECK(off.sample(io(10, 50, 9, 20, 10, 15, 4, 8388608, 7, 0), "Files", 1000).empty() && off.scenes().empty());
    if (failures) {
        std::fprintf(stderr, "load_io: %d failed\n", failures);
        return 1;
    }
    std::printf("load_io: ok\n");
    return 0;
}
