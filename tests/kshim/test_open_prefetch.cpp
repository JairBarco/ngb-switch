// SPDX-License-Identifier: GPL-3.0-or-later
// src/kshim/open_prefetch: learning sequences from a synthetic IO trace, the list file round trip, matching opens,
// the no-op without a list, bounds, and the non-blocking contract. Synthetic paths only (no game data).
#include <atomic>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "../platform/check.hpp"
#include "open_prefetch.hpp"

using ngb::kshim::OpenPrefetch;

namespace {
// A trace line: <guest_ns> <wall_ms> <op> <tid> <dur_us> <offset> <len> <got> <err> <path>
std::string line(unsigned long long ns, const char* op, const char* err, const std::string& path) {
    return std::to_string(ns) + " 0.0 " + op + " t0 1.0 0 0 0 " + err + " " + path + "\n";
}
const std::string kRoot = "/host/run/root/game";
// Two scenes 5 s apart: scene A opens a1..a5 (a2 twice), scene B opens b1..b4; plus noise the learner must skip.
std::string synthetic_trace() {
    std::string t = "# ngb host io trace v1\n";
    unsigned long long ns = 1'000'000'000ull;
    t += line(ns, "open", "not_found", kRoot + "/Missing.bin");
    t += line(ns, "open", "ok", "/host/run/root/cache/outside.bin");   // outside the root
    for (const char* f : {"Scene/A1.xpr", "scene/a2.xpr", "scene/a3.xpr", "scene/a2.xpr", "scene/a4.xpr", "scene/a5.xpr"}) {
        ns += 50'000'000ull;
        t += line(ns, "open", "ok", kRoot + "/" + f);
        t += line(ns, "read", "ok", kRoot + "/" + f);
    }
    ns += 5'000'000'000ull;
    for (const char* f : {"level/b1.dat", "level/b2.dat", "level/b3.dat", "level/b4.dat"}) {
        ns += 10'000'000ull;
        t += line(ns, "open", "ok", kRoot + "/" + f);
    }
    ns += 5'000'000'000ull;
    t += line(ns, "open", "ok", kRoot + "/lonely/c1.dat");   // a sequence of one: dropped
    return t;
}
}  // namespace

TEST(normalize) {
    CHECK(OpenPrefetch::normalize_path("D:\\Media\\\\X.XPR") == "d:/media/x.xpr");
    CHECK(OpenPrefetch::normalize_path("D:\\Media\\X.xpr", "d:") == "media/x.xpr");
    CHECK(OpenPrefetch::normalize_path("/a/root/game/f.bin", "/a/root/game") == "f.bin");
    CHECK(OpenPrefetch::normalize_path("/a/root/gamex/f.bin", "/a/root/game") == "/a/root/gamex/f.bin");   // not a prefix dir
}

TEST(learn_cuts_scenes_and_skips_noise) {
    const std::string list = OpenPrefetch::learn(synthetic_trace(), kRoot);
    const std::string want = "# ngb open-prefetch v1\nseq\nscene/a1.xpr\nscene/a2.xpr\nscene/a3.xpr\nscene/a4.xpr\nscene/a5.xpr\n"
                             "seq\nlevel/b1.dat\nlevel/b2.dat\nlevel/b3.dat\nlevel/b4.dat\n";
    CHECK(list == want);
    CHECK(list.find("outside") == std::string::npos);
    CHECK(list.find("missing") == std::string::npos);
    CHECK(list.find("lonely") == std::string::npos);
}

TEST(no_list_is_a_noop) {
    OpenPrefetch p;
    CHECK(!p.active());
    CHECK(p.on_open("scene/a1.xpr", 1).empty());
    CHECK(p.stats().opens == 0);
    CHECK(!p.load_file("/nonexistent/ngb-open-prefetch.txt"));
    CHECK(!p.load_text("not a list\nseq\nx\n"));
    CHECK(!p.load_text("# ngb open-prefetch v1\n"));
    CHECK(!p.active());
    CHECK(p.on_open("x", 1).empty());
}

TEST(on_open_returns_the_next_paths) {
    OpenPrefetch p("D:", 3);
    CHECK(p.load_text(OpenPrefetch::learn(synthetic_trace(), kRoot)));
    CHECK(p.active());
    CHECK(p.sequences() == 2);
    CHECK(p.entries() == 9);
    // The guest's own path form meets the learned one through the root and the normalisation.
    const std::vector<std::string> a = p.on_open("D:\\Scene\\A1.XPR", 1'000'000'000ull);
    CHECK((a == std::vector<std::string>{"scene/a2.xpr", "scene/a3.xpr", "scene/a4.xpr"}));
    // Already suggested paths are not suggested again; the opened one never is.
    const std::vector<std::string> b = p.on_open("d:/scene/a2.xpr", 1'100'000'000ull);
    CHECK((b == std::vector<std::string>{"scene/a5.xpr"}));
    CHECK(p.on_open("d:/scene/a5.xpr", 1'200'000'000ull).empty());   // end of its sequence
    CHECK(p.on_open("d:/unknown.bin", 1'300'000'000ull).empty());
    const OpenPrefetch::Stats s = p.stats();
    CHECK(s.opens == 4 && s.matched == 3 && s.suggested == 4);
    // A long pause forgets: the scene entered again warms again.
    const std::vector<std::string> again = p.on_open("d:/scene/a1.xpr", 60'000'000'000ull);
    CHECK(again.size() == 3);
}

TEST(bounds) {
    std::string big = "# ngb open-prefetch v1\nseq\n";
    for (std::size_t i = 0; i < OpenPrefetch::kMaxEntries + 100; ++i) big += "f/" + std::to_string(i) + "\n";
    big += "seq\n" + std::string(OpenPrefetch::kMaxPathLen + 1, 'x') + "\n";
    OpenPrefetch p({}, 100);   // ahead is capped
    CHECK(p.load_text(big));
    CHECK(p.entries() == OpenPrefetch::kMaxEntries);
    CHECK(p.on_open("f/0", 1).size() == OpenPrefetch::kMaxAhead);
}

TEST(never_blocks_under_contention) {
    OpenPrefetch p;
    CHECK(p.load_text(OpenPrefetch::learn(synthetic_trace(), kRoot)));
    std::atomic<bool> go{false};
    std::atomic<unsigned long> calls{0};
    std::vector<std::thread> th;
    for (int i = 0; i < 4; ++i)
        th.emplace_back([&] {
            while (!go.load()) std::this_thread::yield();
            for (int k = 0; k < 2000; ++k) {
                (void)p.on_open(k % 2 ? "scene/a1.xpr" : "level/b1.dat", static_cast<unsigned long long>(k) * 1000);
                calls.fetch_add(1);
            }
        });
    go = true;
    for (auto& t : th) t.join();
    const OpenPrefetch::Stats s = p.stats();
    CHECK(calls.load() == 8000);
    CHECK(s.opens + s.contended == 8000);   // every call either ran or returned at once
}

TEST(env_switch) {
    unsetenv("NGB_IO_OPEN_PREFETCH");
    CHECK(!OpenPrefetch::enabled_from_env());
    setenv("NGB_IO_PREFETCH", "1", 1);   // the zpack read-ahead's switch: not this one
    CHECK(!OpenPrefetch::enabled_from_env());
    unsetenv("NGB_IO_PREFETCH");
    setenv("NGB_IO_OPEN_PREFETCH", "1", 1);
    CHECK(OpenPrefetch::enabled_from_env());
    setenv("NGB_IO_OPEN_PREFETCH", "0", 1);
    CHECK(!OpenPrefetch::enabled_from_env());
    unsetenv("NGB_IO_OPEN_PREFETCH");
}
