// SPDX-License-Identifier: GPL-3.0-or-later
#include "host_frames.hpp"

#include "../gfx/kelvin.hpp"
#include "../overlay/png.hpp"
#include "pgraph_tap.hpp"
#include "vk_loader.hpp"
#include "vk_renderer.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/stat.h>

namespace ngb::pgraph {

bool FrameDumpBackend::submit(const present::Image& f) {
    const std::uint64_t k = frames++;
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

bool inside_git_checkout(const std::string& dir) {
    std::string p = dir;
    while (!p.empty()) {
        struct stat st;
        if (stat((p + "/.git").c_str(), &st) == 0) return true;
        const std::size_t s = p.find_last_of('/');
        if (s == std::string::npos || p == "/") break;
        p = s == 0 ? std::string("/") : p.substr(0, s);
        if (p == "/") return stat("/.git", &st) == 0;
    }
    return false;
}

namespace {
bool mkdirs(const std::string& d) {
    for (std::size_t i = 1; i <= d.size(); ++i)
        if (i == d.size() || d[i] == '/') {
            const std::string p = d.substr(0, i);
            struct stat st;
            if (stat(p.c_str(), &st) != 0 && mkdir(p.c_str(), 0755) != 0) return false;
        }
    return true;
}
}  // namespace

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
    void present(const gfx::NvSurface& s) {
        gfx::Image img;
        if (!vk.read(s, &img)) {
            ++present_failures;
            return;
        }
        present::Image out;
        out.w = img.w;
        out.h = img.h;
        out.rgba = std::move(img.rgba);
        backend->submit(out);
    }
};

std::unique_ptr<HostFrames> HostFrames::start(const Options& o, std::string* err) {
    if (o.dir.empty() || o.dir[0] != '/') {
        *err = "frame directory must be an absolute path";
        return nullptr;
    }
    if (inside_git_checkout(o.dir)) {
        *err = "refusing a frame directory inside a git checkout (frames stay under ~/ngb-local)";
        return nullptr;
    }
    if (!mkdirs(o.dir)) {
        *err = "cannot create " + o.dir;
        return nullptr;
    }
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
                  "pgraph: frames=%llu written=%llu non_empty=%llu draws=%llu triangles=%llu clears=%llu "
                  "unimplemented=%llu distinct_unimplemented=%zu unsupported_features=%llu texture_failures=%llu "
                  "vertex_fetch_failures=%llu ring_pushed=%llu dropped=%llu flip_timeouts=%llu vk_submits=%llu "
                  "pipelines=%llu textures=%llu",
                  (unsigned long long)b.frames, (unsigned long long)b.written, (unsigned long long)b.non_empty,
                  (unsigned long long)k.draws, (unsigned long long)k.triangles, (unsigned long long)k.clears,
                  (unsigned long long)k.unimplemented, impl_->kelvin->unimplemented().size(),
                  (unsigned long long)k.unsupported_features, (unsigned long long)k.texture_failures,
                  (unsigned long long)k.vertex_fetch_failures, (unsigned long long)c.pushed,
                  (unsigned long long)c.dropped, (unsigned long long)c.flip_timeouts,
                  (unsigned long long)impl_->vk.submits(), (unsigned long long)impl_->vk.pipelines(),
                  (unsigned long long)impl_->vk.textures());
    return s;
}

}  // namespace ngb::pgraph
