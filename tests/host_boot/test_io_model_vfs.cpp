// SPDX-License-Identifier: GPL-3.0-or-later
// tools/host-boot/io_model_vfs.hpp: spec parsing, the delay arithmetic, wall vs guest time, and the trace format.
// Synthetic files in a MemVfs; time is faked, nothing sleeps.
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>

#include "../platform/check.hpp"
#include "io_model_vfs.hpp"

using namespace ngb::hostboot;
using namespace ngb::kshim;

namespace {
struct Fake {
    uint64_t now = 1000;
    uint64_t slept = 0, charged = 0;
    int64_t guest = 5'000'000;
    bool guest_thread = true;
    IoHooks hooks() {
        IoHooks h;
        h.now_ns = [this] { return now; };
        h.sleeper = [this](uint64_t ns) { slept += ns; now += ns; };
        h.on_guest_thread = [this] { return guest_thread; };
        h.guest_ns = [this] { return guest; };
        h.charge_guest = [this](uint64_t ns) { charged += ns; guest += int64_t(ns); };
        return h;
    }
};
IoModelSpec spec(const char* t) {
    IoModelSpec s;
    std::string err;
    CHECK(parse_io_model(t, s, err));
    return s;
}
void seed(MemVfs& m) { m.put_file("r/game/a.bin", std::string(4'000'000, 'x')); }
}  // namespace

TEST(parse_defaults_and_off) {
    CHECK(!spec("").on);
    CHECK(!spec("off").on);
    const IoModelSpec d = spec("on");
    CHECK(d.on && d.game.open_ms == 3 && d.mode == IoMode::Wall && d.game.bw_mbs == 40.0);
    CHECK(d.fat.stat_ms == 10 && d.fat.dirent_ms == 1 && d.fat.wbw_mbs == 20);
    const IoModelSpec f = spec("flat");
    CHECK(f.game.open_ms == 38 && f.fat.open_ms == 38 && f.fat.stat_ms == 0);
    const IoModelSpec c = spec("open=50,read=1,stat=2,dir=3,bw=0,mode=guest,fstat=7,fdirent=2,fwbw=5,fwrite=4");
    CHECK(c.on && c.game.open_ms == 50 && c.game.read_ms == 1 && c.game.stat_ms == 2 && c.game.dir_ms == 3 &&
          c.game.bw_mbs == 0 && c.mode == IoMode::Guest);
    CHECK(c.fat.stat_ms == 7 && c.fat.dirent_ms == 2 && c.fat.wbw_mbs == 5 && c.fat.write_ms == 4);
    CHECK(spec("flat,open=10").game.open_ms == 10);
    CHECK(spec("open=10,flat").game.open_ms == 38);  // a later preset replaces earlier items
}

TEST(parse_rejects_garbage) {
    IoModelSpec s;
    std::string err;
    CHECK(!parse_io_model("open=abc", s, err));
    CHECK(!parse_io_model("open=-1", s, err));
    CHECK(!parse_io_model("bogus=1", s, err));
    CHECK(!parse_io_model("mode=fast", s, err));
    CHECK(!parse_io_model("nonsense", s, err));
}

TEST(off_adds_no_delay_and_passes_through) {
    MemVfs m;
    seed(m);
    Fake f;
    IoModelVfs v(m, IoModelSpec(), f.hooks(), nullptr);
    IVfs::Fd fd = 0;
    CHECK(v.open("r/game/a.bin", false, false, false, fd) == VfsError::Ok);
    char b[16];
    uint32_t got = 0;
    CHECK(v.read(fd, 0, b, 16, got) == VfsError::Ok && got == 16 && b[0] == 'x');
    CHECK(v.close(fd) == VfsError::Ok);
    CHECK(f.slept == 0 && f.charged == 0);
    CHECK(v.open("r/game/missing", false, false, false, fd) == VfsError::NotFound);
}

TEST(wall_mode_sleeps_never_charges_guest) {
    MemVfs m;
    seed(m);
    Fake f;
    IoModelVfs v(m, spec("open=38,read=0.5,bw=40"), f.hooks(), nullptr);
    IVfs::Fd fd = 0;
    CHECK(v.open("r/game/a.bin", false, false, false, fd) == VfsError::Ok);
    CHECK(f.slept == 38'000'000 - 0);  // fake clock does not advance during the real call
    std::string buf(4'000'000, '\0');
    uint32_t got = 0;
    CHECK(v.read(fd, 0, &buf[0], 4'000'000, got) == VfsError::Ok && got == 4'000'000);
    // 0.5 ms + 4 MB at 40 MB/s = 100 ms
    CHECK(f.slept == 38'000'000 + 500'000 + 100'000'000);
    CHECK(f.charged == 0 && f.guest == 5'000'000);
    CHECK(v.counters().opens == 1 && v.counters().reads == 1);
}

TEST(guest_mode_charges_guest_thread_sleeps_worker) {
    MemVfs m;
    seed(m);
    Fake f;
    IoModelVfs v(m, spec("open=38,mode=guest"), f.hooks(), nullptr);
    IVfs::Fd fd = 0;
    CHECK(v.open("r/game/a.bin", false, false, false, fd) == VfsError::Ok);
    CHECK(f.charged == 38'000'000 && f.slept == 0);
    f.guest_thread = false;  // the I/O worker: not guest visible, so it sleeps
    char b[8];
    uint32_t got = 0;
    CHECK(v.read(fd, 0, b, 8, got) == VfsError::Ok);
    CHECK(f.charged == 38'000'000 && f.slept > 0);
}

TEST(both_mode_does_both_and_real_time_is_subtracted) {
    MemVfs m;
    seed(m);
    Fake f;
    auto h = f.hooks();
    int calls = 0;
    h.now_ns = [&f, &calls] { return f.now + (++calls == 3 ? 8'000'000 : 0); };  // the open itself "took" 8 ms
    IoModelVfs v(m, spec("open=38,mode=both"), h, nullptr);
    IVfs::Fd fd = 0;
    v.open("r/game/a.bin", false, false, false, fd);
    CHECK(f.charged == 38'000'000);
    CHECK(f.slept == 30'000'000);
}

TEST(stat_and_dir_use_their_own_delay) {
    MemVfs m;
    seed(m);
    Fake f;
    IoModelVfs v(m, spec("open=0,stat=2,dir=3,dirent=0"), f.hooks(), nullptr);
    VfsStat st;
    CHECK(v.stat("r/game/a.bin", st) == VfsError::Ok && st.size == 4'000'000);
    std::vector<VfsEntry> ents;
    CHECK(v.list_dir("r/game", ents) == VfsError::Ok && ents.size() == 1);
    CHECK(f.slept == 7'000'000);  // stat 2 + dir 3 + one entry x (dirent 0 + its stat 2): the backend stats each entry
    CHECK(v.counters().stats == 1 && v.counters().dirs == 1);
}

TEST(trace_lines) {
    char path[] = "/tmp/ngb_io_trace_test_XXXXXX";
    const int tfd = mkstemp(path);
    CHECK(tfd >= 0);
    std::FILE* tf = fdopen(tfd, "w");
    {
        MemVfs m;
        seed(m);
        Fake f;
        IoModelVfs v(m, IoModelSpec(), f.hooks(), tf);  // trace without the model
        IVfs::Fd fd = 0;
        v.open("r/game/a.bin", false, false, false, fd);
        char b[100];
        uint32_t got = 0;
        v.read(fd, 4096, b, 100, got);
        v.close(fd);
        VfsStat st;
        v.stat("r/game/none", st);
        std::vector<VfsEntry> e;
        v.list_dir("r/game", e);
    }  // destructor closes the file
    std::FILE* in = std::fopen(path, "r");
    char line[512];
    std::vector<std::string> lines;
    while (std::fgets(line, sizeof line, in)) lines.push_back(line);
    std::fclose(in);
    std::remove(path);
    CHECK(lines.size() == 5);
    CHECK(lines[0][0] == '#');
    CHECK(lines[1] == "5000000 0.0 open t0 0.0 0 0 4000000 ok r/game/a.bin\n");
    CHECK(lines[2] == "5000000 0.0 read t0 0.0 4096 100 100 ok r/game/a.bin\n");
    CHECK(lines[3].find(" stat t0 ") != std::string::npos && lines[3].find("not_found r/game/none") != std::string::npos);
    CHECK(lines[4].find(" dir t0 ") != std::string::npos && lines[4].find(" 1 ok r/game\n") != std::string::npos);
}

TEST(determinism_wall_mode_leaves_data_and_guest_clock_identical) {
    MemVfs m;
    seed(m);
    Fake a, b;
    IoModelVfs off(m, IoModelSpec(), a.hooks(), nullptr);
    IoModelVfs on(m, spec("on"), b.hooks(), nullptr);
    IVfs::Fd fa = 0, fb = 0;
    off.open("r/game/a.bin", false, false, false, fa);
    on.open("r/game/a.bin", false, false, false, fb);
    char x[64], y[64];
    uint32_t ga = 0, gb = 0;
    off.read(fa, 1000, x, 64, ga);
    on.read(fb, 1000, y, 64, gb);
    CHECK(ga == gb && std::memcmp(x, y, 64) == 0);
    CHECK(a.guest == b.guest && b.charged == 0);
}

TEST(fat_class_open_costs_n_plus_8_ops_like_the_console) {
    // The IO lead's finding: a writable open does about N+8 stat/readdir ops. With 70 files in Z: that is 78 ops at
    // 10 ms: ~780 ms, near the RC12 max of 829 ms. Paths outside the game folder are the FAT class.
    MemVfs m;
    m.put_file("r/game/a.bin", "x");
    for (int i = 0; i < 70; ++i) m.put_file("r/cache/Z/f" + std::to_string(i), "y");
    Fake f;
    IoModelVfs v(m, spec("on,fdirent=0"), f.hooks(), nullptr, "r/game");
    VfsStat st;
    std::vector<VfsEntry> ents;
    v.list_dir("r/cache/Z", ents);                   // fdir 10 + 70 x (fdirent 0 + the backend's fstat 10)
    for (int i = 0; i < 7; ++i) v.stat("r/cache/Z/none", st);
    CHECK(f.slept == 78u * 10'000'000u);
    const uint64_t before = f.slept;
    IVfs::Fd fd = 0;
    v.open("r/cache/Z/f1", false, false, false, fd);  // the backend's fstat 10 + fopen 10
    CHECK(f.slept - before == 20'000'000u);
    v.stat("r/game/a.bin", st);                       // game class: stat free
    CHECK(f.slept - before == 20'000'000u);
}

TEST(dirent_and_write_costs) {
    MemVfs m;
    m.put_dir("r/cache");
    for (int i = 0; i < 5; ++i) m.put_file("r/cache/f" + std::to_string(i), "y");
    Fake f;
    IoModelVfs v(m, spec("fdir=10,fdirent=2,fopen=0,fstat=0,fwrite=1,fwbw=1"), f.hooks(), nullptr, "r/game");
    std::vector<VfsEntry> ents;
    v.list_dir("r/cache", ents);
    CHECK(f.slept == 20'000'000u);  // 10 + 5 x 2
    IVfs::Fd fd = 0;
    CHECK(v.open("r/cache/new", true, true, true, fd) == VfsError::Ok);
    const uint64_t t = f.slept;
    uint32_t put = 0;
    std::string blob(500'000, 'z');
    CHECK(v.write(fd, 0, blob.data(), uint32_t(blob.size()), put) == VfsError::Ok && put == 500'000);
    CHECK(f.slept - t == 1'000'000u + 500'000'000u);  // 1 ms + 0.5 MB at 1 MB/s
    CHECK(v.counters().writes == 1);
}

// RC15: open_known (NGB_IO_OPEN_HINT) skips the backend's stat; list_names (NGB_IO_FAST_LIST) skips the per-entry stats.
TEST(open_hint_and_name_listing_pricing) {
    MemVfs m;
    for (int i = 0; i < 5; ++i) m.put_file("r/cache/Z/f" + std::to_string(i), "y");
    Fake f;
    IoModelVfs v(m, spec("on"), f.hooks(), nullptr, "r/game");  // FAT: fopen 10, fstat 10, fdir 10, fdirent 1
    VfsStat st;
    CHECK(m.stat("r/cache/Z/f1", st) == VfsError::Ok);
    IVfs::Fd fd = 0;
    uint64_t t = f.slept;
    CHECK(v.open("r/cache/Z/f1", false, false, false, fd) == VfsError::Ok && f.slept - t == 20'000'000u);
    v.close(fd);
    t = f.slept;
    CHECK(v.open_known("r/cache/Z/f1", false, false, false, st, fd) == VfsError::Ok && f.slept - t == 10'000'000u);
    v.close(fd);
    std::vector<VfsEntry> ents;
    t = f.slept;
    CHECK(v.list_dir("r/cache/Z", ents) == VfsError::Ok && f.slept - t == 10'000'000u + 5u * 11'000'000u);
    std::vector<std::string> names;
    t = f.slept;
    CHECK(v.list_names("r/cache/Z", names) == VfsError::Ok && names.size() == 5 && f.slept - t == 15'000'000u);
    CHECK(v.counters().opens == 2 && v.counters().dirs == 2);
}
