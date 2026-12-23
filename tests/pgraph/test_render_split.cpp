// SPDX-License-Identifier: GPL-3.0-or-later
// RenderSplit (src/pgraph/render_split.hpp, rc8): the renderer calls Kelvin makes reach the target renderer in the same
// order with the same contents when they go through the queue and the record thread, guest bytes are copied at the
// call (a later write by the guest never reaches a queued draw), the vertex ring a VkNvRenderer would fill is
// byte-identical, flips bound the lookahead to one frame, read() and stop() drain. Built and run under ThreadSanitizer
// too (make -C src/pgraph tsan). Synthetic streams only; no GPU, no game data.
#include "../gfx/nv_streams.hpp"
#include "../gfx/test_util.hpp"

#include "../../src/gfx/hash.hpp"
#include "../../src/gfx/vtx_index.hpp"
#include "../../src/pgraph/render_split.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace ngb::gfx;
using ngb::pgraph::RenderSplit;

namespace {

std::uint64_t mix(std::uint64_t h, std::uint64_t v) { return (h ^ v) * 0x100000001B3ull + (h >> 29); }
std::uint64_t mixb(std::uint64_t h, const void* p, std::size_t n) { return mix(h, hash64_fast(p, n)) ^ n; }

// Kelvin's combiner and constant generations come from process-wide counters (unique across decoders): a trace keeps
// their order of first use instead of the values.
struct Gens {
    std::vector<std::uint64_t> seen;
    std::uint64_t operator()(std::uint64_t g) {
        if (!g) return 0;
        for (std::size_t i = 0; i < seen.size(); ++i)
            if (seen[i] == g) return i + 1;
        seen.push_back(g);
        return seen.size();
    }
};
std::uint64_t digest_state(const NvSurface& s, const NvDrawState& st, Gens* gens) {
    std::uint64_t h = mix(0, s.color_offset);
    h = mix(h, std::uint64_t(s.w) << 32 | std::uint32_t(s.h));
    h = mix(h, s.color_format | s.zeta_format << 8);
    h = mix(h, s.zeta_offset);
    h = mix(h, st.blend.enable | st.blend.sfactor << 1 | std::uint64_t(st.blend.dfactor) << 20 | std::uint64_t(st.blend.equation) << 40);
    h = mix(h, st.blend.color);
    h = mixb(h, &st.zs, sizeof st.zs);
    h = mix(h, st.raster.cull | st.raster.cull_front << 1 | st.raster.cull_back << 2 | st.raster.front_ccw << 3);
    h = mix(h, st.alpha.enable | st.alpha.func << 1 | std::uint32_t(st.alpha.ref) << 8);
    h = mix(h, st.color_mask);
    h = mix(h, std::uint64_t(std::uint32_t(st.scissor.x0)) << 32 | std::uint32_t(st.scissor.y0));
    h = mix(h, std::uint64_t(std::uint32_t(st.scissor.x1)) << 32 | std::uint32_t(st.scissor.y1));
    const std::string c = to_text(st.combiner);
    h = mixb(h, c.data(), c.size());
    h = mix(h, (*gens)(st.combiner_gen));
    h = mixb(h, &st.fog_color, sizeof st.fog_color);
    for (const NvTexStage& t : st.stages) {
        h = mix(h, static_cast<std::uint64_t>(t.mode) | t.unnormalized << 8 | t.mag_linear << 9 | t.min_linear << 10 |
                       std::uint64_t(t.mip) << 12 | std::uint64_t(t.wrap_u) << 16 | std::uint64_t(t.wrap_v) << 20);
        h = mix(h, t.tex ? t.tex->hash : 0);
        h = mix(h, t.tex ? std::uint64_t(t.tex->w) << 32 | std::uint32_t(t.tex->h) : 0);
        h = mix(h, std::uint64_t(t.rt.color_offset) << 32 | std::uint32_t(t.rt.tex_w));
        h = mixb(h, &t.lod_bias, sizeof t.lod_bias);
    }
    return h;
}

// What VkNvRenderer::draw_internal writes into its vertex ring for a raw-attribute draw (the packing of ff_ranges, the
// address-modulo-4 placement, the per-attribute layout words): a renderer that sees copies must produce the same.
struct Ring {
    std::vector<std::uint8_t> bytes;
    std::size_t used = 0;
    std::vector<std::uint32_t> layouts;
    void put(const std::array<NvFfAttr, 16>& attr) {
        int order[16], n = 0;
        for (int i = 0; i < 16; ++i)
            if (attr[static_cast<std::size_t>(i)].count && attr[static_cast<std::size_t>(i)].data) order[n++] = i;
        const auto ptr = [&](int i) { return reinterpret_cast<std::uintptr_t>(attr[static_cast<std::size_t>(i)].data); };
        std::sort(order, order + n, [&](int a, int b) { return ptr(a) < ptr(b); });
        std::uintptr_t lo[16], hi[16];
        int of[16] = {}, nr = 0;
        for (int k = 0; k < n; ++k) {
            const std::uintptr_t l = ptr(order[k]), e = l + attr[static_cast<std::size_t>(order[k])].bytes;
            if (nr && l <= hi[nr - 1] + 256) hi[nr - 1] = std::max(hi[nr - 1], e);
            else { lo[nr] = l; hi[nr] = e; ++nr; }
            of[order[k]] = nr - 1;
        }
        std::size_t base[16];
        for (int i = 0; i < nr; ++i) {
            const std::size_t at = (used + 3) / 4 * 4 + (lo[i] & 3);
            if (bytes.size() < at + (hi[i] - lo[i])) bytes.resize(at + (hi[i] - lo[i]));
            std::memcpy(bytes.data() + at, reinterpret_cast<const void*>(lo[i]), hi[i] - lo[i]);
            base[i] = at;
            used = at + (hi[i] - lo[i]);
        }
        used += 8;
        for (int i = 0; i < 16; ++i) {
            const NvFfAttr& a = attr[static_cast<std::size_t>(i)];
            if (!a.count || !a.data) continue;
            layouts.push_back(static_cast<std::uint32_t>(base[of[i]] + (ptr(i) - lo[of[i]])));
            layouts.push_back((a.stride & 0xFFFFu) | std::uint32_t(a.type) << 16 | std::uint32_t(a.count) << 24);
        }
    }
};

// Records every call as a digest, draws the CPU-transformed ones on the CPU reference, and fills a Ring for the raw
// ones. Claims the GPU fixed-function and vertex-program paths so Kelvin hands it guest attribute pointers.
struct Trace final : NvRenderer {
    explicit Trace(bool gpu) : gpu_(gpu) {}
    bool gpu_;
    NvCpuRenderer cpu;
    std::vector<std::uint64_t> calls;
    Ring ring;
    std::thread::id thread;
    std::atomic<int> slow_ms{0};
    bool fatal_after_first_draw = false;
    std::atomic<bool> fatal_{false};
    Gens gens;
    void on_call(std::uint64_t d) {
        thread = std::this_thread::get_id();
        calls.push_back(d);
        if (const int ms = slow_ms.load()) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
    bool gpu_ff() const override { return gpu_; }
    bool gpu_vp() const override { return gpu_; }
    bool fatal() const override { return fatal_.load(); }
    void clear(const NvSurface& s, const IRect& r, const Vec4& c, unsigned m) override {
        on_call(mixb(mix(1, digest_state(s, NvDrawState(), &gens)), &r, sizeof r) ^ mixb(m, &c, sizeof c));
        cpu.clear(s, r, c, m);
    }
    void clear_zs(const NvSurface& s, const IRect& r, bool d, float z, bool st, std::uint8_t v) override {
        on_call(mixb(mix(2, d | st << 1 | v << 2), &z, sizeof z) ^ mixb(digest_state(s, NvDrawState(), &gens), &r, sizeof r));
        cpu.clear_zs(s, r, d, z, st, v);
    }
    void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& t) override {
        on_call(mixb(mix(3, digest_state(s, st, &gens)), t.data(), t.size() * sizeof(NvVertex)));
        cpu.draw(s, st, t);
        if (fatal_after_first_draw) fatal_.store(true);
    }
    void draw_indexed(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& v,
                      const std::vector<std::uint32_t>& idx) override {
        on_call(mixb(mixb(mix(4, digest_state(s, st, &gens)), v.data(), v.size() * sizeof(NvVertex)), idx.data(), idx.size() * 4));
        NvRenderer::draw_indexed(s, st, v, idx);   // expands into draw() on the CPU reference
    }
    void draw_ff(const NvSurface& s, const NvDrawState& st, const NvFfDraw& d) override {
        ring.put(d.attr);
        std::uint64_t h = mixb(mix(5, digest_state(s, st, &gens)), d.state.data(), d.state.size() * 4);
        h = mix(h, d.vertices ^ std::uint64_t(d.variant.key()) << 32);
        if (d.idx) h = mixb(h, d.idx->data(), d.idx->size() * 4);
        on_call(h);
    }
    void draw_vp(const NvSurface& s, const NvDrawState& st, const NvVpDraw& d) override {
        ring.put(d.attr);
        std::uint64_t h = mixb(mix(6, digest_state(s, st, &gens)), d.state.data(), d.state.size() * 4);
        h = mix(mix(h, d.vertices), d.program_hash ^ gens(d.const_gen) << 1);
        if (d.program) h = mixb(h, d.program, kNvVpProgramWords * 4);
        if (d.idx) h = mixb(h, d.idx->data(), d.idx->size() * 4);
        on_call(h);
    }
    void set_quality(const NvQuality& q) override { on_call(mix(7, static_cast<std::uint64_t>(q.scale * 1000) ^ std::uint64_t(q.msaa) << 32)); }
    bool read(const NvSurface& s, Image* out) override { return cpu.read(s, out); }
};

// Kelvin on `r`, flips through `present`; the last presented image.
struct Run {
    std::vector<std::uint64_t> calls;
    std::vector<std::uint8_t> ring;
    std::vector<std::uint32_t> layouts;
    Image img;
    bool got = false;
};
Run run_direct(ngbt_nv::Stream s, bool gpu) {
    Trace t(gpu);
    Run out;
    Kelvin k(t, &s.ram);
    k.set_shadow_policy(s.shadows_lit ? Kelvin::ShadowPolicy::Lit : Kelvin::ShadowPolicy::Legacy);
    k.set_present([&](const NvSurface& surf) {
        t.on_call(mix(8, digest_state(surf, NvDrawState(), &t.gens)));
        out.got = t.read(surf, &out.img);
    });
    for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
    out.calls = t.calls;
    out.ring = t.ring.bytes;
    out.layouts = t.ring.layouts;
    return out;
}
Run run_split(ngbt_nv::Stream s, bool gpu, int slow_ms) {
    Trace t(gpu);
    t.slow_ms = slow_ms;
    Run out;
    {
        RenderSplit split(t);
        split.start();
        Kelvin k(split, &s.ram);
        k.set_shadow_policy(s.shadows_lit ? Kelvin::ShadowPolicy::Lit : Kelvin::ShadowPolicy::Legacy);
        k.set_present([&](const NvSurface& surf) {
            split.flip([&t, &out, surf] {
                t.on_call(mix(8, digest_state(surf, NvDrawState(), &t.gens)));
                out.got = t.read(surf, &out.img);   // on the record thread, on the target
            });
        });
        for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
        split.stop();
        CHECK(!split.running());
        const RenderSplit::Counters c = split.counters();
        CHECK(c.cmds >= c.flips && c.flips == k.stats().flips);
    }
    out.calls = t.calls;
    out.ring = t.ring.bytes;
    out.layouts = t.ring.layouts;
    return out;
}

void same(const Run& a, const Run& b, const std::string& name) {
    if (a.calls != b.calls) {
        std::size_t i = 0;
        while (i < a.calls.size() && i < b.calls.size() && a.calls[i] == b.calls[i]) ++i;
        std::fprintf(stderr, "%s: %zu vs %zu calls, first difference at %zu\n", name.c_str(), a.calls.size(), b.calls.size(), i);
    }
    CHECK_MSG(a.calls == b.calls, name + ": renderer calls differ");
    CHECK_MSG(a.ring == b.ring, name + ": vertex ring bytes differ");
    CHECK_MSG(a.layouts == b.layouts, name + ": attribute layouts differ");
    CHECK_MSG(a.got == b.got && a.img.w == b.img.w && a.img.h == b.img.h && a.img.rgba == b.img.rgba, name + ": images differ");
}

}  // namespace

TEST(every_scene_is_identical_through_the_split_cpu_paths) {
    for (const ngbt_nv::Stream& s : ngbt_nv::all_scenes()) same(run_direct(s, false), run_split(s, false, 0), s.name);
}

TEST(every_scene_is_identical_through_the_split_gpu_paths) {
    // Raw attributes, FF and VP state blocks and programs; a slow record thread keeps commands queued.
    for (const ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
        const Run d = run_direct(s, true);
        same(d, run_split(s, true, 0), s.name);
        same(d, run_split(s, true, 1), s.name + " (slow record)");
    }
}

TEST(guest_writes_after_the_call_never_reach_a_queued_draw) {
    Trace t(true);
    t.slow_ms = 20;   // the first call holds the record thread: the draw below waits in the queue
    RenderSplit split(t);
    split.start();
    NvSurface s;
    s.w = 8;
    s.h = 8;
    split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
    std::vector<std::uint8_t> guest(4096);
    for (std::size_t i = 0; i < guest.size(); ++i) guest[i] = static_cast<std::uint8_t>(i * 7);
    std::vector<std::uint32_t> idx = {0, 1, 2};
    NvFfDraw d;
    d.attr[0] = NvFfAttr{guest.data() + 1, 48, 16, 2, 3};     // unaligned start: the low address bits are kept
    d.attr[3] = NvFfAttr{guest.data() + 13, 40, 16, 4, 4};    // overlaps attribute 0: one packed block
    d.attr[9] = NvFfAttr{guest.data() + 2000, 64, 16, 2, 4};  // far away: its own block
    d.vertices = 3;
    d.idx = &idx;
    Ring want;
    want.put(d.attr);   // what the renderer would have read at the call
    split.draw_ff(s, NvDrawState(), d);
    std::fill(guest.begin(), guest.end(), 0xEE);   // the guest overwrites the buffer, the index list is reused
    idx.assign({7, 7, 7});
    split.drain();
    CHECK(t.ring.bytes == want.bytes);
    CHECK(t.ring.layouts == want.layouts);
    CHECK(t.thread != std::this_thread::get_id());
    split.stop();
}

// The FF and VP state blocks travel as 16-word chunk deltas against what the record thread last applied: every edge
// (a change in the partial last chunk, a draw the renderer skips, an equal constant generation with a new header, a
// stop and restart with direct draws in between) still hands the renderer the exact block of the call.
namespace {
struct StateRec final : NvRenderer {
    std::vector<std::vector<std::uint32_t>> ff, vp;
    bool gpu_ff() const override { return true; }
    bool gpu_vp() const override { return true; }
    void clear(const NvSurface&, const IRect&, const Vec4&, unsigned) override {}
    void clear_zs(const NvSurface&, const IRect&, bool, float, bool, std::uint8_t) override {}
    void draw(const NvSurface&, const NvDrawState&, const std::vector<NvVertex>&) override {}
    void draw_ff(const NvSurface&, const NvDrawState&, const NvFfDraw& d) override {
        ff.emplace_back(d.state.begin(), d.state.end());
    }
    void draw_vp(const NvSurface&, const NvDrawState&, const NvVpDraw& d) override {
        vp.emplace_back(d.state.begin(), d.state.end());
        vp.back().push_back(static_cast<std::uint32_t>(d.const_gen));
    }
    bool read(const NvSurface&, Image*) override { return false; }
};
}  // namespace

TEST(state_block_deltas_hand_the_renderer_the_exact_block) {
    StateRec rec;
    RenderSplit split(rec);
    split.start();
    NvSurface s;
    s.w = s.h = 8;
    std::vector<std::uint32_t> idx = {0, 1, 2}, prog(kNvVpProgramWords, 5);
    NvFfDraw f;
    f.idx = &idx;
    NvVpDraw v;
    v.idx = &idx;
    v.program = prog.data();
    v.program_hash = 9;
    std::vector<std::vector<std::uint32_t>> want_ff, want_vp;
    const auto ff = [&](bool skip) {
        if (skip) {
            NvFfDraw n = f;
            n.idx = nullptr;   // drawn as nothing: the record thread's block must not move
            n.state[3] ^= 0xFFu;
            split.draw_ff(s, NvDrawState(), n);
            return;
        }
        split.draw_ff(s, NvDrawState(), f);
        want_ff.emplace_back(f.state.begin(), f.state.end());
    };
    const auto vp = [&] {
        split.draw_vp(s, NvDrawState(), v);
        want_vp.emplace_back(v.state.begin(), v.state.end());
        want_vp.back().push_back(static_cast<std::uint32_t>(v.const_gen));
    };
    ff(false);                                       // all zero: nothing to send
    f.state[kNvFfStateWords - 1] = 7;                // the last, partial chunk
    ff(false);
    ff(true);
    f.state[0] = 1;
    f.state[100] = 2;
    ff(false);
    v.const_gen = 11;
    v.state[kNvVpHeaderWords + 5] = 3;               // a constant, with a new generation
    vp();
    v.state[2] = 4;                                  // header only, same generation
    vp();
    v.state[kNvVpHeaderWords + 1] = 6;               // the chunk that straddles the header's end, same generation
    v.state[kNvVpHeaderWords - 1] = 8;
    vp();
    v.const_gen = 0;                                 // unknown generation: every chunk compared
    v.state[kNvVpStateWords - 1] = 9;
    vp();
    split.stop();                                    // direct draws while stopped
    f.state[50] = 10;
    ff(false);
    split.start();
    f.state[51] = 11;
    ff(false);
    v.const_gen = 12;
    v.state[kNvVpStateWords - 2] = 13;
    vp();
    split.stop();
    CHECK(rec.ff == want_ff);
    CHECK(rec.vp == want_vp);
    CHECK(split.counters().state_bytes < 4 * (kNvFfStateWords + kNvVpStateWords));   // deltas, not whole blocks
}

// Automatic fallback: a window with a slow game and a saturated record thread stops the split; every later call goes
// straight to the target on the caller's thread, and the reason is kept.
namespace {
struct SlowRec final : NvRenderer {
    std::atomic<int> calls{0};
    std::thread::id last;
    void clear(const NvSurface&, const IRect&, const Vec4&, unsigned) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(12));
        last = std::this_thread::get_id();
        calls.fetch_add(1);
    }
    void clear_zs(const NvSurface&, const IRect&, bool, float, bool, std::uint8_t) override {}
    void draw(const NvSurface&, const NvDrawState&, const std::vector<NvVertex>&) override {}
    bool read(const NvSurface&, Image*) override { return false; }
};
}  // namespace

TEST(a_window_made_worse_falls_back_to_inline) {
    SlowRec rec;
    RenderSplit::Options o;
    o.watch_ms = 150;
    o.bad_windows = 1;
    o.min_fps = 1000;   // any rate is "slow" here; the record thread is busy all the time
    o.busy_pct = 80;
    RenderSplit split(rec, o);
    split.start();
    NvSurface s;
    s.w = s.h = 8;
    for (int i = 0; i < 40 && split.running(); ++i) {
        split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        split.flip(nullptr);
    }
    CHECK(!split.running());
    const RenderSplit::Counters c = split.counters();
    CHECK_EQ(c.fallbacks, 1u);
    CHECK(c.fallback == RenderSplit::Fallback::kRecordBusy);
    CHECK(std::string(RenderSplit::fallback_name(c.fallback)) == "record_busy");
    CHECK(c.last_fallback == RenderSplit::Fallback::kRecordBusy);
    CHECK_EQ(c.restarts, 0u);
    CHECK_EQ(c.bad_windows, 1u);
    CHECK(!split.poll());   // the inline time (30 s by default) is not over
    CHECK(c.ahead_max >= 1u && c.ahead_max <= 2u);
    const int n = rec.calls.load();
    split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);   // inline now
    CHECK_EQ(rec.calls.load(), n + 1);
    CHECK(rec.last == std::this_thread::get_id());
}

// rc11 console (build 64204385): a GPU-bound scene. The record thread is "busy" all the time, but in the presents
// (the frame's fence wait), and the game is slow: not the split's doing, no fallback.
TEST(a_slow_present_is_not_a_fallback) {
    SlowRec rec;
    RenderSplit::Options o;
    o.watch_ms = 100;
    o.min_fps = 1000;
    o.busy_pct = 80;
    o.bad_windows = 1;
    RenderSplit split(rec, o);
    split.start();
    for (int i = 0; i < 30; ++i) split.flip([] { std::this_thread::sleep_for(std::chrono::milliseconds(20)); });
    CHECK(split.running());
    const RenderSplit::Counters c = split.counters();
    CHECK_EQ(c.fallbacks, 0u);
    CHECK_EQ(c.bad_windows, 0u);
    CHECK(c.record_busy_us >= 400000u);   // busy by the old measure
    split.stop();
}

// One bad window is a transient (a compile, a load): the split needs bad_windows in a row to stop.
TEST(one_bad_window_is_not_a_fallback) {
    SlowRec rec;
    RenderSplit::Options o;
    o.watch_ms = 150;
    o.min_fps = 1000;
    o.busy_pct = 80;
    o.bad_windows = 1000;
    RenderSplit split(rec, o);
    split.start();
    NvSurface s;
    s.w = s.h = 8;
    for (int i = 0; i < 30; ++i) {
        split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        split.flip(nullptr);
    }
    CHECK(split.running());
    CHECK_EQ(split.counters().fallbacks, 0u);
    CHECK(split.counters().bad_windows >= 1u);
    split.stop();
}

// The fallback is a probation: after retry_ms inline poll() starts the split again, the calls queue again in order,
// a second fallback holds twice as long, and the owner's stop() ends it for good.
TEST(a_fallback_recovers_after_its_inline_time) {
    SlowRec rec;
    RenderSplit::Options o;
    o.watch_ms = 100;
    o.min_fps = 1000;
    o.busy_pct = 80;
    o.bad_windows = 2;
    o.retry_ms = 200;
    o.retry_max_ms = 100000;
    RenderSplit split(rec, o);
    split.start();
    NvSurface s;
    s.w = s.h = 8;
    const auto frame = [&] {
        split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        split.flip(nullptr);
    };
    const auto fall = [&] {
        for (int i = 0; i < 60 && split.running(); ++i) frame();
        return !split.running();
    };
    CHECK(fall());
    RenderSplit::Counters c = split.counters();
    CHECK_EQ(c.fallbacks, 1u);
    CHECK(c.bad_windows >= 2u);
    CHECK(c.fallback == RenderSplit::Fallback::kRecordBusy);
    CHECK(!split.poll());                                    // too early
    int n = rec.calls.load();
    split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);          // inline meanwhile
    CHECK_EQ(rec.calls.load(), n + 1);
    CHECK(rec.last == std::this_thread::get_id());
    std::this_thread::sleep_for(std::chrono::milliseconds(230));
    CHECK(split.poll());                                     // the inline time is over: split again
    CHECK(split.running());
    c = split.counters();
    CHECK_EQ(c.restarts, 1u);
    CHECK(c.fallback == RenderSplit::Fallback::kNone);
    CHECK(c.last_fallback == RenderSplit::Fallback::kRecordBusy);
    CHECK(c.inline_us >= 200000u);
    n = rec.calls.load();
    split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
    split.read(s, nullptr);                                  // drains
    CHECK_EQ(rec.calls.load(), n + 1);
    CHECK(rec.last != std::this_thread::get_id());           // on the record thread again
    CHECK(fall());                                           // still slow: the second fallback holds 2 x retry_ms
    CHECK_EQ(split.counters().fallbacks, 2u);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(!split.poll());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(split.poll());
    CHECK_EQ(split.counters().restarts, 2u);
    CHECK(fall());
    split.stop();                                            // the owner's stop: no restart, the inline time closed
    const std::uint64_t in = split.counters().inline_us;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(!split.poll());
    CHECK(!split.running());
    CHECK_EQ(split.counters().inline_us, in);
    CHECK(split.counters().fallback == RenderSplit::Fallback::kNone);
}

// retry_ms 0: the fallback lasts for the session (the rc8 behaviour, NGB_SPLIT_RETRY_MS=0).
TEST(retry_zero_keeps_the_fallback) {
    SlowRec rec;
    RenderSplit::Options o;
    o.watch_ms = 100;
    o.min_fps = 1000;
    o.busy_pct = 80;
    o.bad_windows = 1;
    o.retry_ms = 0;
    RenderSplit split(rec, o);
    split.start();
    NvSurface s;
    s.w = s.h = 8;
    for (int i = 0; i < 40 && split.running(); ++i) {
        split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        split.flip(nullptr);
    }
    CHECK(!split.running());
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(!split.poll());
    CHECK(!split.running());
}

// The environment's knobs: NGB_SPLIT_WATCH=<watch_ms>:<min_fps>:<busy_pct> (harness), NGB_SPLIT_RETRY_MS.
TEST(the_environment_sets_the_watch_and_the_retry) {
    setenv("NGB_SPLIT_WATCH", "100:1000:80", 1);
    setenv("NGB_SPLIT_RETRY_MS", "0", 1);
    SlowRec rec;
    RenderSplit split(rec);
    unsetenv("NGB_SPLIT_WATCH");
    unsetenv("NGB_SPLIT_RETRY_MS");
    split.start();
    NvSurface s;
    s.w = s.h = 8;
    for (int i = 0; i < 60 && split.running(); ++i) {
        split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        split.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        split.flip(nullptr);
    }
    CHECK(!split.running());   // two 100 ms windows instead of two of 10 s
    CHECK_EQ(split.counters().bad_windows, 2u);
    CHECK(!split.poll());      // retry 0: for the session
    setenv("NGB_SPLIT_WATCH", "100", 1);   // malformed: ignored
    RenderSplit other(rec);
    unsetenv("NGB_SPLIT_WATCH");
    other.start();
    for (int i = 0; i < 20; ++i) {
        other.clear(s, IRect{0, 0, 8, 8}, Vec4{}, 0xF);
        other.flip(nullptr);
    }
    CHECK(other.running());
    other.stop();
}

TEST(a_healthy_window_keeps_the_split) {
    SlowRec rec;
    RenderSplit::Options o;
    o.watch_ms = 50;   // fast enough and an idle record thread: no fallback
    o.min_fps = 1;
    RenderSplit split(rec, o);
    split.start();
    for (int i = 0; i < 20; ++i) {
        split.flip(nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(split.running());
    CHECK_EQ(split.counters().fallbacks, 0u);
    split.stop();
}

TEST(flip_keeps_the_parse_at_most_one_frame_ahead) {
    Trace t(false);
    RenderSplit split(t);
    split.start();
    std::atomic<int> done{0};
    std::atomic<int> max_ahead{0};
    int posted = 0;
    for (int f = 0; f < 12; ++f) {
        NvSurface s;
        s.w = s.h = 4;
        split.clear(s, IRect{0, 0, 4, 4}, Vec4{}, 0xF);
        split.flip([&done] {
            std::this_thread::sleep_for(std::chrono::milliseconds(3));   // a slow record (fence) per frame
            done.fetch_add(1);
        });
        ++posted;
        // After flip() returns at most one flip is still unrecorded.
        const int ahead = posted - done.load();
        if (ahead > max_ahead.load()) max_ahead.store(ahead);
    }
    split.drain();
    CHECK_EQ(done.load(), 12);
    CHECK(max_ahead.load() <= 1);
    const RenderSplit::Counters c = split.counters();
    CHECK_EQ(c.flips, 12u);
    CHECK(c.parse_flip_waits > 0);
    CHECK(c.lag_us_max >= 3000);
    split.stop();
}

TEST(read_drains_and_post_runs_in_order) {
    Trace t(false);
    t.slow_ms = 1;
    RenderSplit split(t);
    split.start();
    std::vector<int> order;
    std::mutex mu;
    NvSurface s;
    s.color_offset = 0x40;
    s.w = s.h = 4;
    for (int i = 0; i < 20; ++i) {
        split.clear(s, IRect{0, 0, 4, 4}, Vec4{double(i) / 20, 0, 0, 1}, 0xF);
        split.post([&order, &mu, i] {
            std::lock_guard<std::mutex> g(mu);
            order.push_back(i);
        });
    }
    Image img;
    CHECK(split.read(s, &img));   // every clear first
    CHECK(img.w == 4 && !img.rgba.empty() && img.rgba[0] == static_cast<std::uint8_t>(19.0 / 20 * 255 + 0.5));
    {
        std::lock_guard<std::mutex> g(mu);
        CHECK_EQ(order.size(), 20u);
        bool ordered = true;
        for (int i = 0; i < static_cast<int>(order.size()); ++i) ordered = ordered && order[static_cast<std::size_t>(i)] == i;
        CHECK(ordered);
    }
    CHECK_EQ(t.calls.size(), 20u);
    split.stop();
}

TEST(small_queue_applies_backpressure_and_keeps_order) {
    Trace t(true);
    t.slow_ms = 1;   // slower than the producer: the queue fills
    RenderSplit::Options o;
    o.slots = 16;
    o.max_bytes = 1u << 20;
    o.arena_bytes = 64u << 10;   // wraps every few draws; 250 KB draws take their own buffer
    RenderSplit split(t, o);
    split.start();
    std::vector<std::uint8_t> guest(300000, 1);
    std::vector<std::uint32_t> idx = {0, 1, 2};
    NvSurface s;
    s.w = s.h = 4;
    Ring want;
    for (int i = 0; i < 200; ++i) {
        guest[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(i);
        NvFfDraw d;
        const std::uint32_t len = i % 3 == 0 ? 250000 : i % 3 == 1 ? 64 : 20000;
        d.attr[0] = NvFfAttr{guest.data() + i, len, 16, 2, 3};
        d.attr[1] = NvFfAttr{guest.data() + 280000 + i % 7, 100, 16, 2, 2};   // a second block, far away
        d.vertices = 3;
        d.idx = &idx;
        want.put(d.attr);
        split.draw_ff(s, NvDrawState(), d);
    }
    split.stop();
    CHECK_EQ(t.calls.size(), 200u);
    CHECK(t.ring.bytes == want.bytes);
    const RenderSplit::Counters c = split.counters();
    CHECK(c.depth_max <= 16);
    CHECK(c.parse_full_waits > 0);
}

TEST(fatal_is_mirrored_and_stop_makes_it_a_pass_through) {
    Trace t(false);
    t.fatal_after_first_draw = true;
    RenderSplit split(t);
    CHECK(!split.fatal());
    split.start();
    NvSurface s;
    s.w = s.h = 4;
    NvDrawState st;
    split.draw(s, st, std::vector<NvVertex>(3));
    split.drain();
    CHECK(split.fatal());   // refreshed by the record thread after the command
    split.stop();
    CHECK(split.fatal());
    const std::size_t n = t.calls.size();
    split.clear(s, IRect{0, 0, 4, 4}, Vec4{}, 0xF);   // stopped: straight to the target on this thread
    CHECK_EQ(t.calls.size(), n + 1);
    CHECK(t.thread == std::this_thread::get_id());
    bool ran = false;
    split.flip([&ran] { ran = true; });
    CHECK(ran);
}

TEST(env_switch_is_on_unless_exactly_zero) {
    unsetenv("NGB_RENDER_SPLIT");
    CHECK(ngb::pgraph::render_split_from_env());
    setenv("NGB_RENDER_SPLIT", "1", 1);
    CHECK(ngb::pgraph::render_split_from_env());
    setenv("NGB_RENDER_SPLIT", "00", 1);
    CHECK(ngb::pgraph::render_split_from_env());
    setenv("NGB_RENDER_SPLIT", "0", 1);
    CHECK(!ngb::pgraph::render_split_from_env());
    unsetenv("NGB_RENDER_SPLIT");
}

// Upload ring (rc9): a target that offers one gets the attribute bytes and the triangle list written once into it by the
// parse thread, and must see exactly what a direct draw would hand it (same calls, the same vertex-ring bytes and
// layouts, the same lists); ring bytes are never rewritten while the simulated GPU may still read them.
namespace {
struct RingTarget final : NvRenderer {
    explicit RingTarget(std::size_t ring_size, unsigned draws_per_submit, unsigned lag, bool gpu_stuck = false)
        : t(true), mem(ring_size + 64), per_submit(draws_per_submit), lag_(lag), stuck(gpu_stuck) {}
    Trace t;
    std::vector<std::uint8_t> mem;
    unsigned per_submit, lag_;
    bool stuck;
    std::uint64_t draws = 0, submit = 0, completed = 0, ring_draws = 0, ring_lists = 0, violations = 0;
    struct Live {
        const std::uint8_t* p;
        std::size_t n;
        std::uint64_t serial, hash;
    };
    std::vector<Live> live;
    std::uint8_t* base() { return mem.data() + (64 - reinterpret_cast<std::uintptr_t>(mem.data()) % 64) % 64; }
    NvUploadRing upload_ring(std::size_t) override { return NvUploadRing{base(), mem.size() - 64}; }
    std::uint64_t gpu_next() const override { return submit + 1; }
    std::uint64_t gpu_done() const override { return completed; }
    bool index_gen() const override { return true; }
    bool gpu_ff() const override { return true; }
    bool gpu_vp() const override { return true; }
    bool fatal() const override { return false; }
    // Every live region still holds the bytes it had at its draw; then the simulated GPU moves on.
    void gpu_step() {
        for (const Live& l : live)
            if (hash64_fast(l.p, l.n) != l.hash) ++violations;
        if (++draws % per_submit == 0) ++submit;
        if (!stuck) completed = submit > lag_ ? submit - lag_ : 0;
        live.erase(std::remove_if(live.begin(), live.end(), [&](const Live& l) { return l.serial <= completed; }), live.end());
    }
    void track(const void* p, std::size_t n) {
        const auto* b = static_cast<const std::uint8_t*>(p);
        CHECK(b >= base() && b + n <= base() + (mem.size() - 64));
        live.push_back(Live{b, n, submit + 1, hash64_fast(b, n)});
    }
    // The list the draw names, resolved as a renderer would read it: Kelvin's, the ring's, or a sequential one.
    template <class D>
    void resolve(const D& d, std::vector<std::uint32_t>* list) {
        if (d.idx) { *list = *d.idx; return; }
        if (d.ring.ring_idx) {
            CHECK(d.ring.in_ring);
            list->assign(d.ring.ring_idx, d.ring.ring_idx + d.gen.count);
            track(d.ring.ring_idx, d.gen.count * 4);
            ++ring_lists;
            return;
        }
        CHECK(d.gen.gidx == nullptr && d.gen.prim == vtx::kTriangles);   // only a sequential list travels as a description
        list->resize(d.gen.count);
        for (std::size_t i = 0; i < list->size(); ++i) (*list)[i] = static_cast<std::uint32_t>(i);
    }
    template <class D>
    void attrs(const D& d) {
        if (!d.ring.in_ring) return;
        ++ring_draws;
        for (const NvFfAttr& a : d.attr)
            if (a.count && a.data) track(a.data, a.bytes);
    }
    void clear(const NvSurface& s, const IRect& r, const Vec4& c, unsigned m) override { t.clear(s, r, c, m); }
    void clear_zs(const NvSurface& s, const IRect& r, bool d, float z, bool st, std::uint8_t v) override { t.clear_zs(s, r, d, z, st, v); }
    void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& v) override { t.draw(s, st, v); }
    void draw_indexed(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& v,
                      const std::vector<std::uint32_t>& idx) override { t.draw_indexed(s, st, v, idx); }
    void draw_ff(const NvSurface& s, const NvDrawState& st, const NvFfDraw& d) override {
        std::vector<std::uint32_t> list;
        resolve(d, &list);
        attrs(d);
        NvFfDraw c = d;
        c.idx = &list;
        t.draw_ff(s, st, c);
        gpu_step();
    }
    void draw_vp(const NvSurface& s, const NvDrawState& st, const NvVpDraw& d) override {
        std::vector<std::uint32_t> list;
        resolve(d, &list);
        attrs(d);
        NvVpDraw c = d;
        c.idx = &list;
        t.draw_vp(s, st, c);
        gpu_step();
    }
    void set_quality(const NvQuality& q) override { t.set_quality(q); }
    bool read(const NvSurface& s, Image* out) override { return t.read(s, out); }
};

Run run_ring(ngbt_nv::Stream s, RingTarget& rt, int slow_ms, RenderSplit::Counters* counters) {
    rt.t.slow_ms = slow_ms;
    Run out;
    {
        RenderSplit::Options o;
        o.ring_bytes = rt.mem.size() - 64;
        RenderSplit split(rt, o);
        split.start();
        CHECK(split.index_gen());
        Kelvin k(split, &s.ram);
        k.set_shadow_policy(s.shadows_lit ? Kelvin::ShadowPolicy::Lit : Kelvin::ShadowPolicy::Legacy);
        k.set_present([&](const NvSurface& surf) {
            split.flip([&rt, &out, surf] {
                rt.t.on_call(mix(8, digest_state(surf, NvDrawState(), &rt.t.gens)));
                out.got = rt.t.read(surf, &out.img);
            });
        });
        for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
        split.stop();
        *counters = split.counters();
    }
    out.calls = rt.t.calls;
    out.ring = rt.t.ring.bytes;
    out.layouts = rt.t.ring.layouts;
    return out;
}
}  // namespace

TEST(upload_ring_draws_are_identical_and_written_once) {
    std::uint64_t ring_draws = 0, ring_lists = 0;
    for (const ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
        const Run d = run_direct(s, true);
        for (int slow : {0, 1}) {
            RingTarget rt(16u << 20, 3, 2);
            RenderSplit::Counters c;
            same(d, run_ring(s, rt, slow, &c), s.name + " (upload ring)");
            CHECK(rt.violations == 0);
            CHECK(c.ring_misses == 0);
            ring_draws += rt.ring_draws;
            ring_lists += rt.ring_lists;
        }
    }
    CHECK(ring_draws > 0 && ring_lists > 0);
}

TEST(a_small_or_stuck_ring_copies_instead_and_never_rewrites_live_bytes) {
    std::uint64_t used[2] = {}, misses[2] = {};
    for (const ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
        const Run d = run_direct(s, true);
        for (bool stuck : {false, true}) {
            RingTarget rt(4096, 1, 3, stuck);   // wraps often; stuck: the GPU never completes, so it fills and stays full
            RenderSplit::Counters c;
            same(d, run_ring(s, rt, 0, &c), s.name + (stuck ? " (stuck ring)" : " (small ring)"));
            CHECK(rt.violations == 0);
            used[stuck] += rt.ring_draws;
            misses[stuck] += c.ring_misses;
        }
    }
    std::fprintf(stderr, "small ring: %llu ring draws, %llu misses; stuck: %llu, %llu\n", (unsigned long long)used[0],
                 (unsigned long long)misses[0], (unsigned long long)used[1], (unsigned long long)misses[1]);
    CHECK(used[0] > 0 && misses[1] > 0);
}

TEST(no_upload_ring_env_keeps_the_copy_path) {
    setenv("NGB_SPLIT_RING", "0", 1);
    RingTarget rt(1u << 20, 1, 1);
    RenderSplit split(rt);
    split.start();
    CHECK(!split.index_gen());   // without the ring Kelvin builds the list, as before
    split.stop();
    unsetenv("NGB_SPLIT_RING");
}

int main() { return ngbt::run_all("test_render_split"); }
