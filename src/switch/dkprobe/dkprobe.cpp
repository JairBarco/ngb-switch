// SPDX-License-Identifier: GPL-3.0-or-later
// deko3d probe (make APP=ngb-dkprobe NGB_DKSH_DIR=<dir>): the first thing to run on a console for the deko3d backend
// (docs/research/DEKO3D.md). Draws through sw::DkNvRenderer exactly as Kelvin would with pre-transformed vertices:
// clear, depth clear, a vertex-coloured triangle and a textured quad with the uber combiner, then presents. It reads
// three pixels back and writes PASS or FAIL lines to sdmc:/switch/ngb-dkprobe.log, so a run needs no photo to judge:
//   DKPROBE open=ok|fail ...        the device, queue, memory and DKSH shaders
//   DKPROBE pixel name=... want=... got=... ok=0|1
//   DKPROBE check name=winding|depth_tex|no_vb|ts_unit ok=0|1 ...   console-only checks (probe_checks.hpp, gap 8)
//   DKPROBE checks=N/4 ...
//   DKPROBE result=PASS|FAIL frames=N fatal=0|1 checks=0|1   (PASS needs the pixels and every check)
// Plus exits; any other button keeps the picture up. No game data: every byte drawn is made here.
#include <switch.h>

#include <cmath>
#include <cstdio>
#include <memory>

#include "../gfx_dk/dk_renderer.hpp"
#include "probe_checks.hpp"

namespace {

using namespace ngb;

gfx::NvDrawState state(bool textured) {
    gfx::NvDrawState st;
    // Final combiner: rgb = D, alpha = G (the Vulkan renderer's tests use the same pass-through).
    st.combiner.fin.a = st.combiner.fin.b = st.combiner.fin.c = st.combiner.fin.e = st.combiner.fin.f = gfx::Input{};
    st.combiner.fin.d = gfx::Input{textured ? gfx::Reg::T0 : gfx::Reg::V0, gfx::Map::UnsignedIdentity, gfx::Chan::Rgb};
    st.combiner.fin.g = gfx::Input{gfx::Reg::V0, gfx::Map::UnsignedIdentity, gfx::Chan::Alpha};
    st.raster.cull = false;
    return st;
}

gfx::NvVertex vtx(float x, float y, float r, float g, float b, float u, float v) {
    gfx::NvVertex o;
    o.pos[0] = x;
    o.pos[1] = y;
    o.pos[2] = 0.5f;
    o.pos[3] = 1.0f;
    o.v0[0] = r;
    o.v0[1] = g;
    o.v0[2] = b;
    o.v0[3] = 1.0f;
    o.t[0][0] = u;
    o.t[0][1] = v;
    o.t[0][3] = 1.0f;
    return o;
}

struct Want {
    const char* name;
    int x, y;
    int r, g, b;
};

}  // namespace

int main(int, char**) {
    std::FILE* log = std::fopen("sdmc:/switch/ngb-dkprobe.log", "w");
    auto say = [&](const char* fmt, auto... a) {
        if (!log) return;
        std::fprintf(log, fmt, a...);
        std::fputc('\n', log);
        std::fflush(log);
    };
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    auto dk = std::make_unique<sw::DkNvRenderer>();
    const bool opened = dk->open() && dk->open_swapchain(nwindowGetDefault(), 1280, 720);
    say("DKPROBE open=%s error=\"%s\" scratch_per_warp=%u queue_kb=%llu device_kb=%llu version=%s build=%s", opened ? "ok" : "fail",
        dk->error().c_str(), static_cast<unsigned>(dk->scratch_per_warp()), static_cast<unsigned long long>(dk->queue_bytes() >> 10),
        static_cast<unsigned long long>(dk->device_bytes() >> 10), NGB_VERSION_STR, NGB_GIT_HASH);

    // The console-only checks first (they draw on their own surfaces), then the picture loop.
    sw::ProbeClock clock;
    clock.now_ns = [] { return armTicksToNs(armGetSystemTick()); };
    clock.sleep_ns = [](std::uint64_t ns) { svcSleepThread(static_cast<std::int64_t>(ns)); };
    const bool checks = opened && sw::run_probe_checks(*dk, log, clock).all();

    gfx::NvSurface s;
    s.color_offset = 0x1000;
    s.w = 640;
    s.h = 480;
    s.color_format = 8;   // A8R8G8B8
    s.zeta_format = 2;    // Z24S8
    s.zeta_offset = 0x2000;

    // A 2x2 checker texture, nearest: green and blue texels.
    auto tex = std::make_shared<gfx::NvTexture>();
    tex->w = tex->h = 2;
    tex->rgba = {0, 255, 0, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 255, 0, 255};
    tex->hash = 0x6b70726f6265ull;

    int frames = 0;
    bool judged = false, pass = false;
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        if (!opened || dk->fatal()) {
            svcSleepThread(16'000'000);
            continue;
        }
        dk->clear(s, gfx::IRect{0, 0, s.w, s.h}, gfx::Vec4{0.125, 0.125, 0.125, 1.0}, 0xF);
        dk->clear_zs(s, gfx::IRect{0, 0, s.w, s.h}, true, 1.0f, true, 0);
        // Left half: a red triangle (clip space, y down as on Vulkan).
        const std::vector<gfx::NvVertex> tri = {vtx(-0.9f, 0.8f, 1, 0, 0, 0, 0), vtx(-0.1f, 0.8f, 1, 0, 0, 0, 0), vtx(-0.5f, -0.8f, 1, 0, 0, 0, 0)};
        dk->draw(s, state(false), tri);
        // Right half: a textured quad, indexed.
        gfx::NvDrawState ts = state(true);
        ts.stages[0].mode = gfx::NvTexMode::Project2D;
        ts.stages[0].tex = tex;
        ts.stages[0].wrap_u = ts.stages[0].wrap_v = gfx::NvWrap::Clamp;
        const std::vector<gfx::NvVertex> quad = {vtx(0.1f, -0.8f, 1, 1, 1, 0, 0), vtx(0.9f, -0.8f, 1, 1, 1, 1, 0), vtx(0.9f, 0.8f, 1, 1, 1, 1, 1),
                                                 vtx(0.1f, 0.8f, 1, 1, 1, 0, 1)};
        dk->draw_indexed(s, ts, quad, {0, 1, 2, 0, 2, 3});
        if (!judged) {
            judged = true;
            gfx::Image img;
            const bool read = dk->read(s, &img) && img.w == s.w && img.h == s.h;
            say("DKPROBE read=%s w=%d h=%d", read ? "ok" : "fail", img.w, img.h);
            pass = read;
            // Background corner; inside the triangle; the quad's top-left texel (green) and top-right texel (blue).
            const Want wants[] = {{"clear", 4, 4, 32, 32, 32}, {"triangle", 160, 300, 255, 0, 0}, {"tex00", 352, 96, 0, 255, 0}, {"tex10", 576, 96, 0, 0, 255}};
            for (const Want& w : wants) {
                int r = -1, g = -1, b = -1;
                if (read) {
                    const std::size_t at = (static_cast<std::size_t>(w.y) * img.w + w.x) * 4;
                    r = img.rgba[at];
                    g = img.rgba[at + 1];
                    b = img.rgba[at + 2];
                }
                const bool ok = read && std::abs(r - w.r) <= 2 && std::abs(g - w.g) <= 2 && std::abs(b - w.b) <= 2;
                pass = pass && ok;
                say("DKPROBE pixel name=%s at=%d,%d want=%d,%d,%d got=%d,%d,%d ok=%d", w.name, w.x, w.y, w.r, w.g, w.b, r, g, b, ok ? 1 : 0);
            }
        }
        if (!dk->present_surface(s)) say("DKPROBE present=fail frame=%d error=\"%s\"", frames, dk->error().c_str());
        ++frames;
        if (frames == 120)
            say("DKPROBE result=%s frames=%d fatal=%d checks=%d submits=%llu cmd_peak_kb=%llu cmd_flushes=%llu error=\"%s\"",
                pass && checks && !dk->fatal() ? "PASS" : "FAIL", frames, dk->fatal() ? 1 : 0, checks ? 1 : 0,
                static_cast<unsigned long long>(dk->submits()),
                static_cast<unsigned long long>(dk->cmd_peak_bytes() >> 10), static_cast<unsigned long long>(dk->cmd_flushes()),
                dk->error().c_str());
    }
    if (frames < 120) say("DKPROBE result=FAIL frames=%d fatal=%d error=\"%s\"", frames, dk->fatal() ? 1 : 0, dk->error().c_str());
    dk.reset();
    if (log) std::fclose(log);
    return 0;
}
