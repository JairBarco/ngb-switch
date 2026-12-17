// SPDX-License-Identifier: GPL-3.0-or-later
// ZpackVfs decode microbench (ADR 0020). Synthetic data only, built in memory; single thread. Reports MB/s of
// OUTPUT (the rate the game sees) for three read patterns. This is a host PROXY: the Cortex-A57 figure comes from
// running the same decoder on the console (ADR 0020 follow-up F3). On an Apple M1, `taskpolicy -c background`
// pins the run to the efficiency cores, which ADR 0020 scales by about 0.3 to estimate an A57 at 1020 MHz.
//   bench_zpack [MiB=64] [level=19]
// Rows 1 to 3 are v1 patterns on one synthetic file. Rows 4 to 7 (ADR 0034, gate G4) read a variant of a base file: the
// variant stored as plain v1 blocks (the comparison row), then as v2 reference blocks with the base cold and with the
// base blocks cached, and a v2 copy of the base (every block a duplicate). They report MB/s and the slowest single read.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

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

// One v2 row: `file` is read with 128 KiB sequential reads through a fresh ZpackVfs (best MB/s of 5 runs, worst single
// read of any run). `warm_base` first reads the base file so its blocks are cached (cache_ref_bases on).
struct RowResult {
    double mbs = 0, worst_ms = 0;
    bool ok = true;
};

RowResult run_row(MemVfs& mem, const std::string& file, const std::string& want, bool warm_base, const std::string& base,
                  const std::string& base_want) {
    RowResult r;
    std::string buf(1u << 17, '\0');
    for (int rep = 0; rep < 5; ++rep) {
        ZpackOptions o;
        o.readahead_base = o.readahead_max = 0;
        o.cache_bytes = warm_base ? 2 * (want.size() + base_want.size()) : (16u << 20);
        o.cache_ref_bases = warm_base;
        ZpackVfs z(mem, {"sd/game"}, o);
        IVfs::Fd fd = 0;
        if (warm_base) {
            if (z.open("sd/game/" + base, false, false, false, fd) != VfsError::Ok) std::exit(2);
            for (uint64_t off = 0; off < base_want.size(); off += buf.size() / 2) {  // half-block reads: cached, not direct
                uint32_t got = 0;
                if (z.read(fd, off, &buf[0], uint32_t(buf.size() / 2), got) != VfsError::Ok) std::exit(3);
            }
            z.close(fd);
            // The base file's own blocks are cached now; the variant's reference blocks use them (cache hit).
        }
        if (z.open("sd/game/" + file, false, false, false, fd) != VfsError::Ok) std::exit(2);
        uint64_t out = 0;
        double worst = 0;
        const double t = now();
        for (uint64_t off = 0; off < want.size(); off += buf.size()) {
            uint32_t got = 0;
            const double t1 = now();
            if (z.read(fd, off, &buf[0], uint32_t(buf.size()), got) != VfsError::Ok) std::exit(3);
            worst = std::max(worst, now() - t1);
            if (rep == 0 && std::memcmp(buf.data(), want.data() + off, got) != 0) r.ok = false;
            out += got;
        }
        const double mbs = double(out) / 1e6 / (now() - t);
        r.mbs = std::max(r.mbs, mbs);
        r.worst_ms = rep == 0 ? worst * 1e3 : std::min(r.worst_ms, worst * 1e3);
        z.close(fd);
    }
    return r;
}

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
    // ---- ADR 0034 rows (gate G4)
    std::string var = data;
    for (size_t k = 3; (k + 1) * 2048 <= var.size(); k += 4) var.replace(k * 2048, 2048, zt::synth(2048, 'r', 900000 + k));
    const double t2 = now();
    const auto v2 = zt::pack_v2({{"movie/a.bin", data}, {"movie/b.bin", var}, {"movie/c.bin", data}}, level);
    const std::string plain = zt::pack(var, level);
    std::printf("  v2 rows: variant and a copy of the base, packed in %.1f s (test writer); stored: v1 variant %.3f of it, "
                "v2 variant %.3f, v2 copy %.5f\n",
                now() - t2, double(plain.size()) / double(var.size()), double(v2.at("movie/b.bin").size()) / double(var.size()),
                double(v2.at("movie/c.bin").size()) / double(data.size()));
    MemVfs mem2;
    mem2.capacity = 8 * (mib << 20) + (64u << 20);
    mem2.put_file("sd/game/movie/a.bin", v2.at("movie/a.bin"));
    mem2.put_file("sd/game/movie/b.bin", v2.at("movie/b.bin"));
    mem2.put_file("sd/game/movie/c.bin", v2.at("movie/c.bin"));
    mem2.put_file("sd/game/plain.bin", plain);
    mem2.put_file("sd/game/plain0.bin", c);  // the base's data stored plain (v1): the comparison row of the dup row
    struct Row {
        const char* name;
        const char* file;
        const std::string* want;
        bool warm;
    };
    const Row rows[] = {{"plain block (v1) of the variant", "plain.bin", &var, false},
                        {"v2 ref block, base cold", "movie/b.bin", &var, false},
                        {"v2 ref block, base cached", "movie/b.bin", &var, true},
                        {"plain block (v1) of the base", "plain0.bin", &data, false},
                        {"v2 dup block", "movie/c.bin", &data, false}};
    for (const Row& row : rows) {
        const RowResult r = run_row(mem2, row.file, *row.want, row.warm, "movie/a.bin", data);
        std::printf("  %-44s %8.0f MB/s output, worst block %.2f ms\n", row.name, r.mbs, r.worst_ms);
        if (!r.ok) rc = 4;
    }
    if (rc) std::printf("  MISMATCH: decoded bytes differ from the original\n");
    return rc;
}
