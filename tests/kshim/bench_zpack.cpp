// SPDX-License-Identifier: GPL-3.0-or-later
// ZpackVfs decode microbench (ADR 0020). Synthetic data only, built in memory; single thread. Reports MB/s of
// OUTPUT (the rate the game sees) for three read patterns. This is a host PROXY: the Cortex-A57 figure comes from
// running the same decoder on the console (ADR 0020 follow-up F3). On an Apple M1, `taskpolicy -c background`
// pins the run to the efficiency cores, which ADR 0020 scales by about 0.3 to estimate an A57 at 1020 MHz.
//   bench_zpack [MiB=64] [level=19]
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "zpack_writer.hpp"

using namespace ngb::kshim;

namespace {
double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Pattern {
    const char* name;
    uint32_t len;  // bytes per read
    bool random;
};
}  // namespace

int main(int argc, char** argv) {
    const size_t mib = argc > 1 ? size_t(std::atoi(argv[1])) : 64;
    const int level = argc > 2 ? std::atoi(argv[2]) : 19;
    const std::string data = zt::synth(mib << 20, 'm', 42);
    const double t0 = now();
    const std::string c = zt::pack(data, level);
    const double tpack = now() - t0;
    MemVfs mem;
    mem.capacity = 4 * (mib << 20) + (64u << 20);
    mem.put_file("sd/game/bench.bin", c);
    std::printf("zpack bench: %zu MiB synthetic, zstd level %d, ratio %.3f, packed in %.1f s (test writer, 1 thread)\n",
                mib, level, double(c.size()) / double(data.size()), tpack);
    const Pattern pats[] = {{"sequential 128 KiB reads (direct decode)", 1u << 17, false},
                            {"sequential 4 KiB reads (block cache)", 4096, false},
                            {"random 4 KiB reads (cache mostly misses)", 4096, true}};
    std::string buf(1u << 17, '\0');
    int rc = 0;
    for (const Pattern& p : pats) {
        double best = 0;
        for (int rep = 0; rep < 5; ++rep) {
            ZpackVfs z(mem, {"sd/game"}, 8);
            IVfs::Fd fd = 0;
            if (z.open("sd/game/bench.bin", false, false, false, fd) != VfsError::Ok) return 2;
            zt::Rng r(7);
            uint64_t out = 0;
            const uint64_t total = p.random ? (data.size() / 8) : data.size();
            const double t = now();
            for (uint64_t pos = 0; out < total; pos += p.len) {
                const uint64_t off = p.random ? (r.next() % (data.size() / p.len)) * p.len : pos;
                uint32_t got = 0;
                if (z.read(fd, off, &buf[0], p.len, got) != VfsError::Ok || got != p.len) return 3;
                if (rep == 0 && std::memcmp(buf.data(), data.data() + off, got) != 0) rc = 4;
                out += got;
            }
            const double mbs = double(out) / 1e6 / (now() - t);
            if (mbs > best) best = mbs;
            z.close(fd);
        }
        std::printf("  %-44s %8.0f MB/s output (best of 5)\n", p.name, best);
    }
    if (rc) std::printf("  MISMATCH: decoded bytes differ from the original\n");
    return rc;
}
