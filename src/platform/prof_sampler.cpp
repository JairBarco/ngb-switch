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
        if (tick_) tick_(t, pc);
        const std::uint8_t gz = g_guest.load(std::memory_order_relaxed), rec = g_record.load(std::memory_order_relaxed);
        if (raw_)
            std::fprintf(raw_, "%lld %u %u %u %u %u %u %u %u %u %x\n", static_cast<long long>((t - t0_ns_) / 1000), gz, phase, rec,
                         g_aux[kAuxIoWorker].load(std::memory_order_relaxed), g_aux[kAuxPrefetch].load(std::memory_order_relaxed),
                         g_aux[kAuxCompile].load(std::memory_order_relaxed), g_aux[kAuxCompileUrgent].load(std::memory_order_relaxed),
                         g_guest_flips.load(std::memory_order_relaxed), g_presents.load(std::memory_order_relaxed), pc);
        if (slow_ > 1 && hold_) {
            auto cpu_phase = [](std::uint8_t p) {
                return p == kParse || p == kState || p == kVertex || p == kTexture || p == kRecord || p == kSubmit || p == kTexDecode;
            };
            const bool g_cpu = gz == kLifted || gz == kShim || gz == kPusher || gz == kSched || gz == kIsr || gz == kDpc || gz == kZpack || gz == kMmio;
            const unsigned mask = (g_cpu ? 1u : 0u) | (cpu_phase(phase) ? 2u : 0u) | (cpu_phase(rec) ? 4u : 0u);
            // Each of them ran since the last hold ended (or one period): stop it for (factor - 1) times that, so the
            // model holds whatever the sampling itself costs. Ticks are late while a thread is held; the trace's
            // sample weights are the gaps between its lines.
            const std::int64_t now = steady_ns();
            const std::int64_t ran = std::min<std::int64_t>(now - std::max(resumed_ns_, now - 2 * period), 2 * period);
            if (mask) {
                const std::int64_t h0 = steady_ns();
                hold_(mask, ran * static_cast<std::int64_t>(slow_ - 1));
                if (mask & 1u) etrace::g_model_hold_ns.fetch_add(steady_ns() - h0, std::memory_order_relaxed);
                resumed_ns_ = steady_ns();
                next = resumed_ns_ + period;
            }
        }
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

namespace {
std::atomic<mach_port_t> g_hold_port[3] = {};
void hold_thread_hook(int kind) {
    if (kind == 1 || kind == 2) g_hold_port[kind].store(pthread_mach_thread_np(pthread_self()), std::memory_order_release);
}
}  // namespace

std::function<void(unsigned, std::int64_t)> make_host_hold(std::thread::native_handle_type guest) {
    g_hold_port[0].store(pthread_mach_thread_np(guest), std::memory_order_release);
    g_thread_hook = &hold_thread_hook;
    return [](unsigned mask, std::int64_t ns) {
        mach_port_t held[3];
        int n = 0;
        for (int i = 0; i < 3; ++i) {
            const mach_port_t p = g_hold_port[i].load(std::memory_order_acquire);
            if ((mask >> i & 1u) && p != MACH_PORT_NULL && thread_suspend(p) == KERN_SUCCESS) held[n++] = p;
        }
        if (n) std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
        while (n) thread_resume(held[--n]);
    };
}
#endif

}  // namespace ngb::prof
