// SPDX-License-Identifier: GPL-3.0-or-later
// RC12 event trace and stall watchdog (docs/perf/EVENT_TRACE.md): nothing recorded while off, per-thread rings that
// wrap without torn events under concurrent readers (run under TSan too), the tick classifier, and synthetic stalls
// through the watchdog: device hold, storage, a mixed stall that stays unknown, short frame misses that are only
// counted, an audio underrun, output bounds. Synthetic counters only.
#include <atomic>
#include <cstring>
#include <sstream>
#include <thread>
#include <vector>

#include "check.hpp"
#include "prof_hooks.hpp"
#include "stall_watch.hpp"

using namespace ngb::etrace;
namespace prof = ngb::prof;

namespace {
std::vector<std::string> lines(const std::string& s) {
    std::vector<std::string> v;
    std::istringstream in(s);
    for (std::string l; std::getline(in, l);) v.push_back(l);
    return v;
}
std::vector<std::string> with_prefix(const std::string& s, const char* p) {
    std::vector<std::string> o;
    for (const auto& l : lines(s)) if (l.rfind(p, 0) == 0) o.push_back(l);
    return o;
}
bool has(const std::string& l, const char* f) { return l.find(f) != std::string::npos; }

// A synthetic run: 2 ms ticks; flips and presents every 16 ms unless the caller's function says otherwise.
struct Sim {
    Watchdog w;
    std::int64_t t;
    Tick k;
    explicit Sim(const WatchConfig& c = WatchConfig()) : w(c), t(now_ns()) {}
    // Runs ms milliseconds; frames = present/flip every 16 ms; set() shapes each tick.
    template <class F> void run(int ms, bool frames, F set) {
        for (int i = 0; i < ms / 2; ++i) {
            t += 2'000'000;
            k.t_ns = t;
            k.guest = prof::kLifted;
            k.render = k.record = prof::kRenderIdle;
            k.dev_hold = false;
            k.sched_lat_ns = 0;
            if (frames && i % 8 == 0) { ++k.flips; ++k.presents; }
            set(k, i);
            w.feed(k);
        }
    }
    void play(int ms) { run(ms, true, [](Tick&, int) {}); }
};
}  // namespace

TEST(off_records_nothing) {
    CHECK(!on());
    CHECK(g_pool.load() == nullptr);
    event(kPresent, 0, 1, 0);
    CHECK(span_begin() == 0);
    { HoldScope h; }
    CHECK(g_dev_hold.load() == 0);
    { prof::GuestScope z(prof::kIo); prof::RenderScope r(prof::kParse); prof::AuxScope a(prof::kAuxCompile); }
    CHECK(t_ring == nullptr);           // no ring claimed while off
    CHECK(read_events(0, INT64_MAX).empty());
}

TEST(spans_and_events_on_one_ring) {
    CHECK(enable());
    const std::int64_t t0 = now_ns();
    g_min_span_ns.store(0);
    event(kPresent, 0, 7, 0);
    {
        prof::GuestScope z(prof::kIo);
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    { HoldScope h; CHECK(g_dev_hold.load() == 1); }
    CHECK(g_dev_hold.load() == 0);
    g_min_span_ns.store(100'000);
    { prof::RenderScope r(prof::kParse); }   // shorter than the minimum: not recorded
    const auto ev = read_events(t0, INT64_MAX);
    unsigned present = 0, io = 0, hold = 0, parse = 0;
    for (const RawEvent& e : ev) {
        const unsigned k = e.w2 & 0xff, sub = (e.w2 >> 8) & 0xff;
        if (k == kPresent && (e.w2 >> 32) == 7) ++present;
        if (k == kZone && sub == prof::kIo && e.w1 >= 200'000) ++io;
        if (k == kDevHold) ++hold;
        if (k == kRender && sub == prof::kParse) ++parse;
    }
    CHECK(present == 1);
    CHECK(io == 1);
    CHECK(hold == 1);
    CHECK(parse == 0);
    disable();
}

// Writers wrap their rings many times while a reader copies: every event the reader keeps must be whole (w3 is a
// function of the other words).
TEST(rings_wrap_without_torn_events) {
    CHECK(enable());
    std::atomic<bool> go{false}, stop{false};
    std::vector<std::thread> th;
    for (int w = 0; w < 4; ++w)
        th.emplace_back([&, w] {
            while (!go.load()) std::this_thread::yield();
            for (std::uint32_t i = 0; i < 3 * kRingCap; ++i) {
                const std::uint64_t aux = (std::uint64_t(w) << 40) | i;
                event(kClock, static_cast<std::uint8_t>(w), i, aux * 2654435761u, aux);
            }
        });
    std::uint64_t seen = 0, bad = 0;
    std::thread reader([&] {
        while (!stop.load()) {
            for (const RawEvent& e : read_events(0, INT64_MAX)) {
                if ((e.w2 & 0xff) != kClock) continue;
                ++seen;
                if (e.w3 != e.w1 * 2654435761u || (e.w2 >> 32) != (e.w1 & 0xffffffffu)) ++bad;
            }
        }
    });
    go = true;
    for (auto& t : th) t.join();
    stop = true;
    reader.join();
    CHECK(bad == 0);
    CHECK(seen > 0);
    // After the writers stop, each ring holds exactly its last kRingCap events.
    unsigned last = 0;
    for (const RawEvent& e : read_events(0, INT64_MAX))
        if ((e.w2 & 0xff) == kClock && (e.w1 & 0xffffffffu) >= 2 * kRingCap) ++last;
    CHECK(last == 4 * kRingCap);
    disable();
}

TEST(classify_tick_table) {
    Tick t;
    t.guest = prof::kLifted;
    CHECK(classify_tick(t) == kExecution);
    t.guest = prof::kIo;
    CHECK(classify_tick(t) == kStorage);
    t.guest = prof::kZpack;
    CHECK(classify_tick(t) == kDecode);
    t.guest = prof::kWaitVblank;   // the runtime's pacer sleep
    CHECK(classify_tick(t) == kPresentWait);
    t.dev_hold = true;   // the hold wins over the zone the scheduler left
    CHECK(classify_tick(t) == kDeviceSync);
    t.dev_hold = false;
    t.guest = prof::kWaitFlip;
    t.render = prof::kPipeWait;
    CHECK(classify_tick(t) == kPipeline);
    t.render = prof::kTexture;
    CHECK(classify_tick(t) == kUpload);
    t.render = prof::kRenderWait;
    CHECK(classify_tick(t) == kPresentWait);
    t.record = prof::kPipeWait;   // the record thread, when busy, is what the guest waits on
    CHECK(classify_tick(t) == kPipeline);
    t.record = prof::kRenderIdle;
    t.render = prof::kRenderIdle;
    CHECK(classify_tick(t) == kDeviceSync);
    t.guest = prof::kShim;
    t.sched_lat_ns = 30'000'000;
    CHECK(classify_tick(t) == kSchedStarvation);
    t.sched_lat_ns = 0;
    t.guest = prof::kMmio;
    CHECK(classify_tick(t) == kDeviceSync);
    t.guest = prof::kHostLock;
    CHECK(classify_tick(t) == kDeviceSync);
    t.guest = prof::kLifted;
    t.oncpu_pct = 10;   // runnable but off the core
    CHECK(classify_tick(t) == kSchedStarvation);
    t.oncpu_pct = 90;
    CHECK(classify_tick(t) == kExecution);
    t.guest = prof::kWaitObject;
    t.oncpu_pct = 0;    // off-CPU in a wait is the wait
    CHECK(classify_tick(t) == kGuestWait);
    t.oncpu_pct = -1;
    t.guest = 200;
    CHECK(classify_tick(t) == kUnknown);
}

TEST(device_hold_stall_is_device_sync) {
    CHECK(enable());
    Sim s;
    s.play(2000);
    s.run(500, false, [](Tick& k, int i) { k.guest = prof::kSched; k.dev_hold = (i % 4) != 0; });   // 75 % holds
    s.play(3000);
    s.w.finish(s.t);
    const auto ev = with_prefix(s.w.take_output(), "STALL_EVENT");
    CHECK(ev.size() == 1);
    if (!ev.empty()) {
        CHECK(has(ev[0], " cause=device_sync "));
        CHECK(has(ev[0], "trigger=guest+present"));
        CHECK(has(ev[0], " zone=sched "));
        CHECK(has(ev[0], "guest_pc_or_runtime_symbol=0x"));
    }
    CHECK(s.w.by_cause(kDeviceSync) == 1);
    disable();
}

TEST(pacer_sleep_stall_is_present_wait_not_device_sync) {
    Sim s;
    s.play(2000);
    s.run(400, false, [](Tick& k, int) { k.guest = prof::kWaitVblank; });
    s.play(1000);
    s.w.finish(s.t);
    const auto ev = with_prefix(s.w.take_output(), "STALL_EVENT");
    CHECK(ev.size() == 1 && has(ev[0], " cause=present_wait ") && has(ev[0], " state=SLEEPING "));
}

TEST(storage_stall_and_pc) {
    Sim s;
    s.play(2000);
    s.run(300, false, [](Tick& k, int) { k.guest = prof::kIo; k.pc = 0x123456; });
    s.play(1000);
    s.w.finish(s.t);
    const auto ev = with_prefix(s.w.take_output(), "STALL_EVENT");
    CHECK(ev.size() == 1 && has(ev[0], " cause=storage ") && has(ev[0], "guest_pc_or_runtime_symbol=0x123440"));
}

TEST(mixed_stall_stays_unknown) {
    Sim s;
    s.play(2000);
    s.run(600, false, [](Tick& k, int i) {
        k.guest = i % 3 == 0 ? prof::kIo : i % 3 == 1 ? prof::kZpack : prof::kWaitObject;
    });
    s.play(1000);
    s.w.finish(s.t);
    const auto out = s.w.take_output();
    const auto ev = with_prefix(out, "STALL_EVENT");
    CHECK(ev.size() == 1 && has(ev[0], " cause=unknown ") && has(ev[0], "guest_wait:32") && has(ev[0], "storage:32") && has(ev[0], "decode:32"));
    CHECK(has(out, "by_cause=unknown:1"));
}

TEST(short_misses_are_counted_not_stalls) {
    Sim s;
    s.play(2000);
    // 30 fps with every other frame three refreshes late: 50 ms intervals, never 100 ms.
    s.run(2000, false, [](Tick& k, int i) {
        if (i % 25 == 0) { ++k.flips; ++k.presents; }
        k.guest = prof::kWaitFlip;
        k.render = prof::kRenderWait;
    });
    s.w.finish(s.t);
    const auto out = s.w.take_output();
    CHECK(with_prefix(out, "STALL_EVENT").empty());
    CHECK(has(out, "present_misses=39") || has(out, "present_misses=40"));
    CHECK(has(out, "miss_by_cause=present_wait:"));
}

TEST(audio_underrun_triggers) {
    Sim s;
    s.play(2000);
    s.run(10, true, [](Tick& k, int i) { if (i == 2) ++k.underruns; });
    s.play(1000);
    s.w.finish(s.t);
    const auto ev = with_prefix(s.w.take_output(), "STALL_EVENT");
    CHECK(ev.size() == 1 && has(ev[0], "trigger=audio") && has(ev[0], " underruns="));
}

TEST(no_detection_before_armed_or_while_paused) {
    Sim s;
    s.run(1000, false, [](Tick&, int) {});    // boot: no flips yet
    s.play(2000);
    g_paused.store(true);
    s.run(1000, false, [](Tick&, int) {});
    g_paused.store(false);
    s.play(500);
    s.w.finish(s.t);
    CHECK(with_prefix(s.w.take_output(), "STALL_EVENT").empty());
    CHECK(s.w.stalls() == 0);
}

TEST(snapshot_reads_the_rings) {
    CHECK(enable());
    g_min_span_ns.store(0);
    Sim s;
    // The synthetic clock reaches "now" 50 ms before the stall, so events written at now fall inside it.
    const std::int64_t wt = now_ns();
    s.t = wt - 6'050'000'000;
    s.play(6000);
    // A 5 ms kernel wait (ordinal 0x63, STATUS_TIMEOUT) and 3 ms of device hold.
    put(wt, 5'000'000, pack(kKernelWait, 0, 0x63), 0x102);
    put(wt + 1, 3'000'000, pack(kDevHold, 0, 0), 0);
    // The scheduler wait behind it: a semaphore (type 2) in slot 7, owner 0, 16 ms requested, deadline at guest 1 s.
    put(wt + 2, (std::uint64_t(16'000'000)) | (std::uint64_t(7) << 48), pack(kWaitArm, 2, 3), 1'000'000'000);
    g_render_queue_depth.store(0);
    s.run(400, false, [](Tick& k, int) { k.guest = prof::kWaitObject; });
    s.play(2500);
    s.w.finish(s.t);
    const auto out = s.w.take_output();
    const auto ev = with_prefix(out, "STALL_EVENT");
    CHECK(ev.size() == 1);
    if (!ev.empty()) {
        CHECK(has(ev[0], " cause=guest_wait "));
        CHECK(has(ev[0], "kernel_ordinal=99 "));
        CHECK(has(ev[0], "wait_object_type=semaphore wait_object_id=7 "));
        CHECK(has(ev[0], "requested_timeout=16000000 computed_deadline=1000000000 "));
        CHECK(has(ev[0], "renderer_queue_depth=0 "));
        CHECK(has(ev[0], "completion_status=0x00000102"));
        CHECK(has(ev[0], "actual_wait_ns=5000000"));
        CHECK(has(ev[0], "dev_hold_ms=3.0"));
    }
    CHECK(!with_prefix(out, "STALL_SPANS").empty());
    CHECK(!with_prefix(out, "STALL_TOP").empty());
    g_min_span_ns.store(100'000);
    disable();
}

// The rc11 chapter-card shape (console): ~220 ms episodes of guest time nobody accounts for, each ending in a pacer
// reanchor. Here: the guest thread sits in lifted code but gets 10 % of a core, then the anchor re-anchors.
TEST(offcpu_episode_ending_in_reanchor) {
    Sim s;
    std::int64_t cpu = 0;
    s.run(2000, true, [&](Tick& k, int) { cpu += 1'800'000; k.cpu_ns = cpu; });   // 90 % on CPU
    s.run(220, false, [&](Tick& k, int) { cpu += 200'000; k.cpu_ns = cpu; k.pc = 0x4000; });   // 10 %
    s.run(1000, true, [&](Tick& k, int i) {
        cpu += 1'800'000;
        k.cpu_ns = cpu;
        if (i == 0) ++k.reanchors;
    });
    s.w.finish(s.t);
    const auto out = s.w.take_output();
    const auto ev = with_prefix(out, "STALL_EVENT");
    CHECK(ev.size() == 1);
    if (!ev.empty()) {
        CHECK(has(ev[0], " cause=scheduler_starvation "));
        CHECK(has(ev[0], " offcpu_zone=lifted "));
        CHECK(has(ev[0], " reanchors=1 ends_in_reanchor=1 "));
        CHECK(has(ev[0], "guest_pc_or_runtime_symbol=0x4000"));
    }
    CHECK(has(out, " reanchors=1 "));
}

// Presents stop for good (no presenter in this mode) while the guest keeps flipping: one bounded stall, not one that
// stays open to the end of the run.
TEST(dead_present_counter_does_not_hold_a_stall_open) {
    Sim s;
    s.play(2000);
    s.run(20000, false, [](Tick& k, int i) { if (i % 8 == 0) ++k.flips; });
    s.w.finish(s.t);
    const auto ev = with_prefix(s.w.take_output(), "STALL_EVENT");
    CHECK(ev.size() == 1);
    if (!ev.empty()) CHECK(has(ev[0], "dur_ms=49") || has(ev[0], "dur_ms=50"));
}

TEST(output_is_bounded) {
    WatchConfig c;
    c.max_events = 3;
    c.max_snapshots = 1;
    Sim s(c);
    s.play(2000);
    for (int n = 0; n < 10; ++n) {
        s.run(200, false, [](Tick& k, int) { k.guest = prof::kIo; });
        s.play(1000);
    }
    s.w.finish(s.t);
    const auto out = s.w.take_output();
    CHECK(with_prefix(out, "STALL_EVENT").size() == 3);
    CHECK(has(out, "stalls=10 emitted=3 suppressed=7"));
    CHECK(with_prefix(out, "STALL_SUM").size() == 1);
    CHECK(with_prefix(out, "STALL_CFG").size() == 1);
}
