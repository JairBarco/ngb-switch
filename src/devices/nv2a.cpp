// SPDX-License-Identifier: GPL-3.0-or-later
#include "nv2a.hpp"
#include <cstdlib>

#include "ready_gate.hpp"
#include "../platform/prof_hooks.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <thread>

#include "mmio_fault.hpp"

namespace ngb::dev {

using namespace nv2a;

namespace {
// Most pushbuffer words one run consumes before returning to the guest (a guard against a jump cycle that never
// reaches put; the next register write resumes it).
constexpr uint64_t kMaxWordsPerRun = 1u << 22;
inline uint32_t ld32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }  // little-endian hosts
inline void st32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }
// Guest RAM words the device shares with the guest (semaphores): release stores and acquire loads (ADR 0033 section 4,
// R2). dma_word() guarantees a 4-byte aligned offset; the base is page aligned plus the adjust bits, so check the host
// pointer too and fall back to a plain copy for the odd unaligned object.
inline void st32_release(uint32_t* p, uint32_t v) {
    if (reinterpret_cast<uintptr_t>(p) & 3) st32(reinterpret_cast<uint8_t*>(p), v);
    else __atomic_store_n(p, v, __ATOMIC_RELEASE);
}
inline uint32_t ld32_acquire(const uint32_t* p) {
    if (reinterpret_cast<uintptr_t>(p) & 3) return ld32(reinterpret_cast<const uint8_t*>(p));
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
inline int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::atomic<MethodTap*> g_tap{nullptr};
// CPU time of the calling thread in ns (0 where the platform has no per-thread CPU clock).
uint64_t thread_cpu_ns() {
#ifdef CLOCK_THREAD_CPUTIME_ID
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
#endif
    return 0;
}
}  // namespace

PusherMode parse_pusher_mode(const char* s) {
    return s && std::strcmp(s, "async") == 0 ? PusherMode::Async : PusherMode::Sync;
}

bool parse_pusher_fast(const char* s) {
    constexpr bool kPusherFastDefault = true;  // one-line revert: set to false (NGB_PUSHER_FAST=0 also turns it off)
    return s && s[0] ? (s[0] == '1' && s[1] == '\0') : kPusherFastDefault;
}

const char* pusher_fast_diag(const char* s, char* buf, std::size_t cap) {
    if (!s || !s[0]) return "PUSHER_FAST on (default)";
    if (parse_pusher_fast(s)) return "PUSHER_FAST on (env)";
    std::snprintf(buf, cap, "PUSHER_FAST off (env NGB_PUSHER_FAST=%s)", s);
    return buf;
}

void set_method_tap(MethodTap* t) { g_tap.store(t, std::memory_order_release); }
MethodTap* method_tap() { return g_tap.load(std::memory_order_acquire); }

void Nv2a::set_ram(RamView r, uint32_t ram_size) {
    ram_ = r;
    ram_size_.store(ram_size, std::memory_order_relaxed);
    if (MethodTap* t = method_tap()) {
        attached_tap_.store(t, std::memory_order_release);
        t->attach(*this);
    }
}

// First push-buffer kick (ready gate Id::Gpu, ready_gate.hpp): the renderer may still be coming up on the presenter
// thread. Waits for it (bounded), then hands the tap the model if it was installed after set_ram(). Runs on the
// thread that writes the put pointer, outside the device lock.
void Nv2a::await_gpu_gate() {
    gate::await(gate::Id::Gpu, "the first push-buffer kick");
    if (MethodTap* t = method_tap()) {
        if (attached_tap_.exchange(t, std::memory_order_acq_rel) != t) t->attach(*this);
    }
    gpu_gate_passed_.store(true, std::memory_order_release);
}

uint8_t* Nv2a::dma_map(uint32_t inst, uint32_t offset, uint32_t len) const {
    // The render thread reads the DMA object under the RAMIN sequence, without the device lock (ADR 0041: a render
    // thread queued on the ticket lock and preempted by the pusher on the same core stalls the guest behind it). On a
    // race with a RAMIN write it retries; async then takes the lock (consistent read, ADR 0033 section 2); sync keeps
    // the unsynchronised read of before (the guest may hold the lock while PgraphTap::method waits for this thread).
    // NGB_PUSHER_DMA_LOCK=1 restores the reads of before (async: locked; sync: unsynchronised) for same-binary A/Bs.
    static const bool old_read = [] { const char* e = std::getenv("NGB_PUSHER_DMA_LOCK"); return e && e[0] == '1'; }();
    const bool async = async_.load(std::memory_order_acquire);
    if (!old_read) {
        // A RAMIN write is a few instructions on a thread that never blocks inside it, so a retry succeeds almost at
        // once. Async gives up after a few tries and takes the lock; sync keeps retrying (it must not take the lock).
        for (int tries = 0; async ? tries < 4 : tries < (1 << 20); ++tries) {
            Dma d;
            if (!dma_object_seq(inst, &d)) {
                if (tries >= 4) std::this_thread::yield();
                continue;
            }
            if (!d.ok || !ram_ || len == 0 || offset > d.limit || len - 1 > d.limit - offset) return nullptr;
            return ram_.map(ram_.user, d.base + offset, len);
        }
    }
    if (async) {
        SpinGuard g(mu_);
        return dma_map_l(inst, offset, len);
    }
    return dma_map_l(inst, offset, len);
}

bool Nv2a::dma_object_seq(uint32_t inst, Dma* out) const {
    // Seqlock reader: even sequence before, the three words by atomic loads, the same sequence after.
    if ((inst & 3) || inst + 12 > kRaminSize) {
        *out = Dma{};
        return true;   // out of range: dma_object() returns the same empty object
    }
    const uint32_t s0 = ramin_seq_.load(std::memory_order_acquire);
    if (s0 & 1) return false;
    const uint32_t* w = reinterpret_cast<const uint32_t*>(ramin_.get() + inst);
    const uint32_t flags = __atomic_load_n(w, __ATOMIC_RELAXED), limit = __atomic_load_n(w + 1, __ATOMIC_RELAXED),
                   frame = __atomic_load_n(w + 2, __ATOMIC_RELAXED);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (ramin_seq_.load(std::memory_order_relaxed) != s0) return false;
    out->base = ((frame & 0xFFFFF000u) | (flags >> 20)) & 0x07FFFFFFu;
    out->limit = limit;
    out->ok = true;
    return true;
}

uint8_t* Nv2a::dma_map_l(uint32_t inst, uint32_t offset, uint32_t len) const {
    const Dma d = dma_object(inst);
    if (!d.ok || !ram_ || len == 0 || offset > d.limit || len - 1 > d.limit - offset) return nullptr;
    return ram_.map(ram_.user, d.base + offset, len);
}

Nv2a::Nv2a() : ramin_(new uint8_t[kRaminSize]) { reset_l(); }

Nv2a::~Nv2a() { stop_pusher(); }

void Nv2a::reset() {
    SpinGuard g(mu_);
    reset_l();
}

void Nv2a::reset_l() {
    // Modelled registers reset to 0 except PMC_BOOT_0 (constant) and CACHE1_STATUS, which reads "empty" (an idle
    // FIFO; the console's power-on values are (U), xemu starts from zeroed state).
    pmc_en_ = pcrtc_intr_ = pcrtc_en_ = pcrtc_start_ = raster_ = 0;
    for (auto& r : pfb_) r.store(0, std::memory_order_relaxed);
    std::memset(pfifo_, 0, sizeof pfifo_);
    std::memset(pgraph_, 0, sizeof pgraph_);
    ctx_switch_subch_ = kNoCtxSubch;
    ramin_seq_.fetch_add(1, std::memory_order_relaxed);   // odd: readers retry (reset runs with no pusher)
    std::atomic_thread_fence(std::memory_order_release);
    std::memset(ramin_.get(), 0, kRaminSize);
    ramin_seq_.fetch_add(1, std::memory_order_release);
    fifo(PFIFO_CACHE1_STATUS) = CACHE1_STATUS_LOW_MARK;
    sem_dma_ = sem_offset_ = kelvin_sem_dma_ = 0;
    waiting_nop_ = waiting_ctx_ = waiting_flip_ = running_ = false;
    parked_ = false;
    run_total_ = 0;
    runnable_.store(false, std::memory_order_release);
    update_irq();
}

uint32_t Nv2a::pmc_pending() const {
    SpinGuard g(mu_);
    return pmc_pending_l();
}

uint32_t Nv2a::pmc_pending_l() const {
    // A block's PMC bit is set while it has an interrupt that is both pending and enabled (xemu nv2a_update_irq, (1)).
    uint32_t p = 0;
    if (fifo(PFIFO_INTR_0) & fifo(PFIFO_INTR_EN_0)) p |= PMC_INTR_PFIFO;
    if (gr(PGRAPH_INTR) & gr(PGRAPH_INTR_EN)) p |= PMC_INTR_PGRAPH;
    if (pcrtc_intr_ & pcrtc_en_) p |= PMC_INTR_PCRTC;
    return p;
}

void Nv2a::update_irq() {
    // Line asserted while some block is pending and PMC_INTR_EN_0 is non-zero (xemu: logical AND of the two words,
    // (1); envytools describes bit 0 as the hardware enable and bit 1 as software, which this model does not split).
    const bool level = pmc_pending_l() != 0 && pmc_en_ != 0;
    const bool old = line_.exchange(level, std::memory_order_acq_rel);
    if (old != level) irq_changed_ = true;
    if (irq_ && old != level) irq_->set_level(IrqSource::Nv2a, level);
}

void Nv2a::set_irq_sink(IrqSink* s) {
    SpinGuard g(mu_);
    irq_ = s;
    update_irq();
    if (irq_) irq_->set_level(IrqSource::Nv2a, line_.load());  // a new sink learns the current level
}

void Nv2a::raise_vblank() {
    SpinGuard g(mu_);
    vblanks_.fetch_add(1, std::memory_order_relaxed);
    pcrtc_intr_ |= PCRTC_INTR_VBLANK;
    update_irq();
}

void Nv2a::raise_pfifo(uint32_t bits) {
    SpinGuard g(mu_);
    raise_pfifo_l(bits);
}

void Nv2a::raise_pgraph(uint32_t bits) {
    SpinGuard g(mu_);
    raise_pgraph_l(bits);
}

void Nv2a::raise_pfifo_l(uint32_t bits) {
    fifo(PFIFO_INTR_0) |= bits;
    update_irq();
}

void Nv2a::raise_pgraph_l(uint32_t bits) {
    gr(PGRAPH_INTR) |= bits;
    update_irq();
}

uint32_t Nv2a::dma_put() const {
    SpinGuard g(mu_);
    return put_();
}

uint32_t Nv2a::dma_get() const {
    SpinGuard g(mu_);
    return get_();
}

uint32_t Nv2a::reg(uint32_t off) const {
    SpinGuard g(mu_);
    if (off >= kPfifo && off < kPfifo + kPfifoSize) return fifo(off & ~3u);
    if (off >= kPgraph && off < kPgraph + kPgraphSize) return gr(off & ~3u);
    if (off >= kPramin && off < kPramin + kRaminSize) return ramin32((off - kPramin) & ~3u);
    return 0;
}

uint32_t Nv2a::ramin32(uint32_t off) const { return off + 4 <= kRaminSize ? ld32(ramin_.get() + off) : 0; }

// ---- Legacy path (no RamView): drain or hand [get, put) to a PushbufferSink (RENDERER.md section 18.3). ----

void Nv2a::legacy_kick() {
    const uint32_t g = get_(), p = put_();
    if (pb_) {
        fifo(PFIFO_CACHE1_DMA_GET) = pb_->kick(g, p);
        return;
    }
    if (p >= g) drained_.fetch_add(p - g, std::memory_order_relaxed);
    fifo(PFIFO_CACHE1_DMA_GET) = p;
}

// ---- DMA objects and RAMHT (xemu nv2a.c nv_dma_load/nv_dma_map, pfifo.c ramht_hash/ramht_lookup, (1)). ----

void Nv2a::copy_ramin(uint8_t* out) const {
    for (uint32_t i = 0; i < kRaminSize; i += 4) {
        const uint32_t w = __atomic_load_n(reinterpret_cast<const uint32_t*>(ramin_.get() + i), __ATOMIC_RELAXED);
        std::memcpy(out + i, &w, 4);
    }
}

Nv2a::Dma Nv2a::dma_object(uint32_t inst) const {
    // A DMA object in RAMIN: word 0 flags (class in bits 0-11, adjust in bits 20-31), word 1 limit (last valid
    // byte offset), word 2 frame (page address in bits 12-31). Address masked to the 128 MiB physical range.
    Dma d;
    if (inst + 12 > kRaminSize) return d;
    const uint32_t flags = ramin32(inst), limit = ramin32(inst + 4), frame = ramin32(inst + 8);
    d.base = ((frame & 0xFFFFF000u) | (flags >> 20)) & 0x07FFFFFFu;
    d.limit = limit;
    d.ok = true;
    return d;
}

uint32_t* Nv2a::dma_word(const Dma& d, uint32_t offset) {
    if (!d.ok || !ram_ || offset > d.limit || (offset & 3)) return nullptr;
    return reinterpret_cast<uint32_t*>(ram_.map(ram_.user, d.base + offset, 4));
}

bool Nv2a::ramht_lookup(uint32_t handle, uint32_t& instance, uint32_t& engine, uint32_t* chid) const {
    // RAMHT: base = RAMHT bits 4-8 << 12, size = 4 KiB << bits 16-17; 8-byte entries {handle, context}. Hash: XOR
    // of the handle folded in (log2(size) - 1)-bit pieces, then XOR channel id << (bits - 4) (xemu's form; its own
    // comment says nouveau may differ, (U)). Context: instance bits 0-15 (<< 4), engine bits 16-17, channel bits 24-28, valid bit 31.
    const uint32_t r = fifo(PFIFO_RAMHT);
    const uint32_t size = 0x1000u << ((r >> 16) & 3), base = ((r >> 4) & 0x1F) << 12;
    unsigned bits = 0;
    while ((1u << (bits + 1)) < size) ++bits;  // ctz(size) - 1
    uint32_t hash = 0;
    for (uint32_t h = handle; h; h >>= bits) hash ^= h & ((1u << bits) - 1);
    hash ^= (fifo(PFIFO_CACHE1_PUSH1) & 0x1F) << (bits - 4);
    const uint32_t at = base + hash * 8;
    if (hash * 8 >= size || at + 8 > kRaminSize) return false;
    const uint32_t ctx = ramin32(at + 4);
    if (ramin32(at) != handle || !(ctx & 0x80000000u)) return false;
    instance = (ctx & 0xFFFF) << 4;
    engine = (ctx >> 16) & 3;
    if (chid) *chid = (ctx >> 24) & 0x1F;
    return true;
}

// ---- Pusher (envytools dma-pusher.rst; xemu pfifo.c pfifo_run_pusher, (1) for the details). ----

void Nv2a::pusher_error(uint32_t code) {
    uint32_t& st = fifo(PFIFO_CACHE1_DMA_STATE);
    st = (st & ~(7u << DMA_STATE_ERROR_SHIFT)) | (code << DMA_STATE_ERROR_SHIFT);
    fifo(PFIFO_CACHE1_DMA_PUSH) |= DMA_PUSH_STATUS_SUSPENDED;
    errors_.fetch_add(1, std::memory_order_relaxed);
    // envytools: a pusher error raises the DMA_PUSHER interrupt (xemu leaves it commented out).
    raise_pfifo_l(PFIFO_INTR_DMA_PUSHER);
}

bool Nv2a::idle() const {
    SpinGuard g(mu_);
    return get_() == put_() && (fifo(PFIFO_CACHE1_STATUS) & CACHE1_STATUS_LOW_MARK);
}

void Nv2a::run_pusher() {
    ngb::prof::GuestScope zone(ngb::prof::kPusher);   // self-profiler zone (docs/perf/PROFILER.md)
    bool kicked;
    {
        SpinGuard g(mu_);
        resume();
        kicked = kicked_;
        kicked_ = false;
    }
    if (kicked) wake_pusher();
}

void Nv2a::resume() {
    if (!ram_) return;
    if (!async_.load(std::memory_order_relaxed)) {
        run_pusher_l(kMaxWordsPerRun, false, nullptr);
        return;
    }
    // Async: the guest never parses. A write that could unblock the pusher un-parks it and rings the doorbell; with
    // nothing between get and put there is nothing to wake (a stalled word stays at get, so get == put means idle).
    if (get_() == put_()) return;
    parked_ = false;
    run_total_ = 0;
    runnable_.store(true, std::memory_order_release);
    doorbell_.fetch_add(1, std::memory_order_seq_cst);
    kicked_ = true;
}

Nv2a::RunEnd Nv2a::run_pusher_l(uint64_t budget, bool chunked, uint64_t* words) {
    if (words) *words = 0;
    if (!ram_ || running_) return RunEnd::Blocked;  // re-entry: a sink or IRQ callback writing a register
    const uint32_t push = fifo(PFIFO_CACHE1_DMA_PUSH);
    if (!(fifo(PFIFO_CACHE1_PUSH0) & PUSH0_ACCESS) || !(push & DMA_PUSH_ACCESS) || (push & DMA_PUSH_STATUS_SUSPENDED))
        return RunEnd::Blocked;
    running_ = true;
    flip_hit_ = false;
    stall_acquire_ = false;
    RunEnd end = RunEnd::Budget;
    const Dma pb = dma_object((fifo(PFIFO_CACHE1_DMA_INSTANCE) & 0xFFFF) << 4);
    uint32_t& state = fifo(PFIFO_CACHE1_DMA_STATE);
    uint32_t& sub = fifo(PFIFO_CACHE1_DMA_SUBROUTINE);
    uint64_t n = 0;
    // Host view of the pushbuffer page being read: one RAM-view lookup per 4 KiB page instead of one per word (the
    // pusher runs on the guest thread; gameplay pushes ≈ 70,000 words per frame, docs/perf/FRAME_BUDGET.md). The page
    // range is checked as a whole against the DMA limit and the RAM view; a word the range check refuses takes the
    // per-word path, so every word reads the same memory with the same checks as before.
    uint32_t seg_lo = 0, seg_hi = 0;  // [seg_lo, seg_hi) in pushbuffer offsets; empty
    const uint8_t* seg = nullptr;
    while (n < budget) {
        uint32_t get = get_();
        if (get == put_()) { end = RunEnd::Done; break; }
        // The pusher stops while PGRAPH refuses FIFO access or a software method waits for the guest (xemu).
        if (!(gr(PGRAPH_FIFO) & PGRAPH_FIFO_ACCESS) || waiting_nop_) { end = RunEnd::Blocked; break; }
        const uint32_t* wp = nullptr;
        if (get - seg_lo < seg_hi - seg_lo) {
            wp = reinterpret_cast<const uint32_t*>(seg + (get - seg_lo));
        } else if (pb.ok && get <= pb.limit && !(get & 3)) {
            const uint32_t phys = pb.base + get;
            const uint64_t page_end = (uint64_t(phys) | 0xFFFu) + 1, lim_end = uint64_t(pb.limit) + 1;
            const uint32_t len = static_cast<uint32_t>(std::min<uint64_t>(page_end - phys, lim_end - get));
            if (len >= 4) {
                if (uint8_t* h = ram_.map(ram_.user, phys, len & ~3u)) {
                    seg = h;
                    seg_lo = get;
                    seg_hi = get + (len & ~3u);
                    wp = reinterpret_cast<const uint32_t*>(h);
                }
            }
            if (!wp) wp = dma_word(pb, get);
        }
        if (!wp) {
            pusher_error(kErrProtection);
            end = RunEnd::Blocked;
            break;
        }
        const uint32_t count = (state >> 18) & 0x7FF;
        // NGB_PUSHER_FAST: a run of plain data words from the mapped page. The run stops where the per-word loop could
        // stop or branch: the page end, PUT, the budget, and (async) the next 32-word lock-waiter poll, so every check
        // below happens at the same word counts as before.
        if (count >= 2 && fast_pull_ && get - seg_lo < seg_hi - seg_lo) {   // get in the mapped page: wp = seg + ...
            uint64_t lim = std::min<uint64_t>({count, (seg_hi - get) >> 2, budget - n});
            if (chunked) lim = std::min<uint64_t>(lim, 32 - (n & 31));
            const uint32_t to_put = put_() - get;   // != 0 (checked above); bytes when PUT lies ahead in this page
            if (to_put < (seg_hi - get)) lim = std::min<uint64_t>(lim, to_put >> 2);
            if (lim >= 2) {
                if (const uint32_t k = pull_run_l(wp, static_cast<uint32_t>(lim), state)) {
                    get += 4 * k;
                    fifo(PFIFO_CACHE1_DMA_GET) = get;
                    n += k;
                    if (chunked && (n & 31) == 0 && n < budget && mu_.has_waiter()) {
                        lock_yields_.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                    continue;   // plain methods never set flip_hit_
                }
            }
        }
        const uint32_t word = *wp;
        if (count) {
            // Data word of the current method: one call of the puller.
            fifo(PFIFO_CACHE1_DMA_DATA_SHADOW) = word;
            const uint32_t method = state & 0x1FFC, subch = (state >> 13) & 7;
            const bool non_inc = state & DMA_STATE_NON_INC;
            if (!pull(subch, method, word, non_inc)) {
                if (!polling_) stalls_.fetch_add(1, std::memory_order_relaxed);
                end = RunEnd::Blocked;
                break;  // the word stays at get; a later register write retries it
            }
            const uint32_t next = non_inc ? method : ((method + 4) & 0x1FFC);
            state = (state & ~(0x1FFCu | (0x7FFu << 18))) | next | ((count - 1) << 18);
            ++fifo(PFIFO_CACHE1_DMA_DCOUNT);
            get += 4;
        } else {
            fifo(PFIFO_CACHE1_DMA_RSVD_SHADOW) = word;
            get += 4;
            if ((word & 0xE0000003u) == 0x20000000u) {  // old jump (NV04-style)
                fifo(PFIFO_CACHE1_DMA_GET_JMP_SHADOW) = get;
                get = word & 0x1FFFFFFFu;
                jumps_.fetch_add(1, std::memory_order_relaxed);
            } else if ((word & 3) == 1) {  // jump
                fifo(PFIFO_CACHE1_DMA_GET_JMP_SHADOW) = get;
                get = word & 0xFFFFFFFCu;
                jumps_.fetch_add(1, std::memory_order_relaxed);
            } else if ((word & 3) == 2) {  // call: one level, return address in DMA_SUBROUTINE
                if (sub & 1) {
                    pusher_error(kErrCall);
                    end = RunEnd::Blocked;
                    break;
                }
                sub = get | 1;
                get = word & 0xFFFFFFFCu;
                calls_.fetch_add(1, std::memory_order_relaxed);
            } else if (word == 0x00020000u) {  // return
                if (!(sub & 1)) {
                    pusher_error(kErrReturn);
                    end = RunEnd::Blocked;
                    break;
                }
                get = sub & 0xFFFFFFFCu;
                sub &= ~1u;
                returns_.fetch_add(1, std::memory_order_relaxed);
            } else if ((word & 0xE0030003u) == 0 || (word & 0xE0030003u) == 0x40000000u) {
                // Method header: bits 2-12 method, 13-15 subchannel, 18-28 count, bit 30 non-increasing.
                const uint32_t ni = (word & 0x40000000u) ? DMA_STATE_NON_INC : 0;
                state = (state & (7u << DMA_STATE_ERROR_SHIFT)) | ni | (word & 0x1FFC) | (((word >> 13) & 7) << 13) |
                        (((word >> 18) & 0x7FF) << 18);
                fifo(PFIFO_CACHE1_DMA_DCOUNT) = 0;
            } else {
                pusher_error(kErrReservedCmd);
                end = RunEnd::Blocked;
                break;
            }
        }
        fifo(PFIFO_CACHE1_DMA_GET) = get;
        ++n;
        if (chunked && flip_hit_) { end = RunEnd::Flip; break; }  // the chunk ends right after a flip (ADR 0033 section 2)
        // Async: a thread waits for the device lock (the guest's MMIO access, mostly a GET poll): end the chunk at this
        // word boundary and let it in (the ticket lock serves it before the pusher's next chunk). Chunk boundaries may
        // fall anywhere (ADR 0033 G3), so this is a shorter chunk, not a new state: the guest waits a few words instead
        // of up to chunk_words (rc6 console: 1.09 M contended acquisitions, 24 us each on average, 26 s in 14 minutes).
        // Every 32 words (8 before RC12: the poll reads the lock's ticket line, which the waiting thread keeps writing,
        // and showed as 5 % of the pusher's samples): one relaxed load pair, off the per-word path.
        if (chunked && (n & 31) == 0 && n < budget && mu_.has_waiter()) {
            lock_yields_.fetch_add(1, std::memory_order_relaxed);
            break;  // end stays Budget: the pusher thread runs the next chunk at once
        }
    }
    // Counters once per run, not one atomic add per word and method (readers on other threads see them at run end).
    words_.fetch_add(n, std::memory_order_relaxed);
    methods_.fetch_add(methods_run_, std::memory_order_relaxed);
    methods_run_ = 0;
    if (fast_run_) fast_words_.fetch_add(fast_run_, std::memory_order_relaxed);
    fast_run_ = 0;
    running_ = false;
    if (words) *words = n;
    if (end == RunEnd::Budget && get_() == put_()) end = RunEnd::Done;
    if (end == RunEnd::Budget) {
        // Ran out of budget with words left. Sync: the budget is the per-run cap, so this is a runaway (a jump cycle).
        // Async: chunks add up; at the cap the pusher parks until the next guest register write.
        if (!chunked) {
            runaways_.fetch_add(1, std::memory_order_relaxed);
        } else {
            run_total_ += n;
            if (run_total_ >= kMaxWordsPerRun) {
                parked_ = true;
                runaways_.fetch_add(1, std::memory_order_relaxed);
                end = RunEnd::Runaway;
            }
        }
    } else if (chunked) {
        run_total_ += n;
    }
    return end;
}

// ---- Puller (envytools puller.rst; xemu pfifo.c pfifo_run_puller). ----

bool Nv2a::puller_stalled() const {
    if (!(fifo(PFIFO_CACHE1_PULL0) & PULL0_ACCESS) || !(gr(PGRAPH_FIFO) & PGRAPH_FIFO_ACCESS)) return true;
    if (waiting_nop_ || waiting_ctx_) return true;
    if (waiting_flip_) {
        // FLIP_STALL holds the puller until the read and write surface counters differ (xemu pfifo.c, (1)); the
        // guest's vblank handler advances the read counter through PGRAPH_INCREMENT.
        const uint32_t s = gr(PGRAPH_SURFACE);
        if (((s >> 24) & 7) == ((s >> 20) & 7)) return true;
    }
    return false;
}

bool Nv2a::pull(uint32_t subch, uint32_t method, uint32_t param, bool non_inc) {
    if (waiting_flip_) {
        const uint32_t s = gr(PGRAPH_SURFACE);
        if (((s >> 24) & 7) != ((s >> 20) & 7)) waiting_flip_ = false;
    }
    if (puller_stalled()) {
        fifo(PFIFO_CACHE1_STATUS) &= ~CACHE1_STATUS_LOW_MARK;  // the method waits in the cache
        return false;
    }
    bool done = true;
    Nv2aMethod m{subch, 0, method, param, non_inc};
    if (method == M_SET_OBJECT) {
        uint32_t inst = 0, engine = 0, chid = 0;
        if (!ramht_lookup(param, inst, engine, &chid)) {
            raise_pfifo_l(PFIFO_INTR_CACHE_ERROR);  // unknown handle: report and drop the method
            fifo(PFIFO_CACHE1_STATUS) |= CACHE1_STATUS_LOW_MARK;
            return true;
        } else {
            uint32_t& eng = fifo(PFIFO_CACHE1_ENGINE);
            eng = (eng & ~(3u << (4 * subch))) | (engine << (4 * subch));
            fifo(PFIFO_CACHE1_PULL1) = (fifo(PFIFO_CACHE1_PULL1) & ~3u) | engine;
            // PGRAPH context check (xemu pgraph_context_switch): the guest's ISR loads the channel's context and
            // clears the CONTEXT_SWITCH interrupt; until then the method waits.
            const bool valid = (gr(PGRAPH_CTX_CONTROL) & PGRAPH_CTX_CONTROL_CHID_VALID) &&
                               ((gr(PGRAPH_CTX_USER) >> 24) & 0x1F) == chid;
            if (!valid) {
                gr(PGRAPH_TRAPPED_ADDR) = (gr(PGRAPH_TRAPPED_ADDR) & ~0x01F00000u) | (chid << 20);
                waiting_ctx_ = true;
                ctxsw_.fetch_add(1, std::memory_order_relaxed);
                fifo(PFIFO_CACHE1_STATUS) &= ~CACHE1_STATUS_LOW_MARK;
                raise_pgraph_l(PGRAPH_INTR_CONTEXT_SWITCH);
                return false;
            }
            done = pgraph_method(subch, M_SET_OBJECT, inst, non_inc);
            m.param = inst;
        }
    } else if (method < 0x100) {
        // Puller built-ins (envytools puller.rst). REF_CNT waits for the engine; our engine is always idle.
        switch (method) {
        case M_REF_CNT:
            fifo(PFIFO_CACHE1_REF) = param;
            refs_.fetch_add(1, std::memory_order_relaxed);
            break;
        case M_DMA_SEMAPHORE: {
            uint32_t inst = 0, engine = 0;
            sem_dma_ = ramht_lookup(param, inst, engine) ? inst : 0;
            break;
        }
        case M_SEMAPHORE_OFFSET: sem_offset_ = param; break;
        case M_SEMAPHORE_ACQUIRE:
        case M_SEMAPHORE_RELEASE: {
            uint32_t* p = dma_word(dma_object(sem_dma_), sem_offset_);
            if (!sem_dma_ || !p) {
                raise_pfifo_l(PFIFO_INTR_SEMAPHORE);
                break;
            }
            if (method == M_SEMAPHORE_RELEASE) {
                st32_release(p, param);
                sems_.fetch_add(1, std::memory_order_relaxed);
            } else if (ld32_acquire(p) != param) {
                fifo(PFIFO_CACHE1_DMA_PUSH) |= DMA_PUSH_ACQUIRE;  // wait until the value appears
                fifo(PFIFO_CACHE1_STATUS) &= ~CACHE1_STATUS_LOW_MARK;
                stall_acquire_ = true;
                return false;
            } else {
                fifo(PFIFO_CACHE1_DMA_PUSH) &= ~DMA_PUSH_ACQUIRE;
            }
            break;
        }
        default: break;  // other built-ins are not present on NV2A (envytools table); recorded only
        }
    } else {
        // Engine methods. 0x180-0x1FC take object handles, looked up in RAMHT (xemu; envytools NV4:GF100).
        if (method >= 0x180 && method < 0x200) {
            uint32_t inst = 0, engine = 0;
            if (ramht_lookup(param, inst, engine)) param = inst;
            m.param = param;
        }
        done = pgraph_method(subch, method, param, non_inc);
    }
    if (!done) {
        fifo(PFIFO_CACHE1_STATUS) &= ~CACHE1_STATUS_LOW_MARK;
        return false;
    }
    m.grclass = gr(PGRAPH_CTX_CACHE1 + 4 * subch) & 0xFF;
    ++methods_run_;  // added to methods_ when the pusher run ends
    if (ms_) ms_->method(m);
    if (MethodTap* t = method_tap()) t->method(m);
    fifo(PFIFO_CACHE1_STATUS) |= CACHE1_STATUS_LOW_MARK;
    return true;
}

// ---- NGB_PUSHER_FAST: runs of plain methods (RC13 C1) ----

namespace {
// True when pull() + pgraph_method() do nothing for (class, method) beyond the subchannel context copy, the record and
// the counters: an engine method at 0x200 or above (no puller built-in, no SET_OBJECT, no object handle) that the stub
// PGRAPH's switch does not act on. Keep in step with pgraph_method (tests/devices sweep every method both ways).
bool plain_method(uint32_t cls, uint32_t method) {
    if (method < 0x200) return false;
    if (cls == kPattern) return method != PAT_SET_COLOR0;
    if (cls != kKelvin) return true;
    return method != K_SET_SEMAPHORE_OFFSET && method != K_BACK_END_WRITE_SEMAPHORE_RELEASE &&
           method != K_SET_ZSTENCIL_CLEAR_VALUE && method != K_SET_COLOR_CLEAR_VALUE;
}
constexpr uint32_t kRunMax = 64;  // methods per run (one stack buffer)
}  // namespace

uint32_t Nv2a::pull_run_l(const uint32_t* wp, uint32_t max_words, uint32_t& state) {
    // The checks pull() makes on every word, made once: no plain method changes any of them.
    if (waiting_flip_) {
        const uint32_t s = gr(PGRAPH_SURFACE);
        if (((s >> 24) & 7) != ((s >> 20) & 7)) waiting_flip_ = false;
    }
    if (puller_stalled()) return 0;
    const uint32_t subch = (state >> 13) & 7, count = (state >> 18) & 0x7FF;
    const bool non_inc = state & DMA_STATE_NON_INC;
    // The class pgraph_method would see after its context copy (CTX_SWITCH1 = the subchannel's CTX_CACHE1 word 0). The
    // copy itself is made only once the run is known to hold a method: a word left to the per-word path (a puller
    // built-in, for one) must find CTX_SWITCH1..5 as it would have without this attempt.
    const uint32_t grclass = gr(PGRAPH_CTX_CACHE1 + 4 * subch) & 0xFF;
    const uint32_t cls = ctx_switch_subch_ == subch ? gr(PGRAPH_CTX_SWITCH1) & 0xFF : grclass;
    Nv2aMethod run[kRunMax];
    uint32_t method = state & 0x1FFC, k = 0;
    const uint32_t lim = std::min(max_words, kRunMax);
    while (k < lim && plain_method(cls, method)) {
        run[k] = Nv2aMethod{subch, grclass, method, wp[k], non_inc};
        ++k;
        if (!non_inc) method = (method + 4) & 0x1FFC;
    }
    if (!k) return 0;
    if (ctx_switch_subch_ != subch) {   // pgraph_method's context copy, once for the run (one subchannel throughout)
        for (uint32_t i = 0; i < 5; ++i) gr(PGRAPH_CTX_SWITCH1 + 4 * i) = gr(PGRAPH_CTX_CACHE1 + 0x20 * i + 4 * subch);
        ctx_switch_subch_ = subch;
    }
    fifo(PFIFO_CACHE1_DMA_DATA_SHADOW) = wp[k - 1];
    state = (state & ~(0x1FFCu | (0x7FFu << 18))) | method | ((count - k) << 18);
    fifo(PFIFO_CACHE1_DMA_DCOUNT) += k;
    methods_run_ += k;
    fast_run_ += k;
    if (ms_) ms_->methods(run, k);
    if (MethodTap* t = method_tap()) t->methods(run, k);
    fifo(PFIFO_CACHE1_STATUS) |= CACHE1_STATUS_LOW_MARK;
    return k;
}

// ---- Stub PGRAPH: object binding and the synchronisation methods (xemu pgraph.c, (1)). ----

bool Nv2a::pgraph_method(uint32_t subch, uint32_t method, uint32_t param, bool) {
    if (method == M_SET_OBJECT) {
        // Load the object's first four instance words (and its instance) into the subchannel's context cache.
        for (uint32_t i = 0; i < 4; ++i) gr(PGRAPH_CTX_CACHE1 + 0x20 * i + 4 * subch) = ramin32(param + 4 * i);
        gr(PGRAPH_CTX_CACHE1 + 0x80 + 4 * subch) = param;
        ctx_switch_subch_ = kNoCtxSubch;
    }
    // CTX_SWITCH1..5 take the subchannel's cached context. Skipped when they already hold this subchannel's words: the
    // copy is redone after anything that can change either side (SET_OBJECT above, a PGRAPH register write, a reset),
    // so the registers are the same as copying on every method (RC12 section 8: once per method on the pusher thread).
    if (ctx_switch_subch_ != subch) {
        for (uint32_t i = 0; i < 5; ++i) gr(PGRAPH_CTX_SWITCH1 + 4 * i) = gr(PGRAPH_CTX_CACHE1 + 0x20 * i + 4 * subch);
        ctx_switch_subch_ = subch;
    }
    const uint32_t cls = gr(PGRAPH_CTX_SWITCH1) & 0xFF;
    // NV04_PATTERN SET_COLOR0 stores its parameter in PGRAPH PATT_COLOR0 (xemu pgraph.c, (1)). The title writes a progress
    // marker this way (one per semaphore release in gameplay) and polls the register through MMIO. Without the store
    // the register reads 0 and a wait for the marker ends only if the pusher position happens to line up: it never
    // mattered while the parse was synchronous (the wait was never taken), but with the async pusher the guest can see
    // GET lag PUT, take that wait, and spin forever. Guest-visible counts of the synchronous gameplay run are unchanged.
    if (cls == kPattern && method == PAT_SET_COLOR0) gr(PGRAPH_PATT_COLOR0) = param;
    if (cls != kKelvin) return true;
    uint32_t& surf = gr(PGRAPH_SURFACE);
    switch (method) {
    case K_NO_OPERATION:
        // A NOP with a non-zero parameter is a software method: trap it and raise PGRAPH ERROR; the pusher waits
        // until the guest clears the interrupt (xemu NV097_NO_OPERATION).
        if (param == 0) break;
        gr(PGRAPH_TRAPPED_ADDR) = (gr(PGRAPH_TRAPPED_ADDR) & ~(0x1FFFu | 0x70000u)) | (method & 0x1FFF) | (subch << 16);
        gr(PGRAPH_TRAPPED_DATA_LOW) = param;
        gr(PGRAPH_NSOURCE) = PGRAPH_NSOURCE_NOTIFICATION;
        waiting_nop_ = true;
        sw_.fetch_add(1, std::memory_order_relaxed);
        raise_pgraph_l(PGRAPH_INTR_ERROR);
        break;
    case K_SET_ZSTENCIL_CLEAR_VALUE: gr(PGRAPH_ZSTENCILCLEARVALUE) = param; break;
    case K_SET_COLOR_CLEAR_VALUE: gr(PGRAPH_COLORCLEARVALUE) = param; break;
    case K_SET_FLIP_READ: surf = (surf & ~0x07000000u) | ((param & 7) << 24); break;
    case K_SET_FLIP_WRITE: surf = (surf & ~0x00700000u) | ((param & 7) << 20); break;
    case K_SET_FLIP_MODULO: surf = (surf & ~0x70000000u) | ((param & 7) << 28); break;
    case K_FLIP_INCREMENT_WRITE: {
        const uint32_t mod = (surf >> 28) & 7, w = (surf >> 20) & 7;
        surf = (surf & ~0x00700000u) | ((mod ? (w + 1) % mod : 0) << 20);
        flips_.fetch_add(1, std::memory_order_relaxed);
        flip_hit_ = true;
        break;
    }
    case K_FLIP_STALL: waiting_flip_ = true; break;
    case K_SET_CONTEXT_DMA_SEMAPHORE: kelvin_sem_dma_ = param; break;
    case K_SET_SEMAPHORE_OFFSET: gr(PGRAPH_SEMAPHOREOFFSET) = param; break;
    case K_BACK_END_WRITE_SEMAPHORE_RELEASE: {
        if (uint32_t* p = dma_word(dma_object(kelvin_sem_dma_), gr(PGRAPH_SEMAPHOREOFFSET))) {
            st32_release(p, param);
            sems_.fetch_add(1, std::memory_order_relaxed);
        }
        break;
    }
    default: break;  // K_WAIT_FOR_IDLE and the rest: nothing to wait for, recorded by the sink
    }
    return true;
}

// ---- Registers ----

uint32_t Nv2a::pfb_read(uint32_t off) const {
    if (off == PFB_CSTATUS) return ram_size_.load(std::memory_order_relaxed);  // xemu pfb.c: the memory size
    if (off == PFB_WBC) return 0;                                              // no flush pending (xemu)
    return pfb_[(off - kPfb) >> 2].load(std::memory_order_relaxed);
}

void Nv2a::pfb_write(uint32_t off, uint32_t v) { pfb_[(off - kPfb) >> 2].store(v, std::memory_order_relaxed); }

bool Nv2a::read32(uint32_t off, uint32_t& v) {
    if (off >= kPramin && off < kPramin + kRaminSize) {
        v = ramin32(off - kPramin);
        return true;
    }
    switch (off) {
    case PMC_BOOT_0: v = kBoot0; return true;
    case PMC_INTR_0: v = pmc_pending_l(); return true;
    case PMC_INTR_EN_0: v = pmc_en_; return true;
    case PCRTC_INTR_0: v = pcrtc_intr_; return true;
    case PCRTC_INTR_EN_0: v = pcrtc_en_; return true;
    case USER_DMA_PUT: v = put_(); return true;
    case USER_DMA_GET: v = get_(); return true;
    case USER_REF: v = fifo(PFIFO_CACHE1_REF); return true;
    case PFIFO_RUNOUT_STATUS: v = RUNOUT_LOW_MARK; return true;  // runout FIFO empty (xemu)
    case PFIFO_CACHE1_DMA_CTL: v = fifo(off) | DMA_CTL_VALID; return true;  // translation always valid (xemu)
    case PFIFO_CACHE1_DMA_PUSH:
        // STATE (bit 4) = pusher busy (envytools); busy while it has words left and is not suspended (U).
        v = fifo(off) & ~DMA_PUSH_STATE_BUSY;
        if (ram_ && get_() != put_() && !(v & DMA_PUSH_STATUS_SUSPENDED)) v |= DMA_PUSH_STATE_BUSY;
        return true;
    case PGRAPH_STATUS:
        // The stub engine is idle (U), except in async mode while the pusher has runnable work (ADR 0033 G4): a sync
        // guest read can never see runnable work.
        v = async_.load(std::memory_order_relaxed) && runnable_.load(std::memory_order_relaxed) ? 1 : 0;
        return true;
    case PCRTC_START: v = pcrtc_start_; return true;
    case PCRTC_RASTER: v = raster_++ % 525; return true;  // moves on every read (xemu); 525 lines (NTSC) (U)
    default: break;
    }
    // PFIFO and PGRAPH are register files: unmodelled registers read back what was written (xemu's default case).
    if (off >= kPfb && off < kPfb + kPfbSize) { v = pfb_read(off); return true; }  // PFB too (xemu)
    if (off >= kPfifo && off < kPfifo + kPfifoSize) { v = fifo(off); return true; }
    if (off >= kPgraph && off < kPgraph + kPgraphSize) { v = gr(off); return true; }
    v = 0;
    return false;  // unmodelled: reads as 0, logged by the caller
}

void Nv2a::write32(uint32_t off, uint32_t v) {
    if (off >= kPramin && off < kPramin + kRaminSize) {
        // Seqlock writer (under mu_; off is 4-byte aligned: mmio_write rejects unaligned accesses, partial ones merge
        // into the aligned word). Readers: dma_object_seq().
        const uint32_t s0 = ramin_seq_.load(std::memory_order_relaxed);
        ramin_seq_.store(s0 + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        __atomic_store_n(reinterpret_cast<uint32_t*>(ramin_.get() + (off - kPramin)), v, __ATOMIC_RELAXED);
        ramin_seq_.store(s0 + 2, std::memory_order_release);
        return;
    }
    switch (off) {
    case PMC_INTR_0: return;  // block bits are derived from the blocks; clear them there (W1C in each block)
    case PMC_INTR_EN_0: pmc_en_ = v; update_irq(); return;
    case PCRTC_INTR_0: pcrtc_intr_ &= ~v; update_irq(); return;  // W1C (xemu, (1))
    case PCRTC_INTR_EN_0: pcrtc_en_ = v; update_irq(); return;
    case PCRTC_START: pcrtc_start_ = v; return;
    // Pushbuffer pointers, through the channel-0 USER area or CACHE1 (same storage, xemu user.c, (1)).
    case USER_DMA_PUT:
    case PFIFO_CACHE1_DMA_PUT:
        fifo(PFIFO_CACHE1_DMA_PUT) = v;
        kicks_.fetch_add(1, std::memory_order_relaxed);
        if (ram_) resume();
        else legacy_kick();
        return;
    case USER_DMA_GET: fifo(PFIFO_CACHE1_DMA_GET) = v; resume(); return;  // legacy: position only
    case USER_REF: fifo(PFIFO_CACHE1_REF) = v; return;
    case PGRAPH_INTR:
        gr(PGRAPH_INTR) &= ~v;  // W1C; clearing ERROR / CONTEXT_SWITCH releases a waiting puller (xemu)
        if (!(gr(PGRAPH_INTR) & PGRAPH_INTR_ERROR)) waiting_nop_ = false;
        if (!(gr(PGRAPH_INTR) & PGRAPH_INTR_CONTEXT_SWITCH)) waiting_ctx_ = false;
        update_irq();
        resume();
        return;
    case PGRAPH_INTR_EN: gr(off) = v; update_irq(); return;
    case PGRAPH_INCREMENT:
        // Bit 1 READ_3D: advance the read surface counter modulo MODULO_3D (xemu, (1)); this ends a FLIP_STALL.
        if (v & 2) {
            uint32_t& s = gr(PGRAPH_SURFACE);
            const uint32_t mod = (s >> 28) & 7, r = (s >> 24) & 7;
            s = (s & ~0x07000000u) | ((mod ? (r + 1) % mod : 0) << 24);
        }
        resume();
        return;
    case PFIFO_INTR_0: fifo(off) &= ~v; update_irq(); resume(); return;  // W1C
    case PFIFO_INTR_EN_0: fifo(off) = v; update_irq(); return;
    default: break;
    }
    if (off >= kPfb && off < kPfb + kPfbSize) {
        pfb_write(off, v);
        return;
    }
    if (off >= kPfifo && off < kPfifo + kPfifoSize) {
        if (off == PFIFO_CACHE1_STATUS) return;  // derived by the model
        fifo(off) = v;
        resume();  // xemu kicks the pusher after every PFIFO write (an ACCESS bit may have been set)
        return;
    }
    if (off >= kPgraph && off < kPgraph + kPgraphSize) {
        gr(off) = v;
        ctx_switch_subch_ = kNoCtxSubch;   // may have changed a CTX_CACHE1 / CTX_SWITCH1 word (pgraph_method)
        if (off == PGRAPH_FIFO || off == PGRAPH_CTX_CONTROL || off == PGRAPH_CTX_USER) resume();
        return;
    }
    unknown_.record(off, 4, true, v);
}

bool Nv2a::mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value) {
    auto* d = static_cast<Nv2a*>(user);
    if (size == 4 && !(off & 3) && off >= kPfb && off < kPfb + kPfbSize) {  // no pusher state: no lock (pfb_ above)
        value = d->pfb_read(off);
        return true;
    }
    SpinGuard lock(d->mu_);
    // Registers are 32 bits wide. 4- and 8-byte aligned accesses are served (8 = two registers, low first, as a
    // pair or 64-bit access would split). 1- and 2-byte naturally aligned accesses address part of one register
    // (the title's driver does byte accesses in the PRAMDAC/VGA ranges, seen on the host boot harness, ADR 0023):
    // reads extract the bytes, writes read-modify-write. Unaligned accesses are rejected so they fault loudly.
    if (off & (size - 1)) return false;
    if (size == 1 || size == 2) {
        uint32_t v = 0;
        if (!d->read32(off & ~3u, v)) d->unknown_.record(off & ~3u, 4, false, 0);
        value = (v >> (8 * (off & 3))) & (size == 1 ? 0xFFu : 0xFFFFu);
        return true;
    }
    if (size != 4 && size != 8) return false;
    uint64_t out = 0;
    for (unsigned i = 0; i < size / 4; ++i) {
        uint32_t v = 0;
        if (!d->read32(off + 4 * i, v)) d->unknown_.record(off + 4 * i, 4, false, 0);
        out |= uint64_t(v) << (32 * i);
    }
    value = out;
    return true;
}

bool Nv2a::mmio_write(void* user, uint32_t off, unsigned size, uint64_t value) {
    auto* d = static_cast<Nv2a*>(user);
    if (off & (size - 1)) return false;
    if (size != 1 && size != 2 && size != 4 && size != 8) return false;
    if (size == 4 && off >= kPfb && off < kPfb + kPfbSize) {  // no pusher state, nothing to kick: no lock
        d->pfb_write(off, uint32_t(value));
        return true;
    }
    if (!d->gpu_gate_passed_.load(std::memory_order_acquire)) {
        const uint32_t reg = off & ~3u;
        if (reg == USER_DMA_PUT || reg == PFIFO_CACHE1_DMA_PUT) d->await_gpu_gate();
    }
    bool kicked;
    {
        SpinGuard lock(d->mu_);
        d->write_access(off, size, value);
        kicked = d->kicked_;
        d->kicked_ = false;
    }
    if (kicked) d->wake_pusher();  // after the unlock: the pusher's first act is to take the lock
    return true;
}

void Nv2a::write_access(uint32_t off, unsigned size, uint64_t value) {
    Nv2a* d = this;
    if (size == 1 || size == 2) {  // part of one register: read-modify-write (see mmio_read)
        const uint32_t reg = off & ~3u;
        uint32_t v = 0;
        // Write-1-to-clear status registers: the bytes outside the access are not written on the bus (PCI byte
        // enables), so they merge as 0; merging the read value would write its pending 1s back and clear them.
        const bool w1c = reg == PMC_INTR_0 || reg == PFIFO_INTR_0 || reg == PGRAPH_INTR || reg == PCRTC_INTR_0;
        if (!w1c) d->read32(reg, v);
        const unsigned sh = 8 * (off & 3);
        const uint32_t mask = (size == 1 ? 0xFFu : 0xFFFFu) << sh;
        d->write32(reg, (v & ~mask) | ((uint32_t(value) << sh) & mask));
        return;
    }
    for (unsigned i = 0; i < size / 4; ++i) d->write32(off + 4 * i, uint32_t(value >> (32 * i)));
}

Nv2aStats Nv2a::stats() const {  // atomics only: no lock
    const auto r = [](const std::atomic<uint64_t>& a) { return a.load(std::memory_order_relaxed); };
    Nv2aStats s;
    s.kicks = r(kicks_);
    s.bytes_drained = r(drained_);
    s.vblanks = r(vblanks_);
    s.unmodelled = unknown_.total();
    s.words = r(words_);
    s.methods = r(methods_);
    s.fast_words = r(fast_words_);
    s.jumps = r(jumps_);
    s.calls = r(calls_);
    s.returns = r(returns_);
    s.pusher_errors = r(errors_);
    s.stalls = r(stalls_);
    s.sw_methods = r(sw_);
    s.ctx_switches = r(ctxsw_);
    s.ref_writes = r(refs_);
    s.semaphore_releases = r(sems_);
    s.flips = r(flips_);
    s.runaways = r(runaways_);
    return s;
}

// ---- ADR 0033: the pusher thread ----

void Nv2a::set_pusher(const PusherOptions& o) {
    stop_pusher();
    popt_ = o;
    if (popt_.chunk_words < 1) popt_.chunk_words = 1;
    park_.store(o.mode == PusherMode::Async && o.park, std::memory_order_release);
    mu_.set_adaptive(park_.load(std::memory_order_relaxed));
    idle_budget_.reset(popt_.idle_spins, popt_.idle_spins);
    if (o.mode != PusherMode::Async) return;
    stop_.store(false, std::memory_order_release);
    last_progress_ns_.store(uint64_t(steady_ns()), std::memory_order_relaxed);
    runaways_at_start_.store(runaways_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    {
        SpinGuard g(mu_);
        parked_ = false;
        run_total_ = 0;
        runnable_.store(ram_ && get_() != put_(), std::memory_order_release);
        async_.store(true, std::memory_order_release);
        doorbell_.fetch_add(1, std::memory_order_seq_cst);  // words already pending are parsed by the thread
    }
    thread_ = std::thread([this] { pusher_main(); });
}

void Nv2a::stop_pusher() {
    if (!thread_.joinable()) {
        async_.store(false, std::memory_order_release);
        return;
    }
    stop_.store(true, std::memory_order_release);
    doorbell_.fetch_add(1, std::memory_order_seq_cst);
    wake_pusher();
    thread_.join();
    if (MethodTap* tap = method_tap()) tap->set_deferred_flip(false);  // sync again: method() waits for the flip itself
    {
        SpinGuard g(mu_);
        async_.store(false, std::memory_order_release);
        runnable_.store(false, std::memory_order_release);
    }
    std::lock_guard<std::mutex> lk(prog_mu_);
    prog_cv_.notify_all();
}

void Nv2a::wake_pusher() {
    // seq_cst pairs with the pusher's sleeping_/doorbell_ handshake: either it sees the bell, or we see it asleep.
    if (!sleeping_.load(std::memory_order_seq_cst)) return;
    kick_ns_.store(uint64_t(steady_ns()), std::memory_order_relaxed);   // IdleStats wake latency
    // Parked on the doorbell word: an address wake, async-signal-safe, so the MMIO fault handler wakes it as well.
    if (park_.load(std::memory_order_acquire)) {
        addr::wake_all(doorbell_);
        return;
    }
    // A condition-variable notify is not async-signal-safe: from the MMIO fault handler the doorbell bump alone is
    // enough, because the pusher's idle wait is bounded (PusherOptions::idle_sleep_us).
    if (mem::in_mmio_fault()) return;
    { std::lock_guard<std::mutex> lk(wake_mu_); }
    wake_cv_.notify_one();
}

bool Nv2a::quiescent() const {
    if (!async_.load(std::memory_order_acquire)) return true;
    return !runnable_.load(std::memory_order_acquire);
}

int64_t Nv2a::ms_since_progress() const {
    return (steady_ns() - int64_t(last_progress_ns_.load(std::memory_order_relaxed))) / 1'000'000;
}

const char* Nv2a::watchdog_reason(int64_t stall_ms) const {
    if (!async_.load(std::memory_order_acquire)) return nullptr;
    if (runaways_.load(std::memory_order_relaxed) != runaways_at_start_.load(std::memory_order_relaxed)) return "runaway";
    if (stall_ms > 0 && runnable_.load(std::memory_order_acquire) && ms_since_progress() >= stall_ms) return "stall";
    return nullptr;
}

void Nv2a::fallback_to_sync() {
    if (!thread_.joinable() && !async_.load(std::memory_order_acquire)) return;
    stop_pusher();   // joins; tap deferral off; async_ false, so resume() parses synchronously from here on
    fallbacks_.fetch_add(1, std::memory_order_relaxed);
    // Words the pusher left between GET and PUT: parse them now, as the guest's next register write would (a guest
    // polling GET without writing a register would otherwise wait forever). A parked runaway stays parked.
    run_pusher();
}

bool Nv2a::wait_quiescent(int64_t max_wall_ns) {
    if (quiescent()) return true;
    if (max_wall_ns <= 0) return false;
    const int64_t end = steady_ns() + max_wall_ns;
    waiters_.fetch_add(1, std::memory_order_seq_cst);
    // A short spin with the CPU's pause hint (a chunk often ends within a few microseconds), then a wait on prog_cv_
    // for the rest of the budget: the pusher notifies after every chunk while waiters_ is non-zero (and stop_pusher
    // does), and the predicate is checked under prog_mu_, so no notification is lost. The scheduler calls this with
    // 1 ms while the guest has nothing to run and the pusher is busy, e.g. for the whole render wait after a flip; it
    // used to yield 64 times and then wake every 100 us to re-check (rc6 console: the guest's hottest PCs were the
    // kernel's sleep/yield and condition-variable stubs).
    for (unsigned spins = 0; spins < 64; ++spins) {
        if (quiescent()) break;
#if defined(__aarch64__)
        __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
    bool ok = quiescent();
    if (!ok) {
        const int64_t now = steady_ns();
        if (now < end) {
            std::unique_lock<std::mutex> lk(prog_mu_);
            ok = prog_cv_.wait_for(lk, std::chrono::nanoseconds(end - now), [this] { return quiescent(); });
        }
    }
    waiters_.fetch_sub(1, std::memory_order_seq_cst);
    return ok;
}

bool Nv2a::idle_racy() const {  // diagnostics (crash log, live summary): never takes the lock
    return get_() == put_() && (fifo(PFIFO_CACHE1_STATUS) & CACHE1_STATUS_LOW_MARK);
}

int Nv2a::pusher_summary(char* buf, std::size_t n) const {
    const bool a = async_.load(std::memory_order_relaxed);
    const int64_t since = a ? (steady_ns() - int64_t(last_progress_ns_.load(std::memory_order_relaxed))) / 1'000'000 : 0;
    // Racy reads of the register file, as live_summary always did.
    return std::snprintf(buf, n, "pusher=%s get=0x%x put=0x%x runnable=%d nop=%d ctx=%d flip=%d acq=%d parked=%d ms_since_progress=%lld",
                         a ? "async" : "sync", unsigned(get_()), unsigned(put_()), runnable_.load(std::memory_order_relaxed) ? 1 : 0,
                         waiting_nop_ ? 1 : 0, waiting_ctx_ ? 1 : 0, waiting_flip_ ? 1 : 0,
                         (fifo(PFIFO_CACHE1_DMA_PUSH) & DMA_PUSH_ACQUIRE) ? 1 : 0, parked_ ? 1 : 0, (long long)since);
}

// One idle period of the pusher thread (from the last chunk to the next kick).
struct Nv2a::Idle {
    uint64_t t0 = 0;       // park mode: when the yields began
    uint64_t t_sleep = 0;  // when the first sleep began
    uint64_t parks = 0;    // sleeps so far
    uint32_t bound = 0;    // park mode: yields allowed before the first sleep
    bool slept = false;    // the first sleep has ended (the yield rate is measured once per idle period)
};

void Nv2a::idle_woke(Idle& st, uint32_t seen) {
    const uint64_t now = uint64_t(steady_ns());
    const bool rang = doorbell_.load(std::memory_order_seq_cst) != seen;
    // A kick stamps kick_ns_ only when it finds the pusher asleep, so a stamp from this sleep is the kick that ended it.
    const uint64_t kick = kick_ns_.load(std::memory_order_relaxed);
    const bool stamped = rang && kick >= st.t_sleep && kick <= now;
    if (stamped) {
        const uint64_t w = now - kick;
        idle_wakes_.fetch_add(1, std::memory_order_relaxed);
        idle_wake_ns_.fetch_add(w, std::memory_order_relaxed);
        uint64_t m = idle_max_wake_ns_.load(std::memory_order_relaxed);
        while (w > m && !idle_max_wake_ns_.compare_exchange_weak(m, w, std::memory_order_relaxed)) {}
    }
    if (park_.load(std::memory_order_relaxed)) {
        // The adaptive bound: yield for about as long as a wake from the park takes (SpinBudget).
        if (!st.slept) idle_budget_.parked(st.bound, st.t_sleep > st.t0 ? st.t_sleep - st.t0 : 0);
        if (stamped) idle_budget_.woke(now - kick);
    }
    st.slept = true;
}

Nv2a::IdleStats Nv2a::idle_stats() const {
    IdleStats s;
    s.spins = idle_spins_.load(std::memory_order_relaxed);
    s.parks = idle_parks_.load(std::memory_order_relaxed);
    s.wakes = idle_wakes_.load(std::memory_order_relaxed);
    s.max_wake_ns = idle_max_wake_ns_.load(std::memory_order_relaxed);
    s.wake_ns = idle_wake_ns_.load(std::memory_order_relaxed);
    s.park = park_.load(std::memory_order_relaxed);
    s.spin_bound = s.park ? idle_budget_.bound() : idle_budget_.max();   // max = idle_spins (at least SpinBudget::kMin)
    return s;
}

void Nv2a::pusher_main() {
    mem::mark_thread_not_guest();  // a fault on this thread is a host bug: the MMIO fault handlers do not decode it
    ngb::prof::mark_thread_not_guest(1);  // its flip and ring-full waits are not the guest's profiler zones
    if (popt_.on_thread_start) popt_.on_thread_start(popt_.user);
    const uint32_t chunk = popt_.chunk_words;
    const bool park = park_.load(std::memory_order_acquire);
    uint32_t seen = 0;
    bool more = false, acq = false;
    unsigned idle = 0, sleeps = 0;
    Idle st;
    // The counters of an idle period, added when it ends (and when the thread stops inside one).
    const auto flush_idle = [&] {
        if (idle) idle_spins_.fetch_add(idle, std::memory_order_relaxed);
        if (st.parks) idle_parks_.fetch_add(st.parks, std::memory_order_relaxed);
        st = Idle{};
    };
    while (!stop_.load(std::memory_order_acquire)) {
        const uint32_t bell = doorbell_.load(std::memory_order_seq_cst);
        if (bell == seen && !more && park) {
            // Adaptive spin-then-park (PusherOptions::park). Yields for about as long as a wake from the park takes
            // (a kick often follows the last chunk within microseconds), then parks on the doorbell word. No lost wake: a kick bumps the bell
            // (seq_cst) and then reads sleeping_; this thread sets sleeping_ and then the kernel compares the bell with
            // `seen` before it blocks. So either the kick sees sleeping_ and wakes the word, or the bell had already
            // moved and the wait returns at once. The bound on the wait is a second line of defence only. Nothing is
            // pending while it parks (get == put, or a stall only a guest register write ends, which is a kick), so a
            // guest polling GET never waits on a parked pusher; an acquire stall is re-checked every acquire_poll_us.
            if (!acq) {
                if (idle == 0 && !st.slept) {
                    st.t0 = uint64_t(steady_ns());
                    st.bound = std::min(idle_budget_.bound(), popt_.idle_spins);
                }
                if (idle < st.bound) {
                    ++idle;
                    std::this_thread::yield();
                    continue;
                }
                if (!st.slept) st.t_sleep = uint64_t(steady_ns());
                ++st.parks;
            }
            const uint64_t us = acq ? popt_.acquire_poll_us : popt_.idle_sleep_us * 16ull;
            sleeping_.store(true, std::memory_order_seq_cst);
            if (!stop_.load(std::memory_order_acquire)) addr::wait(doorbell_, seen, int64_t(us ? us : 1) * 1000);
            sleeping_.store(false, std::memory_order_seq_cst);
            if (!acq) {
                idle_woke(st, seen);
                continue;
            }
            // An acquire poll: fall through to one re-run even though the bell did not ring.
        } else if (bell == seen && !more) {
            // Quiet: yields first, then bounded sleeps on the wake condition variable. An acquire stall re-checks the
            // guest RAM word every acquire_poll_us (the guest satisfies it with a plain store, no register write).
            if (!acq && idle < popt_.idle_spins) {
                ++idle;
                std::this_thread::yield();
                continue;
            }
            const uint64_t us = acq ? popt_.acquire_poll_us : (sleeps++ < 64 ? popt_.idle_sleep_us : popt_.idle_sleep_us * 16u);
            if (!acq) {
                if (!st.slept) st.t_sleep = uint64_t(steady_ns());
                ++st.parks;
            }
            {
                std::unique_lock<std::mutex> lk(wake_mu_);
                sleeping_.store(true, std::memory_order_seq_cst);
                if (doorbell_.load(std::memory_order_seq_cst) == seen && !stop_.load(std::memory_order_acquire))
                    wake_cv_.wait_for(lk, std::chrono::microseconds(us ? us : 1));
                sleeping_.store(false, std::memory_order_seq_cst);
            }
            if (!acq) {
                idle_woke(st, seen);
                continue;
            }
            // An acquire poll: fall through to one re-run even though the bell did not ring.
        }
        polling_ = acq && bell == seen && !more;
        seen = bell;
        flush_idle();   // the idle period ends
        idle = sleeps = 0;
        // Room in the tap's ring for a whole chunk, outside the device lock (a full ring or a hung render thread blocks
        // only this thread). false = cancelled or dropping; the chunk still runs (method() drops by itself).
        if (MethodTap* tap = method_tap()) {
            tap->set_deferred_flip(true);  // the flip wait moves to after_flip(): outside the lock, off the guest thread
            phase_.store(kPhaseReserve, std::memory_order_relaxed);
            (void)tap->reserve(chunk, stop_);
        }
        if (stop_.load(std::memory_order_acquire)) break;
        phase_.store(kPhaseLockWait, std::memory_order_relaxed);
        RunEnd end;
        uint64_t words = 0;
        bool flip, irq_changed, was_runnable;
        {
            SpinGuard g(mu_);
            phase_.store(kPhaseRun, std::memory_order_relaxed);
            was_runnable = runnable_.load(std::memory_order_relaxed);
            irq_changed_ = false;
            const uint64_t w0 = cpu_time_ ? uint64_t(steady_ns()) : 0, c0 = cpu_time_ ? thread_cpu_ns() : 0;
            end = run_pusher_l(chunk, true, &words);
            if (cpu_time_) {
                run_wall_ns_.fetch_add(uint64_t(steady_ns()) - w0, std::memory_order_relaxed);
                run_cpu_ns_.fetch_add(thread_cpu_ns() - c0, std::memory_order_relaxed);
            }
            flip = flip_hit_;
            irq_changed = irq_changed_;
            irq_changed_ = false;
            more = end == RunEnd::Budget || end == RunEnd::Flip;
            acq = end == RunEnd::Blocked && stall_acquire_;
            runnable_.store(more, std::memory_order_release);
        }
        polling_ = false;
        phase_.store(kPhaseOther, std::memory_order_relaxed);
        if (irq_changed && popt_.on_irq_changed) popt_.on_irq_changed(popt_.irq_user);
        if (words || was_runnable != more) {
            progress_.fetch_add(1, std::memory_order_release);
            last_progress_ns_.store(uint64_t(steady_ns()), std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);  // runnable_ store above vs. a waiter's waiters_ increment
        if (waiters_.load(std::memory_order_seq_cst) > 0) {
            std::lock_guard<std::mutex> lk(prog_mu_);
            prog_cv_.notify_all();
        }
        if (flip) {
            if (MethodTap* tap = method_tap()) {
                in_flip_wait_.store(true, std::memory_order_relaxed);
                tap->after_flip(stop_);
                in_flip_wait_.store(false, std::memory_order_relaxed);
            }
        }
    }
    flush_idle();
}

}  // namespace ngb::dev
