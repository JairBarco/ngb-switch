// SPDX-License-Identifier: GPL-3.0-or-later
// GameFrames (src/switch/boot/game_frames.hpp): the game NRO's renderer hookup on the CPU reference renderer, fed the
// synthetic Kelvin streams through the PGRAPH tap as the NV2A puller would. The frame the presenter takes must equal
// the CPU renderer's own output for the same stream. Synthetic methods only; no GPU, no game data.
#include "../gfx/nv_streams.hpp"
#include "../gfx/test_util.hpp"

#include "../../src/devices/nv2a.hpp"
#include "../../src/pgraph/pgraph_tap.hpp"
#include "../../src/switch/boot/game_frames.hpp"

using ngb::boot::GameFrames;

namespace {
void feed(GameFrames& gf, const ngbt_nv::Stream& s) {
    for (const auto& mp : s.m) gf.tap()->method(ngb::dev::Nv2aMethod{0, 0x97, mp.first, mp.second, false});
}
}  // namespace

TEST(cpu_frames_match_the_reference) {
    GameFrames gf;
    GameFrames::Options o;
    o.flip_wait_ms = 2000;  // the flip returns once the render thread has drawn it
    CHECK(gf.start_cpu(o));
    CHECK(gf.kind() == GameFrames::Kind::Cpu);
    ngb::overlay::Image out;
    CHECK(!gf.take(out));
    ngbt_nv::Stream s = ngbt_nv::scene_clear();
    feed(gf, s);
    CHECK(gf.flips() == 1u);
    CHECK(gf.take(out));
    CHECK(!gf.take(out));  // taken once
    ngb::gfx::NvCpuRenderer ref;
    ngb::gfx::Image want;
    ngbt_nv::Stream s2 = ngbt_nv::scene_clear();
    CHECK(ngbt_nv::run(s2, ref, &want));
    CHECK_EQ(out.w, want.w);
    CHECK_EQ(out.h, want.h);
    bool same = out.rgba.size() == want.rgba.size();
    for (std::size_t i = 0; same && i < want.rgba.size(); ++i)
        same = (i % 4 == 3) ? out.rgba[i] == 255 : out.rgba[i] == want.rgba[i];
    CHECK(same);
    CHECK(gf.summary().find("renderer=cpu flips=1 taken=1") != std::string::npos);
    gf.stop();
    gf.stop();
}

TEST(install_hands_the_tap_to_the_nv2a_model) {
    GameFrames gf;
    CHECK(gf.start_cpu(GameFrames::Options()));
    CHECK(!gf.start_cpu(GameFrames::Options()));  // once
    CHECK(ngb::dev::method_tap() == nullptr);
    gf.install();
    CHECK(ngb::dev::method_tap() == gf.tap());
    gf.stop();
    CHECK(ngb::dev::method_tap() == nullptr);
}

TEST(vulkan_needs_the_build_flag) {
    GameFrames gf;
    std::string err;
    if (!GameFrames::vulkan_built()) {
        CHECK(!gf.start_vulkan(nullptr, GameFrames::Options(), &err));
        CHECK(err.find("NGB_SPV_DIR") != std::string::npos);
    }
    CHECK(gf.kind() == GameFrames::Kind::Off);
    CHECK(std::string(GameFrames::kind_name(GameFrames::Kind::Vulkan)) == "vulkan");
}

int main() { return ngbt::run_all("game_frames"); }
