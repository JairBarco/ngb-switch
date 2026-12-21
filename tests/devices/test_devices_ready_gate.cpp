// SPDX-License-Identifier: GPL-3.0-or-later
// Ready gates (src/devices/ready_gate.hpp, docs/perf/BOOT_TIME.md section 11): the guest boot thread starts before the
// renderer and the audio engine are up and waits for them at the first push-buffer kick and the first audio frame.
// Covers the gate itself (never armed, opened late, failed, timed out, released by a quit) and the NV2A and APU models
// behind it: the guest blocks until the service is ready, the tap that arrives after set_ram() is attached and sees
// every method, and a failed or never-coming service releases the guest (no deadlock). Synthetic data only.
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../platform/check.hpp"
#include "apu.hpp"
#include "apu_voice_tap.hpp"
#include "nv2a.hpp"
#include "ready_gate.hpp"

using namespace ngb::dev;
using namespace ngb::dev::nv2a;
namespace gate = ngb::dev::gate;

namespace {

std::mutex g_log_mu;
std::vector<std::string> g_log;
void log_line(const char* l) {
    std::lock_guard<std::mutex> g(g_log_mu);
    g_log.push_back(l);
}
bool logged(const char* needle) {
    std::lock_guard<std::mutex> g(g_log_mu);
    for (const std::string& l : g_log)
        if (l.find(needle) != std::string::npos) return true;
    return false;
}
struct Fresh {   // every test starts from the never-armed state with a clean log
    Fresh() {
        gate::reset();
        gate::set_log(&log_line);
        std::lock_guard<std::mutex> g(g_log_mu);
        g_log.clear();
    }
    ~Fresh() {
        gate::reset();
        gate::set_log(nullptr);
        set_method_tap(nullptr);
        set_apu_voice_tap(nullptr);
    }
};
void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
bool wait_for(const std::atomic<bool>& f, int ms) {
    for (int i = 0; i < ms && !f.load(); ++i) sleep_ms(1);
    return f.load();
}

// A pushbuffer rig as in test_devices_pfifo.cpp, reduced to one object and a few methods.
constexpr uint32_t kRamht = 0x10000, kObj = 0x20000, kDmaPb = 0x30000, kPbPhys = 0x40000, kHandleKelvin = 0x97;
uint32_t hdr(uint32_t subch, uint32_t method, uint32_t count) { return (count << 18) | (subch << 13) | method; }

struct Rig {
    Nv2a n;
    MethodRecorder rec;
    std::vector<uint8_t> ram = std::vector<uint8_t>(1u << 20);
    uint32_t pb_end = 0;
    static uint8_t* map(void* u, uint32_t phys, uint32_t len) {
        auto* v = static_cast<std::vector<uint8_t>*>(u);
        return phys < v->size() && len <= v->size() - phys ? v->data() + phys : nullptr;
    }
    void w(uint32_t off, uint32_t v) { CHECK(Nv2a::mmio_write(&n, off, 4, v)); }
    void set32(uint32_t phys, uint32_t v) { std::memcpy(&ram[phys], &v, 4); }
    void push(uint32_t v) { set32(kPbPhys + pb_end, v); pb_end += 4; }
    Rig() {
        n.set_ram(RamView{&ram, &Rig::map}, uint32_t(ram.size()));
        n.set_method_sink(&rec);
        uint32_t h = 0;
        for (uint32_t x = kHandleKelvin; x; x >>= 11) h ^= x & 0x7FF;
        w(PFIFO_RAMHT, (kRamht >> 12) << 4);
        w(kPramin + kObj, kKelvin);
        w(kPramin + kRamht + h * 8, kHandleKelvin);
        w(kPramin + kRamht + h * 8 + 4, 0x80000000u | (1u << 16) | (kObj >> 4));
        w(kPramin + kDmaPb, 0x0000003D);
        w(kPramin + kDmaPb + 4, 0xFFFF);
        w(kPramin + kDmaPb + 8, kPbPhys & 0xFFFFF000u);
        w(PFIFO_CACHE1_DMA_INSTANCE, kDmaPb >> 4);
        w(USER_DMA_GET, 0);
        w(PGRAPH_CTX_CONTROL, PGRAPH_CTX_CONTROL_CHID_VALID);
        w(PGRAPH_CTX_USER, 0);
        w(PGRAPH_FIFO, PGRAPH_FIFO_ACCESS);
        w(PFIFO_CACHE1_PULL0, PULL0_ACCESS);
        w(PFIFO_CACHE1_DMA_PUSH, DMA_PUSH_ACCESS);
        w(PFIFO_CACHE1_PUSH0, PUSH0_ACCESS);
        // SET_OBJECT (kelvin), then two methods.
        push(hdr(0, M_SET_OBJECT, 1));
        push(kHandleKelvin);
        push(hdr(0, 0x0300, 2));
        push(0x11);
        push(0x22);
    }
    // No CHECK here: the guest thread calls it, and the harness counters are not atomic.
    bool kick() { return Nv2a::mmio_write(&n, USER_DMA_PUT, 4, pb_end); }
};

struct CountingTap final : MethodTap {
    std::atomic<Nv2a*> attached{nullptr};
    std::atomic<unsigned> n{0};
    void attach(Nv2a& m) override { attached.store(&m); }
    void method(const Nv2aMethod&) override { n.fetch_add(1); }
};

}  // namespace

TEST(a_gate_that_was_never_armed_costs_nothing_and_says_ready) {
    Fresh f;
    CHECK(gate::state(gate::Id::Gpu) == gate::State::Open);
    CHECK(gate::await(gate::Id::Gpu, "test"));
    CHECK(gate::await(gate::Id::Audio, "test"));
    CHECK(gate::waited_ms(gate::Id::Gpu) == 0);
    CHECK(!logged("WAIT"));
}

TEST(a_pending_gate_blocks_the_waiter_until_the_service_opens_it) {
    Fresh f;
    gate::arm(gate::Id::Gpu);
    std::atomic<bool> done{false}, ok{false};
    std::thread guest([&] { ok = gate::await(gate::Id::Gpu, "the test kick"); done = true; });
    sleep_ms(60);
    CHECK(!done.load());                 // the guest waits
    CHECK(gate::open(gate::Id::Gpu));    // the renderer is up
    CHECK(wait_for(done, 2000));
    guest.join();
    CHECK(ok.load());
    CHECK(gate::waited_ms(gate::Id::Gpu) >= 40);
    CHECK(logged("WAIT ready-gate gpu: guest blocked at the test kick"));
    CHECK(logged("released at the test kick") && logged(", ready"));
}

TEST(a_failed_service_releases_the_guest_at_once_and_the_wait_says_unavailable) {
    Fresh f;
    gate::arm(gate::Id::Audio);
    std::atomic<bool> done{false}, ok{true};
    std::thread guest([&] { ok = gate::await(gate::Id::Audio, "the first audio frame"); done = true; });
    sleep_ms(20);
    CHECK(!done.load());
    gate::fail(gate::Id::Audio);
    CHECK(wait_for(done, 500));
    guest.join();
    CHECK(!ok.load());
    CHECK(gate::state(gate::Id::Audio) == gate::State::Unavailable);
    CHECK(!gate::open(gate::Id::Audio));   // a service that arrives after the failure is told so
    CHECK(logged(", unavailable"));
    CHECK(gate::await(gate::Id::Audio, "again") == false);   // later calls return at once
}

TEST(a_service_that_never_comes_ends_the_wait_at_the_budget) {
    Fresh f;
    gate::set_budget_ms(40);
    gate::arm(gate::Id::Gpu);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(!gate::await(gate::Id::Gpu, "the test kick"));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms >= 40 && ms < 2000);
    CHECK(gate::state(gate::Id::Gpu) == gate::State::Unavailable);
    CHECK(!gate::open(gate::Id::Gpu));   // the late renderer must not be installed (main checks this)
    CHECK(logged("gave up at the test kick"));
}

TEST(a_held_gate_keeps_the_guest_waiting_past_the_budget_until_the_service_opens) {
    // rc10: the first-launch shader prewarm holds the gates; the guest must not give up and run without the renderer.
    Fresh f;
    gate::set_budget_ms(30);
    gate::arm(gate::Id::Gpu);
    gate::hold(true);
    std::atomic<int> got{-1};
    std::thread guest([&] { got.store(gate::await(gate::Id::Gpu, "the test kick") ? 1 : 0); });
    std::this_thread::sleep_for(std::chrono::milliseconds(120));   // four budgets
    CHECK(got.load() == -1);
    CHECK(gate::state(gate::Id::Gpu) == gate::State::Pending);
    gate::hold(false);
    CHECK(gate::open(gate::Id::Gpu));
    guest.join();
    CHECK(got.load() == 1);
    CHECK(!gate::held());
}

TEST(a_released_hold_restarts_the_budget_in_full) {
    Fresh f;
    gate::set_budget_ms(40);
    gate::arm(gate::Id::Gpu);
    gate::hold(true);
    std::thread unhold([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        gate::hold(false);
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(!gate::await(gate::Id::Gpu, "the test kick"));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    unhold.join();
    CHECK(ms >= 115 && ms < 2000);   // 80 ms held, then the whole 40 ms budget
    CHECK(gate::state(gate::Id::Gpu) == gate::State::Unavailable);
}

TEST(a_user_quit_releases_every_pending_gate) {
    Fresh f;
    gate::arm(gate::Id::Gpu);
    gate::arm(gate::Id::Audio);
    std::atomic<int> released{0};
    std::thread a([&] { gate::await(gate::Id::Gpu, "x"); ++released; });
    std::thread b([&] { gate::await(gate::Id::Audio, "y"); ++released; });
    sleep_ms(20);
    gate::release_all();
    for (int i = 0; i < 500 && released.load() < 2; ++i) sleep_ms(1);
    a.join();
    b.join();
    CHECK(released.load() == 2);
}

TEST(the_guest_blocks_at_the_first_kick_until_the_renderer_tap_is_installed_then_it_sees_every_method) {
    Fresh f;
    gate::arm(gate::Id::Gpu);
    Rig g;                    // the model has guest RAM, and no tap yet: the renderer is still starting
    CountingTap tap;
    std::atomic<bool> done{false}, kicked{false};
    std::thread guest([&] { kicked = g.kick(); done = true; });
    sleep_ms(60);
    CHECK(!done.load());                       // blocked at the kick, nothing parsed yet
    CHECK(g.rec.total() == 0);
    set_method_tap(&tap);                      // the renderer installs its tap ...
    CHECK(gate::open(gate::Id::Gpu));          // ... and opens the gate
    CHECK(wait_for(done, 2000));
    guest.join();
    CHECK(kicked.load());
    CHECK(tap.attached.load() == &g.n);        // late attach: the tap got the model
    CHECK(tap.n.load() == 3 && g.rec.total() == 3);
    CHECK(gate::waited_ms(gate::Id::Gpu) >= 40);
}

TEST(a_failed_renderer_start_releases_the_guest_and_it_runs_headless) {
    Fresh f;
    gate::arm(gate::Id::Gpu);
    Rig g;
    std::atomic<bool> done{false}, kicked{false};
    std::thread guest([&] { kicked = g.kick(); done = true; });
    sleep_ms(30);
    CHECK(!done.load());
    gate::fail(gate::Id::Gpu);                 // display or renderer init failed: console fallback path
    CHECK(wait_for(done, 2000));
    guest.join();
    CHECK(g.rec.total() == 3);                 // the model still parsed the buffer, with no tap
    CHECK(method_tap() == nullptr);
}

TEST(a_renderer_that_hangs_costs_the_guest_only_the_budget) {
    Fresh f;
    gate::set_budget_ms(50);
    gate::arm(gate::Id::Gpu);
    Rig g;
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(g.kick());
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms >= 50 && ms < 3000);
    CHECK(g.rec.total() == 3);
    CHECK(g.kick());                            // the gate is passed for good: a second kick does not wait again
    CHECK(gate::waited_ms(gate::Id::Gpu) < 3000);
}

TEST(a_gate_that_was_never_armed_leaves_the_nv2a_kick_path_unchanged) {
    Fresh f;
    CountingTap tap;
    set_method_tap(&tap);
    Rig g;                                      // tap before set_ram: attached the old way
    CHECK(tap.attached.load() == &g.n);
    CHECK(g.kick());
    CHECK(tap.n.load() == 3 && g.rec.total() == 3);
    CHECK(gate::waited_ms(gate::Id::Gpu) == 0 && !logged("WAIT"));
}

namespace {
struct CountingVoiceTap final : ApuVoiceTap {
    std::atomic<bool> attached{false};
    std::atomic<unsigned> frames{0};
    void attach(RamView) override { attached = true; }
    void frame_begin(int64_t) override { frames.fetch_add(1); }
    void voice(const ApuVoiceFrame&) override {}
    void frame_end() override {}
};
uint8_t g_apu_ram[1 << 16];
uint8_t* apu_map(void*, uint32_t pa, uint32_t len) { return pa < sizeof g_apu_ram && len <= sizeof g_apu_ram - pa ? g_apu_ram + pa : nullptr; }
void apu_ready(Apu& a) {
    a.reset();
    a.set_ram(RamView{nullptr, &apu_map});
    Apu::mmio_write(&a, Apu::kVpVAddr, 4, 0x1000);
    Apu::mmio_write(&a, Apu::kSeCtl, 4, 0x8);   // XCNTMODE on
    for (uint32_t top : {Apu::kTvl2d, Apu::kTvl3d, Apu::kTvlMp}) Apu::mmio_write(&a, top, 4, Apu::kNoVoice);
}
}  // namespace

TEST(the_first_audio_frame_waits_for_the_engine_then_attaches_the_voice_tap) {
    Fresh f;
    gate::arm(gate::Id::Audio);
    Apu a;
    apu_ready(a);                               // RAM attached, no voice tap yet
    CountingVoiceTap tap;
    std::atomic<bool> done{false};
    std::atomic<unsigned> ran{0};
    std::thread guest([&] { ran = a.vp_run(2); done = true; });
    sleep_ms(60);
    CHECK(!done.load());
    set_apu_voice_tap(&tap);
    CHECK(gate::open(gate::Id::Audio));
    CHECK(wait_for(done, 2000));
    guest.join();
    CHECK(ran.load() == 2);
    CHECK(tap.attached.load() && tap.frames.load() == 2);   // late attach, and the first frame already reports
    CHECK(gate::waited_ms(gate::Id::Audio) >= 40);
}

TEST(a_failed_audio_engine_does_not_hold_the_apu) {
    Fresh f;
    gate::arm(gate::Id::Audio);
    Apu a;
    apu_ready(a);
    std::atomic<bool> done{false};
    std::thread guest([&] { a.vp_run(3); done = true; });
    sleep_ms(20);
    gate::fail(gate::Id::Audio);
    CHECK(wait_for(done, 2000));
    guest.join();
    CHECK(a.vp_frames() == 3);                  // the voice processor ran, silently
}
