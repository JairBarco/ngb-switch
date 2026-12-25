// SPDX-License-Identifier: GPL-3.0-or-later
// Movie-frame slot policy shared by the GPU backends (src/pgraph/movie_ring.hpp).
#include "../../src/pgraph/movie_ring.hpp"

#include <cstdio>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
}  // namespace

int main() {
    namespace mv = ngb::pgraph::movie;
    check(mv::ring_size(1) == 2 && mv::ring_size(3) == 4 && mv::ring_size(9) == mv::kSlots && mv::ring_size(0) == 2, "ring size");
    ngb::gfx::NvTexture t;
    t.w = 4;
    t.h = 2;
    t.rgba.assign(32, 0);
    check(mv::accepts(t), "one BGRA level");
    t.mips.push_back({});
    check(!mv::accepts(t), "mips are not movie frames");
    t.mips.clear();
    t.rgba.resize(31);
    check(!mv::accepts(t), "short frame");
    check(!mv::idle(10, 40) && mv::idle(10, 41), "idle after 30 frames");

    mv::Slot s[mv::kSlots] = {};
    mv::Pick p = mv::pick(s, 2, 7, 4, 2, 0);
    check(p.index == 0 && !p.hit && !p.retire, "empty ring: first slot");
    s[0] = mv::Slot{true, 7, 5, 4, 2};
    p = mv::pick(s, 2, 7, 4, 2, 4);
    check(p.index == 0 && p.hit, "same frame: hit, busy or not");
    p = mv::pick(s, 2, 8, 4, 2, 4);
    check(p.index == 1 && !p.retire, "busy slot: the empty one");
    s[1] = mv::Slot{true, 8, 6, 4, 2};
    p = mv::pick(s, 2, 9, 4, 2, 6);
    check(p.index == 0 && !p.retire, "both idle: the oldest");
    p = mv::pick(s, 2, 9, 4, 2, 5);
    check(p.index == 0 && !p.retire, "the idle one");
    p = mv::pick(s, 2, 9, 4, 2, 4);
    check(p.index == 0 && p.retire, "all busy: the oldest, retired");
    p = mv::pick(s, 2, 9, 8, 2, 9);
    check(p.index == 0 && p.retire, "no slot of the size: the oldest, retired");
    check(mv::fsr_wanted(true, 640, 480, 320, 240, 1280, 960), "upscale to a larger target");
    check(!mv::fsr_wanted(false, 640, 480, 320, 240, 1280, 960), "off");
    check(!mv::fsr_wanted(true, 640, 480, 320, 240, 640, 480), "same size");
    check(!mv::fsr_wanted(true, 640, 480, 320, 240, 1280, 400), "smaller in one direction");
    check(!mv::fsr_wanted(true, 200, 480, 320, 240, 1280, 960), "too small to be a movie");
    const mv::FsrParams fp = mv::fsr_params(640, 480, 1280, 960);
    check(fp.size[0] == 640 && fp.size[3] == 960 && fp.sharp == mv::kMovieFsrSharpness && sizeof fp == 32, "parameter block");
    if (failures) return 1;
    std::printf("movie_ring: OK\n");
    return 0;
}
