// SPDX-License-Identifier: GPL-3.0-or-later
#include "host_frames.hpp"

#include <algorithm>
#include <vector>

#include "frame_dir.hpp"

#include "../gfx/kelvin.hpp"
#include "../overlay/png.hpp"
#include "pgraph_tap.hpp"
#include "vk_loader.hpp"
#include "vk_renderer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace ngb::pgraph {

bool FrameDumpBackend::submit(const present::Image& f) {
    const std::uint64_t k = frames++;
    ++inspected;
    bool any = false;
    for (std::size_t i = 4; i + 3 < f.rgba.size() && !any; i += 4)
        any = std::memcmp(&f.rgba[i], &f.rgba[0], 3) != 0;
    if (!any && !f.rgba.empty()) any = f.rgba[0] | f.rgba[1] | f.rgba[2];
    if (any) ++non_empty;
    if (k % every_ != 0) return true;
    char name[64];
    std::snprintf(name, sizeof name, "/frame_%06llu.png", static_cast<unsigned long long>(k));
    if (overlay::write_file(dir_ + name, overlay::encode_png(f))) ++written;
    else ++write_failures;
    return true;
}

struct HostFrames::Impl final : PgraphTap::Consumer {
    VkNvRenderer vk;
    std::unique_ptr<FrameDumpBackend> backend;
    std::unique_ptr<gfx::Kelvin> kelvin;
    std::unique_ptr<PgraphTap> tap;
    mutable std::mutex mu;  // guards the counters read by summary() from another thread
    std::uint64_t present_failures = 0;

    void method(std::uint32_t cls, std::uint32_t m, std::uint32_t p) override {
        std::lock_guard<std::mutex> g(mu);
        kelvin->method(cls, m, p);
    }
    void batch(const Item* it, std::size_t n) override {   // one lock per batch, not per method
        std::lock_guard<std::mutex> g(mu);
        for (std::size_t i = 0; i < n; ++i) kelvin->method(it[i].cls, it[i].method, it[i].param);
    }
    // Readback-free flip (ADR 0025 amendment 4): the surface is copied on the GPU and submitted without a wait; only
    // the frames written as PNG (every Nth) are read back. NGB_PGRAPH_READBACK=1 restores a readback per flip.
    bool readback_all = false;
    std::uint64_t present_ns = 0, flips = 0;
    void present(const gfx::NvSurface& s) {
        const auto t0 = std::chrono::steady_clock::now();
        ++flips;
        gfx::Image img;
        bool ok;
        if (readback_all || backend->wants(backend->frames)) {
            ok = vk.read(s, &img);
        } else {
            GpuFrame f;
            ok = vk.snapshot(s, &f);
        }
        if (!ok) ++present_failures;
        else if (!img.rgba.empty()) {
            present::Image out;
            out.w = img.w;
            out.h = img.h;
            out.rgba = std::move(img.rgba);
            backend->submit(out);
        } else {
            backend->skip();
        }
        present_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    }
};

std::unique_ptr<HostFrames> HostFrames::start(const Options& o, std::string* err) {
    const char* home = std::getenv("HOME");
    if (!prepare_frame_dir(o.dir, home ? home : "", err)) return nullptr;
    auto impl = std::make_unique<Impl>();
    PFN_vkGetInstanceProcAddr gipa = load_vulkan_loader();
    if (!gipa) {
        *err = "no Vulkan loader (install: brew install molten-vk vulkan-loader)";
        return nullptr;
    }
    if (!impl->vk.open(gipa)) {
        *err = impl->vk.error();
        return nullptr;
    }
    impl->backend = std::make_unique<FrameDumpBackend>(o.dir, o.every);
    impl->tap = std::make_unique<PgraphTap>(PgraphTap::Options{20, o.flip_wait_ms});
    impl->kelvin = std::make_unique<gfx::Kelvin>(impl->vk, &impl->tap->memory());
    impl->kelvin->set_log([](const std::string& l) { std::fprintf(stderr, "%s\n", l.c_str()); });
    impl->readback_all = std::getenv("NGB_PGRAPH_READBACK") != nullptr;
    // F2 on the harness (local measurement): NGB_PGRAPH_SCALE=1.5 (handheld 720p) or 2.25 (docked 1080p),
    // NGB_PGRAPH_ANISO=1..16.
    {
        gfx::NvQuality q;
        if (const char* v = std::getenv("NGB_PGRAPH_SCALE")) q.scale = std::atof(v);
        if (const char* v = std::getenv("NGB_PGRAPH_ANISO")) q.anisotropy = std::atoi(v);
        impl->vk.set_quality(q);
        if (q != gfx::NvQuality())
            std::fprintf(stderr, "[pgraph] quality scale=%.3f anisotropy=%d\n", impl->vk.quality().scale,
                         impl->vk.quality().anisotropy);
    }
    if (const char* t = std::getenv("NGB_PGRAPH_TRACE_DRAWS")) impl->kelvin->set_trace_draws(std::atoi(t));  // local triage
    Impl* raw = impl.get();
    impl->kelvin->set_present([raw](const gfx::NvSurface& s) { raw->present(s); });
    impl->tap->start(impl.get());
    dev::set_method_tap(impl->tap.get());
    std::fprintf(stderr, "[pgraph] renderer on %s, frames every %u to the frame directory\n", impl->vk.device_name().c_str(), o.every);
    return std::unique_ptr<HostFrames>(new HostFrames(std::move(impl)));
}

HostFrames::HostFrames(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}

HostFrames::~HostFrames() {
    dev::set_method_tap(nullptr);
    if (impl_ && impl_->tap) impl_->tap->stop();
}

std::string HostFrames::summary() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    const gfx::KelvinStats& k = impl_->kelvin->stats();
    const PgraphTap::Counters c = impl_->tap->counters();
    const FrameDumpBackend& b = *impl_->backend;
    char s[512];
    std::snprintf(s, sizeof s,
                  "pgraph: frames=%llu written=%llu non_empty=%llu/%llu draws=%llu triangles=%llu clears=%llu "
                  "unimplemented=%llu distinct_unimplemented=%zu unsupported_features=%llu texture_failures=%llu "
                  "vertex_fetch_failures=%llu ring_pushed=%llu dropped=%llu flip_timeouts=%llu vk_submits=%llu "
                  "pipelines=%llu textures=%llu",
                  (unsigned long long)b.frames, (unsigned long long)b.written, (unsigned long long)b.non_empty,
                  (unsigned long long)b.inspected,
                  (unsigned long long)k.draws, (unsigned long long)k.triangles, (unsigned long long)k.clears,
                  (unsigned long long)k.unimplemented, impl_->kelvin->unimplemented().size(),
                  (unsigned long long)k.unsupported_features, (unsigned long long)k.texture_failures,
                  (unsigned long long)k.vertex_fetch_failures, (unsigned long long)c.pushed,
                  (unsigned long long)c.dropped, (unsigned long long)c.flip_timeouts,
                  (unsigned long long)impl_->vk.submits(), (unsigned long long)impl_->vk.pipelines(),
                  (unsigned long long)impl_->vk.textures());
    // The most executed methods without a handler (class << 16 | method, count): local triage of what to add next.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> top;
    for (const auto& u : impl_->kelvin->unimplemented()) top.emplace_back(u.second, u.first);
    std::sort(top.rbegin(), top.rend());
    std::string out = s;
    char t[320];
    std::snprintf(t, sizeof t, "\npgraph: render_thread_ms transform=%.1f state=%.1f renderer=%.1f vertices=%llu",
                  k.transform_ns / 1e6, k.state_ns / 1e6, k.renderer_ns / 1e6, (unsigned long long)k.vertices);
    out += t;
    std::snprintf(t, sizeof t,
                  "\npgraph: render_thread busy_ms=%.1f cpu_ms=%.1f batches=%llu present_ms=%.1f flips=%llu full_waits=%llu "
                  "full_wait_ms=%.1f%s",
                  c.busy_us / 1e3, c.busy_cpu_us / 1e3, (unsigned long long)c.batches, impl_->present_ns / 1e6,
                  (unsigned long long)impl_->flips, (unsigned long long)c.full_waits, c.full_wait_us / 1e3,
                  impl_->readback_all ? " readback=every-flip" : "");
    out += t;
    out += "\npgraph: top_unimplemented=";
    for (std::size_t i = 0; i < top.size() && i < 12; ++i) {
        char b[48];
        std::snprintf(b, sizeof b, "%s%02x:%04x*%llu", i ? "," : "", top[i].second >> 16, top[i].second & 0xFFFF,
                      (unsigned long long)top[i].first);
        out += b;
    }
    return out;
}

}  // namespace ngb::pgraph
