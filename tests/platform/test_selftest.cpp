// SPDX-License-Identifier: GPL-3.0-or-later
// The self-test chain scaffold (src/platform/selftest.hpp): off by default, env parsing, chain state round trip, mode
// selection with skipped modes, checkpoints, watchdog, tile statistics and their comparison. Synthetic frames only.
#define NGB_TEST_NAME "platform_selftest"
#include "check.hpp"

#include <algorithm>
#include <map>
#include <string>

#include "../../src/platform/selftest.hpp"

using namespace ngb::platform::selftest;

namespace {
Config cfg(const std::map<std::string, std::string>& env) {
    return config_from([&env](const char* n) -> const char* {
        auto it = env.find(n);
        return it == env.end() ? nullptr : it->second.c_str();
    });
}
struct Host final : SelfTestHost {
    bool deko3d = false;
    bool mode_available(const ModeSpec& m) const override { return m.backend != "deko3d" || deko3d; }
};
std::vector<std::uint8_t> frame(int w, int h, int shift) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            std::uint8_t* p = &px[(static_cast<std::size_t>(y) * w + x) * 4];
            p[0] = static_cast<std::uint8_t>((x + shift) * 4), p[1] = static_cast<std::uint8_t>(y * 3), p[2] = 90, p[3] = 255;
        }
    return px;
}
}  // namespace

TEST(off_by_default) {
    CHECK(!cfg({}).enabled);
    CHECK(!cfg({{"NGB_SELFTEST", "0"}}).enabled);
    CHECK(!cfg({{"NGB_SELFTEST", "yes"}}).enabled);
    Host h;
    ChainState st;
    CHECK(next_mode(cfg({}), default_modes(), h, &st) == -1);
}

TEST(env_values) {
    const Config c = cfg({{"NGB_SELFTEST", "1"}});
    CHECK(c.enabled && c.modes.size() == 4 && c.modes[3] == "M3" && c.checkpoints.empty() && c.error.empty());
    const Config d = cfg({{"NGB_SELFTEST", "1"}, {"NGB_SELFTEST_MODES", "M1, M3"}, {"NGB_SELFTEST_FLIPS", "600,1800,5400"},
                          {"NGB_SELFTEST_WATCHDOG_MS", "15000"}});
    CHECK(d.modes.size() == 2 && d.modes[1] == "M3");
    CHECK(d.checkpoints.size() == 3 && d.checkpoints[2] == 5400 && d.watchdog_ms == 15000 && d.error.empty());
    const Config e = cfg({{"NGB_SELFTEST", "1"}, {"NGB_SELFTEST_FLIPS", "600,300"}, {"NGB_SELFTEST_MODE_MS", "5"}});
    CHECK(e.checkpoints.empty() && !e.error.empty() && e.mode_ms == 90000);
}

TEST(chain_state_round_trip) {
    ChainState a;
    a.next = 3;
    a.results = {{"M0", "pass"}, {"M1", "fail:watchdog"}, {"M2", "skipped:not-built"}};
    ChainState b;
    CHECK(ChainState::parse(a.serialize(), &b));
    CHECK(b.next == 3 && b.results == a.results);
    CHECK(!ChainState::parse("garbage\nnext=1\n", &b));
    CHECK(!ChainState::parse("ngb-selftest 1\nM0=pass\n", &b));   // no next=
    CHECK(!ChainState::parse("ngb-selftest 1\nnext=x\n", &b));
}

TEST(modes_not_built_are_skipped) {
    const Config c = cfg({{"NGB_SELFTEST", "1"}, {"NGB_SELFTEST_MODES", "M0,M1,M9,M3"}});
    Host h;   // no deko3d in this package
    ChainState st;
    CHECK(next_mode(c, default_modes(), h, &st) == 1);   // M0 needs deko3d: skipped, M1 runs
    CHECK(st.next == 1 && st.results.size() == 1 && st.results[0].second == "skipped:not-built");
    st.results.emplace_back("M1", "pass");
    ++st.next;
    CHECK(next_mode(c, default_modes(), h, &st) == -1);   // M9 unknown, M3 not built: done
    CHECK(st.results.size() == 4 && st.results[2].second == "skipped:unknown");
    h.deko3d = true;
    ChainState s2;
    CHECK(next_mode(c, default_modes(), h, &s2) == 0);
}

TEST(checkpoints_and_watchdog) {
    Checkpoints cp({10, 20, 30});
    CHECK(!cp.due(9) && cp.due(10) && !cp.due(10) && !cp.due(19));
    CHECK(cp.due(35) && cp.done() && !cp.due(40));   // 20 and 30 skipped past: one report
    Watchdog w(20000);
    CHECK(!w.expired(1000000));   // not armed before the first flip
    w.flip(1000);
    CHECK(!w.expired(21000) && w.expired(21001));
}

TEST(tile_stats_and_compare) {
    const std::vector<std::uint8_t> a = frame(64, 48, 0), b = frame(64, 48, 0), c = frame(64, 48, 8);
    const TileStats sa = tile_stats(a.data(), 64, 48), sb = tile_stats(b.data(), 64, 48), sc = tile_stats(c.data(), 64, 48);
    CHECK(sa.tiles_x == 4 && sa.tiles_y == 3 && sa.mean.size() == 12);
    CHECK(selftest_line("M1", 600, sa) == selftest_line("M1", 600, sb));
    CHECK(selftest_line("M1", 600, sa).rfind("SELFTEST mode=M1 flip=600 size=64x48 tiles=4x3 ahash=", 0) == 0);
    CHECK(tiles_line("M1", 600, sa).rfind("SELFTEST_TILES mode=M1 flip=600 tile=16 tiles=4x3 means=", 0) == 0);
    const std::string tl = tiles_line("M1", 600, sa);
    CHECK(std::count(tl.begin(), tl.end(), ',') == 11);
    const TileCompare same = compare_tiles(sa, sb, 2), moved = compare_tiles(sa, sc, 2);
    CHECK(!same.size_mismatch && same.tiles_over == 0.0 && same.hash_distance == 0);
    CHECK(moved.tiles_over > 0.5);
    const std::vector<std::uint8_t> small = frame(32, 32, 0);
    CHECK(compare_tiles(sa, tile_stats(small.data(), 32, 32), 2).size_mismatch);
    CHECK(tile_stats(nullptr, 4, 4).mean.empty());
    // A flat tile has zero variance; a 0/255 checker has a large one.
    std::vector<std::uint8_t> chk(16 * 16 * 4, 255);
    for (int i = 0; i < 16 * 16; ++i)
        if ((i + i / 16) & 1) chk[4 * i] = chk[4 * i + 1] = chk[4 * i + 2] = 0;
    const TileStats sk = tile_stats(chk.data(), 16, 16);
    CHECK(sk.var[0] > 10000 && sa.var.size() == 12);
}
