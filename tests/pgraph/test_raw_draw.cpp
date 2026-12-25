// SPDX-License-Identifier: GPL-3.0-or-later
// The backend-independent part of raw-attribute draws (src/pgraph/raw_draw.hpp): range packing, placement, the
// per-draw attribute block, the sequential-list rule, the block memo and the GPU-VP switch, on synthetic attributes.
#include "../../src/pgraph/raw_draw.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
namespace raw = ngb::pgraph::raw;
using ngb::gfx::NvFfAttr;

NvFfAttr attr(const std::uint8_t* p, std::uint32_t bytes, std::uint32_t stride, std::uint8_t type, std::uint8_t count) {
    NvFfAttr a;
    a.data = p;
    a.bytes = bytes;
    a.stride = stride;
    a.type = type;
    a.count = count;
    return a;
}

void packing() {
    alignas(16) static std::uint8_t mem[4096];
    std::array<NvFfAttr, 16> a{};
    a[0] = attr(mem + 0, 96, 32, 2, 3);           // position, interleaved
    a[3] = attr(mem + 12, 84, 32, 0, 4);          // colour in the same vertices: overlaps
    a[9] = attr(mem + 96 + 200, 40, 8, 2, 2);     // starts within 256 bytes of the end: merged
    a[2] = attr(mem + 2001, 30, 6, 5, 3);         // far away, odd address: its own range
    a[5] = attr(mem + 3000, 0, 0, 2, 0);          // inline value (count 0): not copied
    a[7] = attr(nullptr, 64, 16, 2, 4);           // no data: not copied
    const raw::Ranges rs = raw::ranges(a);
    check(rs.n == 2, "two ranges");
    check(rs.r[0].lo == reinterpret_cast<std::uintptr_t>(mem) && rs.r[0].hi == reinterpret_cast<std::uintptr_t>(mem + 336),
          "interleaved and near streams merged");
    check(rs.r[1].lo == reinterpret_cast<std::uintptr_t>(mem + 2001) && rs.r[1].len() == 30, "far stream alone");
    check(rs.of[0] == 0 && rs.of[3] == 0 && rs.of[9] == 0 && rs.of[2] == 1, "range per attribute");
    check(raw::copy_bytes(rs) == raw::kSlack + (336 + raw::kSlack) + (30 + raw::kSlack), "copy bytes");
    // Placement keeps each range's address modulo 4.
    check(raw::place(0, rs.r[0]) == 0, "aligned range at 0");
    check(raw::place(336, rs.r[1]) == 337, "odd range keeps its alignment");
    check(raw::place(5, rs.r[0]) == 8, "next word");
    const std::uint64_t rbase[2] = {64, 1000 + 1};
    std::uint32_t w[ngb::gfx::kNvFfDrawWords];
    raw::layout(a, rs, rbase, w);
    check(w[0] == 64 && w[1] == (32u | 2u << 16 | 3u << 24), "attribute 0 block");
    check(w[6] == 64 + 12 && w[7] == (32u | 0u << 16 | 4u << 24), "attribute 3 inside range 0");
    check(w[18] == 64 + 296 && w[19] == (8u | 2u << 16 | 2u << 24), "attribute 9");
    check(w[4] == 1001 && w[5] == (6u | 5u << 16 | 3u << 24), "attribute 2 in range 1");
    check(w[10] == 0 && w[11] == 0 && w[14] == 0 && w[15] == 0, "inline and empty attributes stay zero");
    std::array<NvFfAttr, 16> none{};
    check(raw::ranges(none).n == 0 && raw::copy_bytes(raw::ranges(none)) == raw::kSlack, "no arrays");
}

void sequential() {
    ngb::gfx::NvIndexGen g;
    g.prim = ngb::gfx::vtx::kTriangles;
    g.n = g.count = 6;
    check(raw::sequential(&g, false), "plain triangle list");
    check(!raw::sequential(&g, true), "list already in the ring");
    check(!raw::sequential(nullptr, false), "explicit list");
    const std::uint32_t gidx[6] = {0, 1, 2, 2, 1, 3};
    g.gidx = gidx;
    check(!raw::sequential(&g, false), "indexed positions");
    g.gidx = nullptr;
    g.prim = ngb::gfx::vtx::kTriStrip;
    check(!raw::sequential(&g, false), "strip");
}

void memo() {
    raw::BlockMemo m;
    ngb::gfx::NvFfDraw ff;
    ff.state[3] = 7;
    check(!m.ff_same(ff), "nothing written yet");
    m.ff_written(ff);
    check(m.ff_same(ff), "same FF state");
    ff.state[100] = 1;
    check(!m.ff_same(ff), "FF state changed");

    std::vector<std::uint32_t> prog(ngb::gfx::kNvVpProgramWords, 5);
    ngb::gfx::NvVpDraw vp;
    vp.program = prog.data();
    m.program_written(vp);
    check(m.program_same(vp), "same program words");
    prog[9] = 6;
    check(!m.program_same(vp), "program words changed, no hash");
    vp.program_hash = 42;
    m.program_written(vp);
    prog[9] = 7;
    check(m.program_same(vp), "hash decides when given");
    vp.program_hash = 43;
    check(!m.program_same(vp), "other hash");

    vp.const_gen = 9;
    vp.state[0] = 1;
    m.state_written(vp);
    vp.state[ngb::gfx::kNvVpHeaderWords + 5] = 3;   // a constant: the generation vouches for those
    check(m.state_same(vp), "same generation and header");
    vp.state[2] = 4;
    check(!m.state_same(vp), "header changed");
    vp.state[2] = 0;
    vp.const_gen = 10;
    check(!m.state_same(vp), "new generation");
    vp.const_gen = 0;
    m.state_written(vp);
    vp.state[ngb::gfx::kNvVpHeaderWords + 6] = 1;
    check(!m.state_same(vp), "no generation: the whole block decides");
    m.forget();
    check(!m.ff_same(ff) && !m.program_same(vp) && !m.state_same(vp), "forget");
}

void gpu_vp_env() {
    unsetenv("NGB_PGRAPH_GPU_VP");
    check(raw::gpu_vp_from_env(true) && !raw::gpu_vp_from_env(false), "unset keeps the value");
    setenv("NGB_PGRAPH_GPU_VP", "0", 1);
    check(!raw::gpu_vp_from_env(true), "0 turns it off");
    setenv("NGB_PGRAPH_GPU_VP", "1", 1);
    check(raw::gpu_vp_from_env(false), "1 turns it on");
    unsetenv("NGB_PGRAPH_GPU_VP");
}
}  // namespace

int main() {
    packing();
    sequential();
    memo();
    gpu_vp_env();
    if (failures) return 1;
    std::printf("raw_draw: OK\n");
    return 0;
}
