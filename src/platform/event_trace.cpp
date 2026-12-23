// SPDX-License-Identifier: GPL-3.0-or-later
// RC12 stall watchdog and the event-ring reader (stall_watch.hpp, event_trace.hpp, docs/perf/EVENT_TRACE.md).
#include "stall_watch.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <vector>

#include "prof_hooks.hpp"

namespace ngb::etrace {

namespace {

const char* const kCauseNames[kCauses] = {"execution", "scheduler_starvation", "guest_wait", "device_sync", "storage",
                                          "decode",    "upload",               "pipeline_creation", "present_wait", "unknown"};
const char* const kKindNames[kKinds] = {"none", "sched", "zone", "render", "aux", "dev_hold", "kernel_wait",
                                        "audio", "present", "guest_flip", "clock", "fifo", "mark", "reanchor", "wait_arm"};
const char* const kRoleNames[] = {"other", "guest", "pusher", "record", "io", "compile", "audio", "present"};
// sched::TraceKind (src/sched/trace.hpp), repeated here so the platform layer does not depend on the scheduler.
const char* const kSchedKinds[] = {"create", "switch", "ready", "block", "wake", "timer", "dpc",
                                   "isr",    "prio",   "exit",  "suspend", "resume", "apc"};
constexpr std::uint8_t kSchedSwitch = 1, kSchedIsr = 7;
const char* const kAuxNames[] = {"io_worker", "prefetch", "compile", "compile_urgent"};
// sched ObjType (src/sched/scheduler.cpp), 0xff = a delay (KeDelayExecution).
const char* obj_type_name(std::uint8_t t) {
    static const char* const n[] = {"free", "event", "semaphore", "mutant", "timer", "thread"};
    return t == 0xff ? "delay" : t < sizeof n / sizeof n[0] ? n[t] : "?";
}

const char* role_name(std::uint32_t r) { return r < sizeof kRoleNames / sizeof kRoleNames[0] ? kRoleNames[r] : "?"; }
const char* kind_name(std::uint8_t k) { return k < kKinds ? kKindNames[k] : "?"; }
std::string sub_name(std::uint8_t k, std::uint8_t sub) {
    switch (k) {
    case kSched: return sub < sizeof kSchedKinds / sizeof kSchedKinds[0] ? kSchedKinds[sub] : "?";
    case kZone: return prof::guest_name(sub);
    case kRender: return prof::render_name(sub);
    case kAuxWork: return sub < sizeof kAuxNames / sizeof kAuxNames[0] ? kAuxNames[sub] : "?";
    default: return std::to_string(sub);
    }
}

struct Ev {
    std::int64_t t;
    std::uint64_t w1, w2, w3;
    std::uint32_t role;
    std::uint8_t kind() const { return static_cast<std::uint8_t>(w2 & 0xff); }
    std::uint8_t sub() const { return static_cast<std::uint8_t>((w2 >> 8) & 0xff); }
    std::uint32_t a() const { return static_cast<std::uint32_t>(w2 >> 32); }
    std::uint32_t x() const { return static_cast<std::uint32_t>((w2 >> 16) & 0xffff); }
};

// Copies the events of one ring with from <= t <= to into out; returns the time of the oldest event still valid in the
// ring (INT64_MAX when empty), so a snapshot can say how far back it really reaches.
std::int64_t read_ring(const Ring& r, std::int64_t from, std::int64_t to, std::vector<Ev>& out) {
    const std::uint64_t head = r.head.load(std::memory_order_acquire);
    const std::uint64_t first = head > kRingCap ? head - kRingCap : 0;
    const std::uint32_t role = r.role.load(std::memory_order_relaxed);
    const std::size_t base = out.size();
    std::vector<std::uint64_t> idx;
    for (std::uint64_t i = first; i < head; ++i) {
        const std::atomic<std::uint64_t>* e = &r.w[(i & (kRingCap - 1)) * 4];
        Ev v{static_cast<std::int64_t>(e[0].load(std::memory_order_relaxed)), e[1].load(std::memory_order_relaxed),
             e[2].load(std::memory_order_relaxed), e[3].load(std::memory_order_relaxed), role};
        out.push_back(v);
        idx.push_back(i);
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    // The writer announced wpos before overwriting: slots below wpos - cap may have been rewritten while we copied.
    const std::uint64_t wpos = r.wpos.load(std::memory_order_relaxed);
    const std::uint64_t valid_from = wpos > kRingCap ? wpos - kRingCap : 0;
    std::int64_t oldest = INT64_MAX;
    std::size_t w = base;
    for (std::size_t k = base; k < out.size(); ++k) {
        if (idx[k - base] < valid_from) continue;
        oldest = std::min(oldest, out[k].t);
        if (out[k].t < from || out[k].t > to) continue;
        out[w++] = out[k];
    }
    out.resize(w);
    return oldest;
}

const char* state_of_zone(std::uint8_t z) {
    switch (z) {
    case prof::kLifted: case prof::kShim: case prof::kPusher: case prof::kIsr: case prof::kDpc: case prof::kZpack: return "RUNNING";
    case prof::kWaitVblank: case prof::kGameSpeed: return "SLEEPING";
    case prof::kSched: case prof::kGuestIdle: return "READY_NONE";
    default: return "BLOCKED";
    }
}

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char b[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

}  // namespace

std::vector<RawEvent> read_events(std::int64_t from, std::int64_t to) {
    std::vector<RawEvent> r;
    Pool* p = g_pool.load(std::memory_order_acquire);
    if (!p) return r;
    std::vector<Ev> ev;
    const unsigned used = std::min<unsigned>(p->used.load(std::memory_order_relaxed), kRings);
    for (unsigned i = 0; i < used; ++i) read_ring(p->rings[i], from, to, ev);
    r.reserve(ev.size());
    for (const Ev& v : ev) r.push_back({v.t, v.w1, v.w2, v.w3, v.role});
    return r;
}

const char* cause_name(int c) { return c >= 0 && c < kCauses ? kCauseNames[c] : "?"; }

Cause classify_tick(const Tick& t) {
    using namespace prof;
    if (t.dev_hold) return kDeviceSync;                  // the scheduler is holding guest time for a busy device
    const bool runs = t.guest == kLifted || t.guest == kShim || t.guest == kPusher || t.guest == kIsr || t.guest == kDpc ||
                      t.guest == kZpack || t.guest == kMmio;
    // Runnable but not on a core: the host scheduler (another thread, a system core, a priority inversion) took it.
    if (runs && t.oncpu_pct >= 0 && t.oncpu_pct < 25) return kSchedStarvation;
    if (t.sched_lat_ns > 20'000'000) return kSchedStarvation;   // a ready guest thread waited > 20 ms (guest time) to run
    // The renderer side that matters when the guest waits for it: the record thread when the split runs, else the
    // decoding thread.
    const std::uint8_t rp = t.record != kRenderIdle ? t.record : t.render;
    auto renderer = [&]() -> Cause {
        switch (rp) {
        case kPipeWait: return kPipeline;
        case kTexture: case kTexDecode: return kUpload;
        case kRenderWait: case kDrain: return kPresentWait;
        case kParse: case kState: case kVertex: case kRecord: case kSubmit: return kExecution;
        default: return kDeviceSync;   // the guest waits on the pusher/renderer, which shows no phase
        }
    };
    switch (t.guest) {
    case kIo: return kStorage;
    case kZpack: return kDecode;
    case kLifted: case kShim: case kPusher: case kIsr: case kDpc: return kExecution;
    case kMmio: case kHostLock: return kDeviceSync;   // spinning on a device register, or on the device lock
    case kWaitFlip: case kWaitRing: return renderer();
    // The vblank zone is the runtime's real-time pacer sleep (glue/vblank.cpp): our pacer holding the guest to the display
    // clock, not a guest wait.
    case kWaitVblank: return kPresentWait;
    case kWaitObject: case kGuestIdle: case kGameSpeed: case prof::kSched: return kGuestWait;
    default: return kUnknown;
    }
}

Tick sample_now(std::int64_t t_ns, std::uint32_t pc) {
    Tick k;
    k.t_ns = t_ns;
    k.pc = pc;
    k.guest = prof::g_guest.load(std::memory_order_relaxed);
    k.render = prof::g_render.load(std::memory_order_relaxed);
    k.record = prof::g_record.load(std::memory_order_relaxed);
    for (int i = 0; i < prof::kAuxKinds; ++i)
        if (prof::g_aux[i].load(std::memory_order_relaxed)) k.aux |= static_cast<std::uint8_t>(1u << i);
    k.dev_hold = g_dev_hold.load(std::memory_order_relaxed) != 0;
    k.flips = prof::g_guest_flips.load(std::memory_order_relaxed);
    k.presents = prof::g_presents.load(std::memory_order_relaxed);
    k.underruns = g_underruns.load(std::memory_order_relaxed);
    k.sched_lat_ns = g_sched_lat_max_ns.exchange(0, std::memory_order_relaxed);
    k.reanchors = g_reanchors.load(std::memory_order_relaxed);
    if (std::int64_t (*cpu)() = g_guest_cpu_ns.load(std::memory_order_acquire)) k.cpu_ns = cpu();
    k.model_hold_ns = g_model_hold_ns.load(std::memory_order_relaxed);
    k.render_queue = g_render_queue_depth.load(std::memory_order_relaxed);
    g_probe_users.fetch_add(1, std::memory_order_seq_cst);
    if (const Probes* p = g_probes.load(std::memory_order_seq_cst)) {
        k.have_pusher = true;
        if (p->progress) k.pusher_progress = p->progress(p->user);
        if (p->busy) k.pusher_busy = p->busy(p->user);
    }
    g_probe_users.fetch_sub(1, std::memory_order_seq_cst);
    return k;
}

// What the rings say about one stall window.
struct Watchdog::Detail {
    bool valid = false;
    std::int64_t coverage_ns = 0;     // how far before the trigger every ring still reached (min over rings)
    std::uint32_t guest_thread = 0;   // the last guest thread switched to
    std::uint32_t wait_ord = 0, wait_status = 0;
    std::int64_t wait_ns = 0;         // longest kernel wait
    std::uint32_t wait_owner = 0;     // the thread whose wake ended the longest block (0 = none seen)
    std::int64_t hold_ns = 0;
    std::uint64_t isrs = 0, io_spans = 0, decode_spans = 0, upload_spans = 0, audio_fill = UINT64_MAX;
    std::uint8_t gpu_wait = 0xff;     // render phase of the longest renderer wait span
    std::int64_t gpu_wait_ns = 0;
    std::uint32_t fifo_get = 0, fifo_put = 0;
    bool have_fifo = false;
    bool have_arm = false;            // the guest thread's last scheduler wait in the stall (kWaitArm)
    std::uint8_t arm_type = 0;
    std::uint32_t arm_slot = 0, arm_owner = 0;
    std::int64_t arm_req = -1, arm_deadline = -1;
    struct Agg { std::uint32_t role; std::uint8_t kind, sub; std::uint64_t n; std::int64_t total, max; };
    std::vector<Agg> spans;
    struct Top { std::uint32_t role; std::uint8_t kind, sub; std::int64_t at, dur; std::uint32_t a; std::uint64_t b; };
    std::vector<Top> top;
};

struct Watchdog::Episode {
    std::uint64_t n = 0;
    std::int64_t t0 = 0, t_detect = 0, t_last_hard = 0, t_end = 0;
    unsigned trig = 0;
    std::uint64_t counts[kCauses] = {};
    std::uint64_t zone[prof::kGuestStates] = {}, rend[prof::kRenderPhases] = {}, rec[prof::kRenderPhases] = {};
    std::uint32_t pcs[8] = {}, pcn[8] = {};
    std::int64_t lat_max = 0;
    std::uint32_t rq_max = 0;
    std::uint32_t flips0 = 0, presents0 = 0, flips = 0, presents = 0;
    std::uint64_t underruns0 = 0, underruns = 0;
    std::int64_t cpu_ns = 0, cpu_wall_ns = 0;   // guest CPU time and the wall time of the ticks that had it
    std::uint64_t offzone[prof::kGuestStates + 1] = {};   // zones of the off-CPU ticks (under 50 % on CPU); last = device hold
    std::uint64_t reanchors0 = 0, reanchors = 0;
    bool ends_in_reanchor = false;
    bool closed = false, collected = false, snap = false;
    Detail d;
};

struct Watchdog::State {
    bool armed = false, finished = false;
    std::int64_t last_flip = 0, last_present = 0, last_pusher = 0, last_reanchor = INT64_MIN;
    std::uint64_t reanchor_count = 0;
    std::uint32_t flips = 0, presents = 0;
    std::uint64_t pusher_prog = 0, underruns = 0;
    bool have_tick = false, paused = false;
    std::uint64_t since_present[kCauses] = {};
    std::vector<Tick> hist;            // recent ticks (circular)
    std::size_t hpos = 0;
    bool open = false;
    Episode cur;
    std::vector<Episode> pending;      // closed, waiting for their ring snapshot
    std::uint64_t stalls = 0, emitted = 0, suppressed = 0, snapshots = 0, misses = 0, underrun_events = 0, ticks = 0;
    std::uint64_t by_cause[kCauses] = {}, miss_by_cause[kCauses] = {};
    std::int64_t ms_by_cause[kCauses] = {};
    std::string out;
    std::size_t bytes = 0;
    bool capped = false;
    std::int64_t t_first = 0;
};

Watchdog::Watchdog(const WatchConfig& c) : cfg_(c), s_(new State) {
    s_->hist.resize(4096);
    char b[256];
    std::snprintf(b, sizeof b, "STALL_CFG v=1 stall_ms=%lld refresh_ms=%.2f merge_ms=%lld before_ms=%lld after_ms=%lld rings=%ux%u min_span_us=%lld\n",
                  static_cast<long long>(c.stall_ns / 1000000), c.refresh_ns / 1e6, static_cast<long long>(c.merge_ns / 1000000),
                  static_cast<long long>(c.before_ns / 1000000), static_cast<long long>(c.after_ns / 1000000), kRings, kRingCap,
                  static_cast<long long>(g_min_span_ns.load() / 1000));
    line(b);
}
Watchdog::~Watchdog() { delete s_; }

void Watchdog::line(const std::string& l) {   // lock held
    if (s_->bytes + l.size() > cfg_.max_bytes) {
        s_->capped = true;
        return;
    }
    s_->bytes += l.size();
    s_->out += l;
}

std::uint64_t Watchdog::stalls() const {
    std::lock_guard<std::mutex> g(mu_);
    return s_->stalls;
}
std::uint64_t Watchdog::by_cause(Cause c) const {
    std::lock_guard<std::mutex> g(mu_);
    return s_->by_cause[c];
}

void Watchdog::count_tick(Episode& e, const Tick& t) {
    ++e.counts[classify_tick(t)];
    if (t.guest < prof::kGuestStates) ++e.zone[t.guest];
    if (t.render < prof::kRenderPhases) ++e.rend[t.render];
    if (t.record < prof::kRenderPhases) ++e.rec[t.record];
    e.lat_max = std::max(e.lat_max, t.sched_lat_ns);
    e.rq_max = std::max(e.rq_max, t.render_queue);
    if (t.oncpu_pct >= 0) {
        e.cpu_wall_ns += 1;   // ticks with a CPU reading; the share is the mean of the per-tick shares
        e.cpu_ns += t.oncpu_pct;
        if (t.oncpu_pct < 50) {
            if (t.dev_hold) ++e.offzone[prof::kGuestStates];   // waiting in the scheduler's device hold (zone left as it was)
            else if (t.guest < prof::kGuestStates) ++e.offzone[t.guest];
        }
    }
    if (t.pc) {   // the most frequent pcs (64-byte granularity, as the profiler's pc64 key), space-saving counters
        const std::uint32_t k = t.pc & ~63u;
        int slot = -1, minj = 0;
        for (int j = 0; j < 8; ++j) {
            if (e.pcs[j] == k && e.pcn[j]) { slot = j; break; }
            if (e.pcn[j] < e.pcn[minj]) minj = j;
        }
        if (slot < 0) {
            slot = minj;
            e.pcs[slot] = k;
        }
        ++e.pcn[slot];
    }
}

void Watchdog::open(const Tick& t, unsigned trig, std::int64_t t0) {
    State& s = *s_;
    s.open = true;
    s.cur = Episode();
    Episode& e = s.cur;
    e.n = ++s.stalls;
    e.t0 = t0;
    e.t_detect = e.t_last_hard = t.t_ns;
    e.trig = trig;
    e.flips0 = s.flips;
    e.presents0 = s.presents;
    e.underruns0 = s.underruns;
    e.reanchors0 = s.reanchor_count;
    // The ticks between the start of the stall and its detection belong to it.
    const std::size_t n = s.hist.size();
    for (std::size_t i = 1; i <= std::min<std::size_t>(n, s.ticks); ++i) {
        const Tick& h = s.hist[(s.hpos + n - i) % n];
        if (h.t_ns < t0) break;
        count_tick(e, h);
    }
    event(kMark, 1, static_cast<std::uint32_t>(e.n), trig);
}

void Watchdog::collect(Episode& e, std::int64_t to_ns) {
    e.collected = true;
    Pool* p = g_pool.load(std::memory_order_acquire);
    if (!p) return;
    Detail& d = e.d;
    d.valid = true;
    const std::int64_t from = e.t_detect - cfg_.before_ns;
    std::vector<Ev> ev;
    ev.reserve(4096);
    std::int64_t reach = INT64_MIN;   // the guest thread's ring: the busiest one, and the one a stall is about
    const unsigned used = std::min<unsigned>(p->used.load(std::memory_order_relaxed), kRings);
    for (unsigned i = 0; i < used; ++i) {
        const std::int64_t oldest = read_ring(p->rings[i], from, to_ns, ev);
        if (oldest != INT64_MAX && p->rings[i].role.load(std::memory_order_relaxed) == kRoleGuest) reach = std::max(oldest, from);
    }
    d.coverage_ns = reach == INT64_MIN ? -1 : e.t_detect - reach;
    std::sort(ev.begin(), ev.end(), [](const Ev& x, const Ev& y) { return x.t < y.t; });
    const std::int64_t stall_end = e.closed ? e.t_end : to_ns;
    for (const Ev& v : ev) {
        const std::uint8_t k = v.kind();
        const bool in_stall = v.t >= e.t0 && v.t <= stall_end;   // the reductions below are over the stall, the window is for the snapshot
        const bool span = k == kZone || k == kRender || k == kAuxWork || k == kDevHold || k == kKernelWait;
        const std::int64_t dur = span ? static_cast<std::int64_t>(v.w1) : 0;
        if (k == kSched) {
            if (v.sub() == kSchedSwitch && v.a() && v.t <= e.t_detect + 1) d.guest_thread = v.a();   // 0 = the idle dispatcher
            if (in_stall && v.sub() == kSchedIsr) ++d.isrs;
            // wake of the guest thread that was running at the trigger: who signalled it (0 = a timer, DPC or ISR)
            if (in_stall && v.sub() == 4 && d.guest_thread && v.a() == d.guest_thread && !d.wait_owner) d.wait_owner = v.x() ? v.x() : 0xffff;
        }
        if (k == kWaitArm && v.t <= stall_end && (!d.guest_thread || v.a() == d.guest_thread)) {   // latest wins
            d.have_arm = true;
            d.arm_type = v.sub();
            d.arm_slot = static_cast<std::uint32_t>(v.w1 >> 48);
            d.arm_owner = v.x();
            const std::uint64_t req = v.w1 & 0xffffffffffffull;
            d.arm_req = req == 0xffffffffffffull ? -1 : static_cast<std::int64_t>(req);
            d.arm_deadline = static_cast<std::int64_t>(v.w3);
        }
        if (in_stall && k == kKernelWait && dur > d.wait_ns) {
            d.wait_ns = dur;
            d.wait_ord = v.a();
            d.wait_status = static_cast<std::uint32_t>(v.w3);
        }
        if (in_stall && k == kDevHold) d.hold_ns += dur;
        if (in_stall && k == kZone && v.sub() == prof::kIo) ++d.io_spans;
        if (in_stall && ((k == kZone && v.sub() == prof::kZpack) || (k == kAuxWork && v.sub() == prof::kAuxPrefetch))) ++d.decode_spans;
        if (in_stall && k == kRender && (v.sub() == prof::kTexture || v.sub() == prof::kTexDecode)) ++d.upload_spans;
        if (in_stall && k == kRender && (v.sub() == prof::kRenderWait || v.sub() == prof::kDrain || v.sub() == prof::kPipeWait) &&
            dur > d.gpu_wait_ns) {
            d.gpu_wait_ns = dur;
            d.gpu_wait = v.sub();
        }
        if (in_stall && k == kAudio) d.audio_fill = v.w3;
        if (span && dur > 0) {
            auto it = std::find_if(d.spans.begin(), d.spans.end(), [&](const Detail::Agg& a) {
                return a.role == v.role && a.kind == k && a.sub == v.sub();
            });
            if (it == d.spans.end()) d.spans.push_back({v.role, k, v.sub(), 1, dur, dur});
            else {
                ++it->n;
                it->total += dur;
                it->max = std::max(it->max, dur);
            }
            d.top.push_back({v.role, k, v.sub(), v.t - dur - e.t0, dur, v.a(), v.w3});
        }
    }
    std::sort(d.spans.begin(), d.spans.end(), [](const Detail::Agg& x, const Detail::Agg& y) { return x.total > y.total; });
    if (d.spans.size() > 16) d.spans.resize(16);
    std::sort(d.top.begin(), d.top.end(), [](const Detail::Top& x, const Detail::Top& y) { return x.dur > y.dur; });
    if (d.top.size() > 12) d.top.resize(12);
    g_probe_users.fetch_add(1, std::memory_order_seq_cst);
    if (const Probes* pr = g_probes.load(std::memory_order_seq_cst)) {
        if (pr->get && pr->put) {
            d.fifo_get = pr->get(pr->user);
            d.fifo_put = pr->put(pr->user);
            d.have_fifo = true;
            event(kFifo, 0, d.fifo_get, d.fifo_put);
        }
    }
    g_probe_users.fetch_sub(1, std::memory_order_seq_cst);
}

void Watchdog::close_and_emit(Episode& e) {   // lock held; e is closed and collected
    State& s = *s_;
    std::uint64_t total = 0;
    int best = 0;
    for (int c = 0; c < kCauses; ++c) {
        total += e.counts[c];
        if (c != kUnknown && e.counts[c] > e.counts[best]) best = c;
    }
    const double share = total ? static_cast<double>(e.counts[best]) / static_cast<double>(total) : 0;
    const int cause = (e.counts[best] && share >= cfg_.min_share) ? best : kUnknown;
    const std::int64_t dur = std::max<std::int64_t>(0, e.t_end - e.t0);
    ++s.by_cause[cause];
    s.ms_by_cause[cause] += dur / 1000000;
    if (s.emitted >= cfg_.max_events) {
        ++s.suppressed;
        return;
    }
    ++s.emitted;
    std::string mix;
    for (int c = 0; c < kCauses; ++c)
        if (e.counts[c]) mix += (mix.empty() ? "" : ",") + std::string(kCauseNames[c]) + ":" +
                                std::to_string(total ? (e.counts[c] * 100 + total / 2) / total : 0);
    auto argmax = [](const std::uint64_t* v, int n) { int b = 0; for (int i = 1; i < n; ++i) if (v[i] > v[b]) b = i; return b; };
    const int zone = argmax(e.zone, prof::kGuestStates), rend = argmax(e.rend, prof::kRenderPhases), rec = argmax(e.rec, prof::kRenderPhases);
    int pcj = 0;
    for (int j = 1; j < 8; ++j) if (e.pcn[j] > e.pcn[pcj]) pcj = j;
    std::string trig;
    static const char* const kTrig[] = {"guest", "pusher", "present", "audio"};
    for (int b = 0; b < 4; ++b) if (e.trig & (1u << b)) trig += (trig.empty() ? "" : "+") + std::string(kTrig[b]);
    const Detail& d = e.d;
    const char* state = (e.lat_max > 20'000'000) ? "READY" : state_of_zone(static_cast<std::uint8_t>(zone));
    std::string l = fmt("STALL_EVENT n=%" PRIu64 " host_monotonic_ns=%lld t_s=%.3f dur_ms=%lld trigger=%s cause=%s share=%.2f mix=%s",
                        e.n, static_cast<long long>(e.t0), (e.t0 - s.t_first) / 1e9, static_cast<long long>(dur / 1000000), trig.c_str(),
                        kCauseNames[cause], share, mix.empty() ? "none" : mix.c_str());
    l += fmt(" state=%s zone=%s render=%s record=%s guest_thread_id=%u guest_pc_or_runtime_symbol=0x%x pc_samples=%u", state,
             prof::guest_name(zone), prof::render_name(rend), prof::render_name(rec), d.guest_thread, e.pcs[pcj], e.pcn[pcj]);
    auto ns_or_inf = [](std::int64_t v) { return v < 0 ? std::string("inf") : std::to_string(v); };
    if (d.have_arm)   // owner: the mutant's owner when there is one, else who woke the thread
        l += fmt(" wait_object_type=%s wait_object_id=%u wait_owner_or_signaler=%u requested_timeout=%s computed_deadline=%s",
                 obj_type_name(d.arm_type), d.arm_slot, d.arm_owner ? d.arm_owner : d.wait_owner, ns_or_inf(d.arm_req).c_str(),
                 ns_or_inf(d.arm_deadline).c_str());
    else
        l += fmt(" wait_object_type=none wait_object_id=na wait_owner_or_signaler=%u requested_timeout=na computed_deadline=na", d.wait_owner);
    if (d.wait_ns)
        l += fmt(" kernel_ordinal=%u actual_wait_ns=%lld completion_status=0x%08x", d.wait_ord, static_cast<long long>(d.wait_ns), d.wait_status);
    else
        l += " kernel_ordinal=na actual_wait_ns=0 completion_status=na";
    if (d.have_fifo) l += fmt(" fifo_get=0x%08x fifo_put=0x%08x", d.fifo_get, d.fifo_put);
    else l += " fifo_get=na fifo_put=na";
    l += fmt(" pusher_busy=%d pending_interrupts=%" PRIu64 " io_queue_depth=%" PRIu64 " decompression_queue_depth=%" PRIu64 " upload_queue_depth=%" PRIu64,
             (e.trig & 2) ? 1 : 0, d.isrs, d.io_spans, d.decode_spans, d.upload_spans);
    l += fmt(" gpu_wait_reason=%s renderer_queue_depth=%u", d.gpu_wait == 0xff ? "none" : prof::render_name(d.gpu_wait), e.rq_max);
    if (d.audio_fill != UINT64_MAX) l += fmt(" audio_ring_fill_frames=%" PRIu64, d.audio_fill);
    else l += " audio_ring_fill_frames=na";
    l += fmt(" audio_hardware_queue_depth=na scheduler_wake_latency_ns=%lld dev_hold_ms=%.1f flips=%u presents=%u underruns=%" PRIu64,
             static_cast<long long>(e.lat_max), d.hold_ns / 1e6, e.flips - e.flips0, e.presents - e.presents0, e.underruns - e.underruns0);
    const int offz = argmax(e.offzone, prof::kGuestStates + 1);
    if (e.cpu_wall_ns) l += fmt(" guest_oncpu_pct=%lld offcpu_zone=%s", static_cast<long long>(e.cpu_ns / e.cpu_wall_ns),
                                !e.offzone[offz] ? "none" : offz == prof::kGuestStates ? "dev_hold" : prof::guest_name(offz));
    else l += " guest_oncpu_pct=na offcpu_zone=na";
    l += fmt(" reanchors=%" PRIu64 " ends_in_reanchor=%d", e.reanchors - e.reanchors0, e.ends_in_reanchor ? 1 : 0);
    l += d.coverage_ns >= 0 ? fmt(" coverage_ms=%lld\n", static_cast<long long>(d.coverage_ns / 1000000)) : std::string(" coverage_ms=na\n");
    line(l);
    if (e.snap && d.valid) {
        for (const Detail::Agg& a : d.spans)
            line(fmt("STALL_SPANS n=%" PRIu64 " role=%s kind=%s sub=%s count=%" PRIu64 " total_ms=%.2f max_ms=%.2f\n", e.n, role_name(a.role),
                     kind_name(a.kind), sub_name(a.kind, a.sub).c_str(), a.n, a.total / 1e6, a.max / 1e6));
        int r = 0;
        for (const Detail::Top& t : d.top)
            line(fmt("STALL_TOP n=%" PRIu64 " r=%d role=%s kind=%s sub=%s at_ms=%.1f dur_ms=%.2f a=%u b=0x%" PRIx64 "\n", e.n, ++r,
                     role_name(t.role), kind_name(t.kind), sub_name(t.kind, t.sub).c_str(), t.at / 1e6, t.dur / 1e6, t.a, t.b));
    }
}

void Watchdog::feed(const Tick& in) {
    Tick t = in;
    std::lock_guard<std::mutex> g(mu_);
    State& s = *s_;
    if (s.finished) return;
    ++s.ticks;
    if (!s.have_tick) {
        s.have_tick = true;
        s.t_first = t.t_ns;
        s.last_flip = s.last_present = s.last_pusher = t.t_ns;
        s.flips = t.flips;
        s.presents = t.presents;
        s.pusher_prog = t.pusher_progress;
        s.underruns = t.underruns;
    }
    if (t.reanchors != s.reanchor_count) { s.reanchor_count = t.reanchors; s.last_reanchor = t.t_ns; }
    // On-CPU share over the last ~10 ticks (20 ms at 500 Hz), not one tick: a kernel may account a running thread's
    // time only when it is switched out.
    if (t.cpu_ns >= 0 && s.ticks > 10) {
        const Tick& old = s.hist[(s.hpos + s.hist.size() - 10) % s.hist.size()];
        const std::int64_t wall = (t.t_ns - old.t_ns) - (t.model_hold_ns - old.model_hold_ns);   // the CPU model's holds are not off-CPU
        if (old.cpu_ns >= 0 && wall > 0)
            t.oncpu_pct = static_cast<int>(std::min<std::int64_t>(100, std::max<std::int64_t>(0, (t.cpu_ns - old.cpu_ns) * 100 / wall)));
    }
    s.hist[s.hpos] = t;
    s.hpos = (s.hpos + 1) % s.hist.size();
    const Cause tc = classify_tick(t);
    ++s.since_present[tc];
    // Progress.
    if (t.flips != s.flips) { s.flips = t.flips; s.last_flip = t.t_ns; }
    if (t.presents != s.presents) {
        const std::int64_t iv = t.t_ns - s.last_present;
        if (s.armed && iv > 2 * cfg_.refresh_ns + 2'000'000 && iv <= cfg_.stall_ns) {   // a frame missed two refreshes
            ++s.misses;
            int b = 0;
            for (int c = 1; c < kCauses; ++c) if (s.since_present[c] > s.since_present[b]) b = c;
            ++s.miss_by_cause[b];
        }
        for (auto& c : s.since_present) c = 0;
        s.presents = t.presents;
        s.last_present = t.t_ns;
    }
    if (!t.pusher_busy || t.pusher_progress != s.pusher_prog) { s.pusher_prog = t.pusher_progress; s.last_pusher = t.t_ns; }
    const bool underrun = t.underruns != s.underruns;   // s.underruns is updated after a stall opens (its baseline)
    if (underrun) ++s.underrun_events;
    const bool paused = g_paused.load(std::memory_order_relaxed);
    if (paused || !s.armed) {   // not during boot or a pause: restart the clocks when detection (re)starts
        if (!paused && t.flips >= cfg_.arm_flips) s.armed = true;
        s.last_flip = s.last_present = s.last_pusher = t.t_ns;
    }
    unsigned hard = 0;
    std::int64_t t0 = t.t_ns;
    if (s.armed && !paused) {
        if (t.t_ns - s.last_flip > cfg_.stall_ns) { hard |= 1; t0 = std::min(t0, s.last_flip); }
        if (t.have_pusher && t.pusher_busy && t.t_ns - s.last_pusher > cfg_.stall_ns) { hard |= 2; t0 = std::min(t0, s.last_pusher); }
        // A present counter that has not moved for present_live_ns is taken as gone (a mode that presents elsewhere, the
        // sync fallback): it stops tripping, so it cannot hold one stall open for the rest of the run. A real freeze
        // that long also stops the guest's flips, which still trip.
        const std::int64_t since_present = t.t_ns - s.last_present;
        if (since_present > cfg_.stall_ns && since_present <= cfg_.present_live_ns) { hard |= 4; t0 = std::min(t0, s.last_present); }
        if (underrun) hard |= 8;
    }
    if (hard) {
        if (!s.open) open(t, hard, t0);
        else {
            s.cur.trig |= hard;
            s.cur.t_last_hard = t.t_ns;
            count_tick(s.cur, t);
        }
    } else if (s.open) {
        if (t.t_ns - s.cur.t_last_hard > cfg_.merge_ns) {
            s.cur.closed = true;
            s.cur.t_end = s.cur.t_last_hard;
            s.cur.flips = t.flips;
            s.cur.presents = t.presents;
            s.cur.underruns = t.underruns;
            s.cur.reanchors = s.reanchor_count;
            s.cur.ends_in_reanchor = s.last_reanchor >= s.cur.t_end - 50'000'000;
            event(kMark, 2, static_cast<std::uint32_t>(s.cur.n), 0);
            if (s.pending.size() < 8) s.pending.push_back(s.cur);
            else { s.cur.collected = true; close_and_emit(s.cur); }
            s.open = false;
        }
    }
    s.underruns = t.underruns;
    // Ring snapshots: after_ns past each trigger, once.
    auto want_snap = [&]() {
        if (s.snapshots >= cfg_.max_snapshots) return false;
        ++s.snapshots;
        return true;
    };
    if (s.open && !s.cur.collected && t.t_ns >= s.cur.t_detect + cfg_.after_ns) {
        s.cur.snap = want_snap();
        collect(s.cur, t.t_ns);
    }
    for (std::size_t i = 0; i < s.pending.size();) {
        Episode& e = s.pending[i];
        if (!e.collected && t.t_ns >= e.t_detect + cfg_.after_ns) {
            e.snap = want_snap();
            collect(e, t.t_ns);
        }
        if (e.collected) {
            close_and_emit(e);
            s.pending.erase(s.pending.begin() + static_cast<std::ptrdiff_t>(i));
        } else ++i;
    }
}

std::string Watchdog::take_output() {
    std::lock_guard<std::mutex> g(mu_);
    std::string o;
    o.swap(s_->out);
    return o;
}

void Watchdog::finish(std::int64_t now_ns) {
    std::lock_guard<std::mutex> g(mu_);
    State& s = *s_;
    if (s.finished) return;
    if (s.open) {
        s.cur.closed = true;
        s.cur.t_end = s.cur.t_last_hard;
        s.cur.flips = s.flips;
        s.cur.presents = s.presents;
        s.cur.underruns = s.underruns;
        s.cur.reanchors = s.reanchor_count;
        s.cur.ends_in_reanchor = s.last_reanchor >= s.cur.t_end - 50'000'000;
        s.pending.push_back(s.cur);
        s.open = false;
    }
    for (Episode& e : s.pending) {
        if (!e.collected) {
            e.snap = s.snapshots < cfg_.max_snapshots;
            if (e.snap) ++s.snapshots;
            collect(e, now_ns);
        }
        close_and_emit(e);
    }
    s.pending.clear();
    s.finished = true;
    std::string bc, mc, ms;
    for (int c = 0; c < kCauses; ++c) {
        if (s.by_cause[c]) bc += (bc.empty() ? "" : ",") + std::string(kCauseNames[c]) + ":" + std::to_string(s.by_cause[c]);
        if (s.ms_by_cause[c]) ms += (ms.empty() ? "" : ",") + std::string(kCauseNames[c]) + ":" + std::to_string(s.ms_by_cause[c]);
        if (s.miss_by_cause[c]) mc += (mc.empty() ? "" : ",") + std::string(kCauseNames[c]) + ":" + std::to_string(s.miss_by_cause[c]);
    }
    Pool* p = g_pool.load(std::memory_order_acquire);
    // STALL_SUM always fits: it bypasses the byte cap.
    s.out += fmt("STALL_SUM stalls=%" PRIu64 " emitted=%" PRIu64 " suppressed=%" PRIu64 " by_cause=%s ms_by_cause=%s present_misses=%" PRIu64
                 " miss_by_cause=%s underruns=%" PRIu64 " snapshots=%" PRIu64 " dropped_events=%" PRIu64 " ticks=%" PRIu64 " reanchors=%" PRIu64 " capped=%d\n",
                 s.stalls, s.emitted, s.suppressed, bc.empty() ? "none" : bc.c_str(), ms.empty() ? "none" : ms.c_str(), s.misses,
                 mc.empty() ? "none" : mc.c_str(), s.underrun_events, s.snapshots, p ? p->dropped.load() : 0, s.ticks, s.reanchor_count, s.capped ? 1 : 0);
}

}  // namespace ngb::etrace
