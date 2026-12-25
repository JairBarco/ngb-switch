// SPDX-License-Identifier: GPL-3.0-or-later
// DKSH header reading and the queue scratch size (src/switch/gfx_dk/dksh_info.hpp), on synthetic headers.
#include "../../src/switch/gfx_dk/dk_cmd_mem.hpp"
#include "../../src/switch/gfx_dk/dk_present_slots.hpp"
#include "../../src/switch/gfx_dk/dk_timestamp.hpp"
#include "../../src/switch/gfx_dk/dksh_info.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

// A DKSH as uam lays it out: 24-byte header, one program header at 24, control padded to 256, then the code.
std::vector<unsigned char> make(std::uint32_t type, std::uint32_t gprs, std::uint32_t scratch, std::uint32_t code = 256) {
    std::vector<unsigned char> f(256 + code, 0);
    const std::uint32_t h[6] = {ngb::sw::dksh::kMagic, 24, 256, code, 24, 1};
    const std::uint32_t p[6] = {type, 0x80, gprs, 0, 0, scratch};
    std::memcpy(f.data(), h, sizeof h);
    std::memcpy(f.data() + 24, p, sizeof p);
    return f;
}
void put(std::vector<unsigned char>* f, std::size_t at, std::uint32_t v) { std::memcpy(f->data() + at, &v, 4); }
}  // namespace

int main() {
    using namespace ngb::sw::dksh;
    {
        const auto f = make(1, 64, 905 * 1024);
        const Info i = parse(f.data(), f.size());
        check(i.ok && i.type == 1 && i.gprs == 64 && i.scratch == 905u * 1024 && i.control_bytes == 256 && i.code_bytes == 256,
              "fields of a well-formed fragment program");
    }
    {
        const auto f = make(0, 32, 0);
        const Info i = parse(f.data(), f.size());
        check(i.ok && i.type == 0 && i.scratch == 0, "vertex program without scratch");
    }
    check(!parse(nullptr, 0).ok, "null");
    {
        auto f = make(1, 32, 0);
        check(!parse(f.data(), 20).ok, "shorter than the header");
        check(!parse(f.data(), f.size() - 1).ok, "code runs past the file");
        auto g = f;
        put(&g, 0, 0x12345678);
        check(!parse(g.data(), g.size()).ok, "bad magic");
        g = f;
        put(&g, 4, 32);
        check(!parse(g.data(), g.size()).ok, "bad header size");
        g = f;
        put(&g, 20, 0);
        check(!parse(g.data(), g.size()).ok, "no program");
        g = f;
        put(&g, 16, 250);
        check(!parse(g.data(), g.size()).ok, "program header past the control section");
        g = f;
        put(&g, 24, 9);
        check(!parse(g.data(), g.size()).ok, "unknown program type");
        g = f;
        put(&g, 24 + 8, 0);
        check(!parse(g.data(), g.size()).ok, "zero GPRs");
    }
    check(queue_scratch(0) == kDefaultScratch, "nothing needed: deko3d's default");
    check(queue_scratch(kDefaultScratch) == kDefaultScratch, "exactly the default");
    check(queue_scratch(kDefaultScratch + 1) == kDefaultScratch + kScratchAlign, "rounded up to the alignment");
    check(queue_scratch(22 * 1024 + 512) == 22 * 1024 + 512, "an aligned need is kept");
    check(queue_scratch(905 * 1024 + 7) % kScratchAlign == 0 && queue_scratch(905 * 1024 + 7) >= 905 * 1024 + 7, "large need");
    check(queue_scratch(0xFFFFFFFFu) % kScratchAlign == 0, "no overflow at the top");
    {
        namespace ts = ngb::sw::dkts;
        const std::uint64_t r[2] = {7, 384000000};
        check(ts::stamp(r) == 384000000, "timestamp word of a report");
        check(ts::elapsed_ms(0, 384000) > 0.62 && ts::elapsed_ms(0, 384000) < 0.63, "ticks to ms (625/384 ns)");
        check(ts::elapsed_ms(5, 5) == 0.0 && ts::elapsed_ms(9, 3) == 0.0, "not written: 0");
    }
    {
        // Command memory as DkNvRenderer uses it, on a fake command buffer that records like deko3d: slice 0 per list,
        // the add-mem callback asks for the next slice, the renderer flushes past the high-water mark before a draw.
        ngb::sw::CmdMemSlices m(16u << 20, 256u << 10, 48);
        std::uint32_t off = 0;
        check(m.used_slices() == 1 && !m.should_flush(), "a new list uses slice 0");
        const std::uint32_t per_draw = 760;   // bytes one draw records (the shim's ~5.1 MB / ~6.9k draws)
        std::uint64_t space = m.slice_bytes(), used = 0, flushes = 0;
        bool failed = false;
        for (int d = 0; d < 20000 && !failed; ++d) {
            if (m.should_flush()) {   // the renderer submits, clears, adds slice 0 again
                m.reset();
                space = m.slice_bytes();
                used = 0;
                ++flushes;
            }
            if (used + per_draw > space) {   // deko3d's callback
                if (!m.next(per_draw, &off)) failed = true;
                else if (off != (m.used_slices() - 1) * m.slice_bytes()) failed = true;
                used = 0;
            }
            used += per_draw;
        }
        check(!failed, "20k draws never run out of command memory");
        check(flushes > 0 && m.forced_flushes() == flushes, "lists past the high-water mark were flushed");
        check(m.peak_bytes() == 48ull * (256u << 10), "peak per list is the high-water mark");
        ngb::sw::CmdMemSlices small(1u << 20, 256u << 10, 99);
        check(small.next(100, &off) && off == (256u << 10) && small.next(100, &off) && small.next(100, &off) && !small.next(100, &off),
              "no slice past the block");
        check(!small.next((256u << 10) + 1, &off), "a request larger than a slice");
    }
    {
        // Present slots: a presenter three frames behind never has a held image overwritten; frames are dropped instead.
        ngb::sw::PresentSlots ps;
        std::uint64_t seq = 0, got = 0;
        int held[3];
        for (int k = 0; k < 3; ++k) {
            const int i = ps.acquire();
            check(i >= 0, "a free slot");
            ps.publish(i, ++seq);
            held[k] = ps.take(got, &got);
            check(held[k] == i && got == seq, "the presenter takes the newest");
        }
        check(ps.acquire() == -1, "all held: the snapshot is dropped");
        ps.release(held[0]);
        const int i = ps.acquire();
        check(i == held[0], "only the released slot is written");
        ps.publish(i, ++seq);
        const int j = ps.acquire();
        check(j == i, "a published frame nobody took is replaced by a newer one");
        ps.publish(j, ++seq);
        std::uint64_t s2 = 0;
        check(ps.take(got, &s2) == j && s2 == seq, "the newest frame is taken");
        check(ps.take(s2, &s2) == -1, "nothing newer");
        ps.release(j);
        const int k = ps.acquire();
        ps.publish(k, ++seq);
        check(!ps.hold(k, seq - 1), "a stale handle is not held");
        check(ps.hold(k, seq) && ps.acquire() != k, "a held slot is not written");
        ps.reset();
        check(ps.acquire() >= 0, "reset frees every slot");
    }
    if (failures) return 1;
    std::printf("dksh_info: OK\n");
    return 0;
}
