// SPDX-License-Identifier: GPL-3.0-or-later
// Frame capture (src/gfx/nv_capture.hpp): Kelvin::capture_state rebuilds the decoder's state, the file format round
// trips, and a capture replays to the same image as the stream it was taken from. Synthetic streams only
// (tests/gfx/nv_streams.hpp): no capture of the game is ever used here.
#include "nv_streams.hpp"
#include "test_util.hpp"
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/capture_check.hpp"
#include "../../src/gfx/nv_capture.hpp"

#include <functional>
#include <set>

using namespace ngb::gfx;

namespace {

struct Named {
    const char* name;
    std::function<ngbt_nv::Stream()> make;
};

std::vector<Named> scenes() {
    return {
        {"clear", ngbt_nv::scene_clear},
        {"triangle", ngbt_nv::scene_triangle},
        {"textured_quad", ngbt_nv::scene_textured_quad},
        {"depth_stencil", ngbt_nv::scene_depth_stencil},
        {"cull_alpha", ngbt_nv::scene_cull_alpha},
        {"near_clip", ngbt_nv::scene_near_clip},
        {"palette", ngbt_nv::scene_palette},
        {"ff_fog_texgen", ngbt_nv::scene_ff_fog_texgen},
        {"mip_yuv", ngbt_nv::scene_mip_yuv},
        {"lod_bias", ngbt_nv::scene_lod_bias},
        {"rtt", ngbt_nv::scene_rtt},
        {"ff_light", ngbt_nv::scene_ff_light},
        {"two_sided", ngbt_nv::scene_two_sided},
        {"window_clip", ngbt_nv::scene_window_clip},
        {"ff_gpu_light", ngbt_nv::scene_ff_gpu_light},
        {"ff_gpu_texgen", ngbt_nv::scene_ff_gpu_texgen},
        {"dxt", ngbt_nv::scene_dxt},
        {"vp_ops", ngbt_nv::scene_vp_ops},
        {"bumpenv", [] { return ngbt_nv::scene_bumpenv(true); }},
        {"shadow_lit", [] { return ngbt_nv::scene_shadow(true); }},
    };
}

Kelvin::ShadowPolicy policy(const ngbt_nv::Stream& s) {
    return s.shadows_map ? Kelvin::ShadowPolicy::Map : s.shadows_lit ? Kelvin::ShadowPolicy::Lit : Kelvin::ShadowPolicy::Legacy;
}

// The whole stream on one Kelvin.
bool direct(ngbt_nv::Stream& s, Image* out) {
    NvCpuRenderer r;
    return ngbt_nv::run(s, r, out);
}

// Methods [0, split) on Kelvin A, A's capture_state() into a fresh Kelvin B on the same renderer (its surfaces carry
// over), then methods [split, end) on B.
bool split_run(ngbt_nv::Stream& s, std::size_t split, Image* out) {
    NvCpuRenderer r;
    bool got = false;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pre;
    {
        Kelvin a(r, &s.ram);
        a.set_shadow_policy(policy(s));
        a.set_present([&](const NvSurface& surf) { got = r.read(surf, out); });
        for (std::size_t i = 0; i < split; ++i) a.method(0x97, s.m[i].first, s.m[i].second);
        a.capture_state(&pre);
    }
    Kelvin b(r, &s.ram);
    b.set_shadow_policy(policy(s));
    b.set_present([&](const NvSurface& surf) { got = r.read(surf, out); });
    for (const auto& mp : pre) b.method(0x97, mp.first, mp.second);
    for (std::size_t i = split; i < s.m.size(); ++i) b.method(0x97, s.m[i].first, s.m[i].second);
    return got;
}

bool same(const Image& a, const Image& b) { return a.w == b.w && a.h == b.h && a.rgba == b.rgba; }

// RAMIN with a DMA object (base 0, limit 0xFFFF) at every instance the stream names; the synthetic RAM is base 0.
NvCapture capture_of(const ngbt_nv::Stream& s, std::size_t split) {
    NvCapture c;
    c.meta = "synthetic";
    {
        NvCpuRenderer r;
        ngbt_nv::FakeRam ram = s.ram;
        Kelvin a(r, &ram);
        for (std::size_t i = 0; i < split; ++i) a.method(0x97, s.m[i].first, s.m[i].second);
        a.capture_state(&c.preamble);
    }
    for (std::size_t i = split; i < s.m.size(); ++i) c.methods.push_back({0x97, s.m[i].first, s.m[i].second});
    c.ramin.assign(0x100000, 0);
    for (const auto& mp : s.m)
        if (mp.first >= 0x0180 && mp.first <= 0x01A8 && mp.second + 12 <= c.ramin.size() && (mp.second & 3) == 0) {
            const std::uint32_t lim = static_cast<std::uint32_t>(s.ram.bytes.size() - 1);
            std::memcpy(&c.ramin[mp.second + 4], &lim, 4);
        }
    c.ram = s.ram.bytes;
    return c;
}

}  // namespace

TEST(capture_state_at_frame_start) {
    for (const Named& n : scenes()) {
        ngbt_nv::Stream s = n.make();
        Image want, got;
        CHECK(direct(s, &want));
        std::size_t split = 0;   // the first clear or draw
        while (split < s.m.size() && s.m[split].first != 0x1D94 && !(s.m[split].first == 0x17FC && s.m[split].second))
            ++split;
        CHECK(split_run(s, split, &got));
        if (!same(want, got)) std::printf("  scene %s: frame-start split differs\n", n.name);
        CHECK(same(want, got));
    }
}

// Not rtt: a target drawn before the split is known to Kelvin A's renderer-side registry only, so B samples the guest
// bytes instead (the documented limit of a capture: targets drawn in an earlier frame; replay --passes 2).
TEST(capture_state_after_every_draw) {
    for (const Named& n : scenes()) {
        if (std::string(n.name) == "rtt") continue;
        ngbt_nv::Stream s = n.make();
        Image want;
        CHECK(direct(s, &want));
        for (std::size_t i = 0; i < s.m.size(); ++i) {
            if (s.m[i].first != 0x17FC || s.m[i].second != 0) continue;   // BEGIN_END(end)
            Image got;
            CHECK(split_run(s, i + 1, &got));
            if (!same(want, got)) std::printf("  scene %s: split after method %zu differs\n", n.name, i);
            CHECK(same(want, got));
        }
    }
}

TEST(capture_state_skips_actions) {
    ngbt_nv::Stream s = ngbt_nv::scene_textured_quad();
    NvCpuRenderer r;
    Kelvin k(r, &s.ram);
    for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pre;
    k.capture_state(&pre);
    CHECK(!pre.empty() && pre[0].first == 0x0000);
    for (const auto& mp : pre) {
        const std::uint32_t m = mp.first;
        CHECK(m != 0x17FC && m != 0x1D94 && m != 0x012C && !(m >= 0x1800 && m <= 0x181C));   // no draw, clear, flip
        CHECK(!(m >= 0x1500 && m <= 0x169C));                                                 // no immediate vertex
    }
    // A fresh Kelvin that took the preamble captures the same state again.
    Kelvin k2(r, &s.ram);
    for (const auto& mp : pre) k2.method(0x97, mp.first, mp.second);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pre2;
    k2.capture_state(&pre2);
    std::set<std::pair<std::uint32_t, std::uint32_t>> a(pre.begin(), pre.end()), b(pre2.begin(), pre2.end());
    CHECK(a == b);
}

TEST(capture_file_round_trip) {
    ngbt_nv::Stream s = ngbt_nv::scene_textured_quad();
    NvCapture c = capture_of(s, 0);
    c.meta = "flip=1 build=test";
    std::vector<std::uint8_t> bytes;
    nv_capture_write(c, &bytes);
    NvCapture back;
    std::string err;
    CHECK(nv_capture_read(bytes.data(), bytes.size(), &back, &err));
    CHECK(back.meta == c.meta);
    CHECK(back.preamble == c.preamble);
    CHECK_EQ(back.methods.size(), c.methods.size());
    bool methods_same = back.methods.size() == c.methods.size();
    for (std::size_t i = 0; methods_same && i < c.methods.size(); ++i)
        methods_same = back.methods[i].cls == c.methods[i].cls && back.methods[i].method == c.methods[i].method &&
                       back.methods[i].param == c.methods[i].param;
    CHECK(methods_same);
    CHECK(back.ramin == c.ramin && back.ram == c.ram);
    // Malformed input never parses.
    CHECK(!nv_capture_read(bytes.data(), 7, &back, &err));
    std::vector<std::uint8_t> bad = bytes;
    bad[0] = 'X';
    CHECK(!nv_capture_read(bad.data(), bad.size(), &back, &err));
    CHECK(!nv_capture_read(bytes.data(), bytes.size() - 1, &back, &err));   // the RAM section is cut short
    // An unknown section is skipped.
    std::vector<std::uint8_t> extra = bytes;
    const std::uint8_t unk[12] = {'X', 'T', 'R', 'A', 1, 0, 0, 0, 0, 0, 0, 0};
    extra.insert(extra.end(), unk, unk + 12);
    extra.push_back(0x55);
    CHECK(nv_capture_read(extra.data(), extra.size(), &back, &err) && back.ram == c.ram);
}

TEST(capture_memory_resolves_dma_objects) {
    NvCapture c;
    c.ramin.assign(64, 0);
    c.ram.assign(0x3000, 0);
    c.ram[0x2004] = 0xAB;
    // Object at 0x10: frame 0x2000, adjust 4 (flags bits 20-31), limit 0xFF.
    const std::uint32_t flags = 4u << 20, limit = 0xFF, frame = 0x2000;
    std::memcpy(&c.ramin[0x10], &flags, 4);
    std::memcpy(&c.ramin[0x14], &limit, 4);
    std::memcpy(&c.ramin[0x18], &frame, 4);
    NvCaptureMemory m(c);
    const std::uint8_t* p = m.map(0x10, 0, 4);
    CHECK(p && p[0] == 0xAB);
    CHECK(m.map(0x10, 0xFF, 1) != nullptr);
    CHECK(m.map(0x10, 0xFF, 2) == nullptr);    // past the limit
    CHECK(m.map(0x10, 0, 0) == nullptr);
    CHECK(m.map(0x12, 0, 4) == nullptr);       // unaligned instance
    CHECK(m.map(0x3C, 0, 4) == nullptr);       // object past the RAMIN
    const std::uint32_t big = 0xFFFFFF;
    std::memcpy(&c.ramin[0x14], &big, 4);
    CHECK(m.map(0x10, 0x1000, 4) == nullptr);  // inside the limit, past the captured RAM
}

TEST(capture_replays_to_the_same_image) {
    for (const Named& n : scenes()) {
        ngbt_nv::Stream s = n.make();
        Image want;
        CHECK(direct(s, &want));
        std::size_t split = 0;
        while (split < s.m.size() && s.m[split].first != 0x1D94 && !(s.m[split].first == 0x17FC && s.m[split].second))
            ++split;
        const NvCapture c = capture_of(s, split);
        std::vector<std::uint8_t> bytes;
        nv_capture_write(c, &bytes);
        NvCapture back;
        std::string err;
        CHECK(nv_capture_read(bytes.data(), bytes.size(), &back, &err));
        for (int passes = 1; passes <= 2; ++passes) {
            NvCpuRenderer r;
            Image got;
            const std::uint64_t flips = nv_capture_replay(back, r, passes, policy(s), [&](const NvSurface& surf) { r.read(surf, &got); });
            CHECK_EQ(flips, static_cast<std::uint64_t>(passes));
            if (!same(want, got)) std::printf("  scene %s: replay (%d pass) differs\n", n.name, passes);
            CHECK(same(want, got));
        }
    }
}

TEST(capture_check_judges_against_a_reference) {   // the rule ngb-dk-replay and the ngb-dkreplay NRO share
    ngbt_nv::Stream s = ngbt_nv::scene_textured_quad();
    Image want;
    CHECK(direct(s, &want));
    const NvCapture c = capture_of(ngbt_nv::scene_textured_quad(), 0);
    NvCpuRenderer r;
    const CaptureCheck same_ref = check_capture(c, r, &want, CaptureCheckLimits{}, Kelvin::ShadowPolicy::Legacy);
    CHECK(same_ref.pass && same_ref.read && same_ref.compared && same_ref.flips == 1 && same_ref.max_delta == 0);
    CHECK(capture_check_line("q", same_ref).find("result=PASS") != std::string::npos);
    Image off = want;
    for (std::size_t i = 0; i < off.rgba.size(); i += 4) off.rgba[i] = static_cast<std::uint8_t>(off.rgba[i] ^ 0x80);
    NvCpuRenderer r2;
    const CaptureCheck bad = check_capture(c, r2, &off, CaptureCheckLimits{}, Kelvin::ShadowPolicy::Legacy);
    CHECK(!bad.pass && bad.max_delta == 128 && capture_check_line("q", bad).find("result=FAIL") != std::string::npos);
    NvCpuRenderer r3;
    const CaptureCheck none = check_capture(c, r3, nullptr, CaptureCheckLimits{}, Kelvin::ShadowPolicy::Legacy);
    CHECK(none.pass && !none.compared && capture_check_line("q", none).find("ref=none") != std::string::npos);
    Image small(4, 4);
    NvCpuRenderer r4;
    CHECK(!check_capture(c, r4, &small, CaptureCheckLimits{}, Kelvin::ShadowPolicy::Legacy).pass);
}

// NGB_CAPTURE_SYNTH_OUT=path: also writes the synthetic textured-quad capture there (make -C src/gfx test replays it
// through ngb-scene-tool replay).
int main() {
    if (const char* p = std::getenv("NGB_CAPTURE_SYNTH_OUT")) {
        ngbt_nv::Stream s = ngbt_nv::scene_textured_quad();
        std::vector<std::uint8_t> bytes;
        nv_capture_write(capture_of(s, 0), &bytes);
        if (!write_file_bytes(p, bytes)) return 1;
    }
    return ngbt::run_all("capture");
}
