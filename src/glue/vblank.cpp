// SPDX-License-Identifier: GPL-3.0-or-later
#include "vblank.hpp"

#include <chrono>
#include <mutex>
#include <thread>

namespace ngb::glue {

namespace {
std::mutex g_hooks_mu;
VblankHooks g_hooks;
std::atomic<bool> g_hooks_set{false};
struct ClockAtomics {
    std::atomic<uint64_t> count{0}, reanchors{0};
    std::atomic<int64_t> last_wall{-1}, next_wall{-1}, period{16'666'667}, waited{0};
} g_clock;

int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void sleep_for_ns(int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }
}  // namespace

int64_t RealtimeAnchor::wait_ns(int64_t guest_ns, int64_t wall_ns) {
    if (!anchored_) {
        offset_ = wall_ns - guest_ns;
        anchored_ = true;
        return 0;
    }
    const int64_t due = offset_ + guest_ns;
    if (due >= wall_ns) return due - wall_ns;
    if (wall_ns - due > max_lag_) {  // behind real time: run late from here on, never catch up in a burst
        offset_ = wall_ns - guest_ns;
        ++reanchors_;
    }
    return 0;
}

void set_vblank_hooks(const VblankHooks& h) {
    std::lock_guard<std::mutex> g(g_hooks_mu);
    g_hooks = h;
    g_hooks_set.store(h.realtime || h.before, std::memory_order_release);
}

VblankHooks vblank_hooks() {
    std::lock_guard<std::mutex> g(g_hooks_mu);
    return g_hooks;
}

VblankClock vblank_clock() {
    VblankClock c;
    c.count = g_clock.count.load(std::memory_order_acquire);
    c.last_wall_ns = g_clock.last_wall.load(std::memory_order_relaxed);
    c.next_wall_ns = g_clock.next_wall.load(std::memory_order_relaxed);
    c.period_ns = g_clock.period.load(std::memory_order_relaxed);
    c.reanchors = g_clock.reanchors.load(std::memory_order_relaxed);
    c.waited_ns = g_clock.waited.load(std::memory_order_relaxed);
    return c;
}

VblankSource::VblankSource(sched::Scheduler& s, dev::Nv2a& gpu, const VblankConfig& cfg) : s_(s), gpu_(gpu), cfg_(cfg) {
    if (!cfg_.rate_num) cfg_.rate_num = 60;
    if (!cfg_.rate_den) cfg_.rate_den = 1;
}

VblankSource::~VblankSource() { stop(); }

int64_t VblankSource::due_ns(uint64_t k) const {
    // k * 1e9 * den / num without overflow for any realistic run (k < 2^63 / 1e9 / den: 292 years at 60 Hz, den 1).
    return t0_ + static_cast<int64_t>(k * 1'000'000'000ull * cfg_.rate_den / cfg_.rate_num);
}

bool VblankSource::start() {
    stop();
    if (s_.create_timer(false, &timer_) != NGB_STATUS_SUCCESS) {
        timer_ = 0;
        return false;
    }
    t0_ = s_.now_ns();
    next_ = 1;
    anchor_.reset();
    g_clock.period.store(static_cast<int64_t>(1'000'000'000ull * cfg_.rate_den / cfg_.rate_num), std::memory_order_relaxed);
    arm();
    return true;
}

void VblankSource::stop() {
    if (!timer_) return;
    s_.cancel_timer(timer_, nullptr);
    s_.close(timer_);
    timer_ = 0;
}

void VblankSource::arm() {
    const int64_t now = s_.now_ns(), due = due_ns(next_);
    // A device timer: the vblank is hardware, its line rises whatever the guest's IRQL (only its ISR is masked).
    s_.set_device_timer_ns(timer_, due > now ? due - now : 0, 0, &VblankSource::fired, this);
}

void VblankSource::fired(void* self) { static_cast<VblankSource*>(self)->on_fire(); }

void VblankSource::on_fire() {
    if (!timer_) return;  // stopped after this expiry was queued
    const int64_t now = s_.now_ns();
    int64_t wall = -1;
    if (g_hooks_set.load(std::memory_order_acquire)) {
        VblankHooks h;
        {
            std::lock_guard<std::mutex> g(g_hooks_mu);
            h = g_hooks;
        }
        int64_t (*wall_now)() = h.wall_now_ns ? h.wall_now_ns : &steady_ns;
        if (h.realtime) {
            // Wait until the wall clock reaches this vblank's guest time (guest ahead of real time), in short steps so
            // a long wait stays responsive. The guest's own clock is not touched.
            const uint64_t before = anchor_.reanchors();
            int64_t w = anchor_.wait_ns(now, wall_now());
            if (w > 0) {
                g_clock.waited.fetch_add(w, std::memory_order_relaxed);
                (h.sleep_ns ? h.sleep_ns : &sleep_for_ns)(w);
            }
            if (anchor_.reanchors() != before) g_clock.reanchors.fetch_add(1, std::memory_order_relaxed);
        }
        if (h.before) h.before(h.user);  // the pad is sampled here: the latest point before the guest's frame
        wall = wall_now();
        g_clock.next_wall.store(h.realtime ? anchor_.wall_for(due_ns(next_ + 1)) : -1, std::memory_order_relaxed);
    }
    ++count_;
    last_ns_ = now;
    g_clock.last_wall.store(wall, std::memory_order_relaxed);
    g_clock.count.store(count_, std::memory_order_release);
    gpu_.raise_vblank();  // PCRTC vblank pending; the line goes to SchedAdapter::set_line (posted, ISR this pass)
    if (hook_) hook_(hook_user_);
    ++next_;
    while (due_ns(next_) <= now) {  // the clock jumped over whole periods: do not queue a burst
        ++skipped_;
        ++next_;
    }
    arm();
}

}  // namespace ngb::glue
