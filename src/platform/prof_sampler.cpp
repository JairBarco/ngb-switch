// SPDX-License-Identifier: GPL-3.0-or-later
#include "prof_sampler.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <pthread.h>
#endif

namespace ngb::prof {

namespace {
std::int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace

Sampler::Sampler(Profiler& p, PcSource src, std::function<void()> on_start) : p_(p), src_(std::move(src)), on_start_(std::move(on_start)) {}

bool Sampler::start() {
    if (running_.exchange(true)) return false;
    stop_ = false;
    t0_ns_ = steady_ns();
    th_ = std::thread([this] { run(); });   // the console build has exceptions off: a failure aborts like any thread
    return true;
}

void Sampler::stop() {
    if (!running_.load()) return;
    stop_ = true;
    if (th_.joinable()) th_.join();
    t_stop_ns_ = steady_ns();
    running_ = false;
}

std::uint64_t Sampler::now_ms() const { return static_cast<std::uint64_t>((steady_ns() - t0_ns_) / 1000000); }

void Sampler::run() {
    if (on_start_) on_start_();
    const std::int64_t period = 1000000000ll / static_cast<std::int64_t>(p_.config().hz);
    std::int64_t next = steady_ns() + period;
    while (!stop_.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(std::max<std::int64_t>(0, next - steady_ns())));
        const std::int64_t t = steady_ns();
        if (t > next + 5 * period) {   // ran late (the core was busy): re-anchor instead of bursting
            missed_.fetch_add(static_cast<std::uint64_t>((t - next) / period), std::memory_order_relaxed);
            next = t;
        }
        next += period;
        std::uint32_t pc = 0;
        if (src_) {
            const std::int64_t s0 = steady_ns();
            pc = src_();
            src_ns_.fetch_add(static_cast<std::uint64_t>(steady_ns() - s0), std::memory_order_relaxed);
        }
        if (!pc) no_pc_.fetch_add(1, std::memory_order_relaxed);
        const std::uint8_t phase = g_render.load(std::memory_order_relaxed);
        p_.sample(now_ms(), pc, g_guest.load(std::memory_order_relaxed), phase, g_record.load(std::memory_order_relaxed));
        if (rsrc_ && phase != kRenderIdle && phase != kRenderWait) {
            const std::int64_t s0 = steady_ns();
            const std::uint32_t rpc = rsrc_();
            src_ns_.fetch_add(static_cast<std::uint64_t>(steady_ns() - s0), std::memory_order_relaxed);
            p_.render_sample(now_ms(), rpc);
        }
        ticks_.fetch_add(1, std::memory_order_relaxed);
    }
}

SamplerStats Sampler::stats() const {
    SamplerStats s;
    s.ticks = ticks_.load();
    s.missed = missed_.load();
    s.source_ns = src_ns_.load();
    s.no_pc = no_pc_.load();
    return s;
}

std::string Sampler::cost_line() const {
    const SamplerStats s = stats();
    const std::int64_t end = running_.load() ? steady_ns() : (t_stop_ns_ ? t_stop_ns_ : steady_ns());
    const double wall_ns = static_cast<double>(end - t0_ns_);
    char b[200];
    std::snprintf(b, sizeof b, "PROF_COST hz=%u ticks=%llu missed=%llu no_pc=%llu src_us_avg=%.1f stopped_pct=%.2f\n", p_.config().hz,
                  (unsigned long long)s.ticks, (unsigned long long)s.missed, (unsigned long long)s.no_pc,
                  s.ticks ? static_cast<double>(s.source_ns) / 1000.0 / static_cast<double>(s.ticks) : 0.0,
                  wall_ns > 0 ? 100.0 * static_cast<double>(s.source_ns) / wall_ns : 0.0);
    return b;
}

#if defined(__APPLE__)
PcSource make_host_pc_source(std::thread::native_handle_type target) {
    const mach_port_t port = pthread_mach_thread_np(target);
    if (port == MACH_PORT_NULL) return {};
    const std::uint64_t base = reinterpret_cast<std::uint64_t>(_dyld_get_image_header(0));
    return [port, base]() -> std::uint32_t {
        std::uint64_t pc = 0;
        if (thread_suspend(port) != KERN_SUCCESS) return 0;
#if defined(__aarch64__)
        arm_thread_state64_t st;
        mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &n) == KERN_SUCCESS)
            pc = arm_thread_state64_get_pc(st);
#elif defined(__x86_64__)
        x86_thread_state64_t st;
        mach_msg_type_number_t n = x86_THREAD_STATE64_COUNT;
        if (thread_get_state(port, x86_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &n) == KERN_SUCCESS) pc = st.__rip;
#endif
        thread_resume(port);
        return pc > base && pc - base < 0xFFFFFFFFull ? static_cast<std::uint32_t>(pc - base) : 0;
    };
}
#endif

}  // namespace ngb::prof
