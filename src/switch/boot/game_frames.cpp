// SPDX-License-Identifier: GPL-3.0-or-later
#include "game_frames.hpp"

#include <cstdio>
#include <utility>

#include "../../devices/nv2a.hpp"
#include "../../gfx/kelvin.hpp"
#include "../../gfx/nv_renderer.hpp"
#include "../../pgraph/pgraph_tap.hpp"
#if NGB_HAVE_PGRAPH_VK
#include "../../pgraph/vk_renderer.hpp"
#endif

namespace ngb::boot {

struct GameFrames::Impl final : pgraph::PgraphTap::Consumer {
    Kind kind = Kind::Off;
    std::unique_ptr<gfx::NvRenderer> renderer;
    std::unique_ptr<gfx::Kelvin> kelvin;
    std::unique_ptr<pgraph::PgraphTap> tap;
    bool installed = false;
    std::function<void()> on_render_thread;   // consumed on the render thread's first method()

    mutable std::mutex slot_mu;   // frame slot and counters (render thread writes, presenter reads)
    overlay::Image slot;
    bool fresh = false;
    std::uint64_t flips = 0, read_failures = 0, taken = 0;

    void method(std::uint32_t cls, std::uint32_t m, std::uint32_t p) override {
        if (on_render_thread) { auto f = std::move(on_render_thread); on_render_thread = nullptr; f(); }
        if (kind == Kind::Vulkan) {
            std::lock_guard<std::mutex> q(GameFrames::queue_lock());
            kelvin->method(cls, m, p);
        } else {
            kelvin->method(cls, m, p);
        }
    }

    // Render thread, from Kelvin's flip (inside method(), so the queue lock is held on Vulkan).
    void present(const gfx::NvSurface& s) {
        gfx::Image img;
        if (!renderer->read(s, &img) || img.w <= 0 || img.h <= 0) {
            std::lock_guard<std::mutex> g(slot_mu);
            ++read_failures;
            return;
        }
        for (std::size_t i = 3; i < img.rgba.size(); i += 4) img.rgba[i] = 255;  // the display layer is opaque
        std::lock_guard<std::mutex> g(slot_mu);
        slot.w = img.w;
        slot.h = img.h;
        slot.rgba.swap(img.rgba);
        fresh = true;
        ++flips;
    }

    void start(const Options& o) {
        on_render_thread = o.on_render_thread;
        tap = std::make_unique<pgraph::PgraphTap>(pgraph::PgraphTap::Options{o.ring_log2, o.flip_wait_ms});
        kelvin = std::make_unique<gfx::Kelvin>(*renderer, &tap->memory());
        if (o.log) kelvin->set_log(o.log);
        kelvin->set_present([this](const gfx::NvSurface& s) { present(s); });
        tap->start(this);
    }
};

GameFrames::GameFrames() : impl_(new Impl) {}
GameFrames::~GameFrames() { stop(); }

std::mutex& GameFrames::queue_lock() {
    static std::mutex m;
    return m;
}

bool GameFrames::vulkan_built() {
#if NGB_HAVE_PGRAPH_VK
    return true;
#else
    return false;
#endif
}

bool GameFrames::start_cpu(const Options& o) {
    if (impl_->kind != Kind::Off) return false;
    impl_->renderer = std::make_unique<gfx::NvCpuRenderer>();
    impl_->kind = Kind::Cpu;
    impl_->start(o);
    return true;
}

bool GameFrames::start_vulkan(const pgraph::VkShared* dev, const Options& o, std::string* err) {
#if NGB_HAVE_PGRAPH_VK
    if (impl_->kind != Kind::Off) {
        if (err) *err = "already started";
        return false;
    }
    if (!dev) {
        if (err) *err = "no shared Vulkan device";
        return false;
    }
    auto vk = std::make_unique<pgraph::VkNvRenderer>();
    bool ok;
    {
        std::lock_guard<std::mutex> q(queue_lock());
        ok = vk->open_shared(*dev);
    }
    if (!ok) {
        if (err) *err = vk->error();
        // Its partial objects are destroyed on the shared device (vkDeviceWaitIdle included): under the queue lock too.
        std::lock_guard<std::mutex> q(queue_lock());
        vk.reset();
        return false;
    }
    impl_->renderer = std::move(vk);
    impl_->kind = Kind::Vulkan;
    impl_->start(o);
    return true;
#else
    (void)dev;
    (void)o;
    if (err) *err = "built without the Vulkan renderer (NGB_VULKAN=1 and compiled shaders, NGB_SPV_DIR)";
    return false;
#endif
}

void GameFrames::install() {
    if (impl_->tap && !impl_->installed) {
        dev::set_method_tap(impl_->tap.get());
        impl_->installed = true;
    }
}

void GameFrames::stop() {
    if (!impl_) return;
    if (impl_->installed) {
        dev::set_method_tap(nullptr);
        impl_->installed = false;
    }
    if (impl_->tap) impl_->tap->stop();
    // The render thread is gone: release the renderer's GPU objects now, before the presenter destroys a shared device.
    // The tap stays (a guest thread may still call it; a stopped tap ignores methods).
    impl_->kelvin.reset();
    if (impl_->kind == Kind::Vulkan) {
        std::lock_guard<std::mutex> q(queue_lock());
        impl_->renderer.reset();
    } else {
        impl_->renderer.reset();
    }
}

bool GameFrames::take(overlay::Image& out) {
    std::lock_guard<std::mutex> g(impl_->slot_mu);
    if (!impl_->fresh) return false;
    out.w = impl_->slot.w;
    out.h = impl_->slot.h;
    out.rgba = impl_->slot.rgba;   // copy: the render thread keeps its buffer for the next swap
    impl_->fresh = false;
    ++impl_->taken;
    return true;
}

GameFrames::Kind GameFrames::kind() const { return impl_->kind; }

const char* GameFrames::kind_name(Kind k) {
    switch (k) {
        case Kind::Off: return "off";
        case Kind::Cpu: return "cpu";
        case Kind::Vulkan: return "vulkan";
    }
    return "?";
}

std::uint64_t GameFrames::flips() const {
    std::lock_guard<std::mutex> g(impl_->slot_mu);
    return impl_->flips;
}

std::string GameFrames::summary() const {
    std::uint64_t flips = 0, rf = 0, taken = 0;
    {
        std::lock_guard<std::mutex> g(impl_->slot_mu);
        flips = impl_->flips;
        rf = impl_->read_failures;
        taken = impl_->taken;
    }
    pgraph::PgraphTap::Counters c;
    if (impl_->tap) c = impl_->tap->counters();
    char b[256];
    std::snprintf(b, sizeof b,
                  "renderer=%s flips=%llu taken=%llu read_failures=%llu methods=%llu dropped=%llu flip_timeouts=%llu",
                  kind_name(impl_->kind), static_cast<unsigned long long>(flips), static_cast<unsigned long long>(taken),
                  static_cast<unsigned long long>(rf), static_cast<unsigned long long>(c.consumed),
                  static_cast<unsigned long long>(c.dropped), static_cast<unsigned long long>(c.flip_timeouts));
    return b;
}

pgraph::PgraphTap* GameFrames::tap() { return impl_->tap.get(); }

}  // namespace ngb::boot
