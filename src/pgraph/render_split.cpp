// SPDX-License-Identifier: GPL-3.0-or-later
#include "render_split.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "../devices/addr_wait.hpp"
#include "../platform/prof_hooks.hpp"

namespace ngb::pgraph {

namespace {
inline std::int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// Record-thread CPU time; 0 where the C library has no per-thread clock (newlib on the Switch).
inline std::int64_t thread_cpu_us() {
#ifdef CLOCK_THREAD_CPUTIME_ID
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
#else
    return 0;
#endif
}
inline void max_into(std::atomic<std::uint64_t>& a, std::uint64_t v) {
    if (v > a.load(std::memory_order_relaxed)) a.store(v, std::memory_order_relaxed);   // one writer per counter
}
inline void add(std::atomic<std::uint64_t>& a, std::uint64_t v) { a.fetch_add(v, std::memory_order_relaxed); }

constexpr std::uintptr_t kMergeGap = 256;    // VkNvRenderer's ff_ranges(): ranges this close are packed as one
constexpr std::size_t kBlockGap = 264;       // > kMergeGap: blocks the renderer would not merge stay apart
constexpr std::size_t kShrinkBytes = 64u << 10;  // a slot buffer that grew past this is released after use
constexpr int kSpins = 64;
constexpr std::int64_t kWaitNs = 2000000;    // address-wait timeout (a missed wake costs at most this)
}  // namespace

bool render_split_from_env() {
    const char* v = std::getenv("NGB_RENDER_SPLIT");
    return v && v[0] == '1' && v[1] == '\0';
}

struct RenderSplit::Cmd {
    enum Kind : std::uint8_t { kNone, kClear, kClearZs, kDraw, kDrawIndexed, kDrawFf, kDrawVp, kQuality, kCall };
    Kind kind = kNone;
    bool is_flip = false;
    gfx::NvSurface s;
    gfx::NvDrawState st;
    gfx::IRect rect;
    gfx::Vec4 rgba;
    unsigned mask = 0;
    bool depth = false, stencil = false;
    float d = 0.0f;
    std::uint8_t sv = 0;
    gfx::NvQuality q;
    std::vector<gfx::NvVertex> verts;
    std::vector<std::uint32_t> idx;
    std::vector<std::uint32_t> big;     // copied attribute bytes of a draw too large for the arena (4-aligned base)
    std::uint64_t arena_end = 0;        // arena bytes this command holds, up to this position (0: none)
    std::unique_ptr<gfx::NvFfDraw> ff;
    std::unique_ptr<gfx::NvVpDraw> vp;
    std::shared_ptr<const std::vector<std::uint32_t>> prog;
    std::function<void()> fn;
    std::uint64_t bytes = 0;
    std::int64_t posted_us = 0;
};

RenderSplit::RenderSplit(gfx::NvRenderer& target, Options o) : target_(&target), opt_(std::move(o)) {
    std::size_t n = 16;
    while (n < opt_.slots) n <<= 1;
    ring_.reset(new Cmd[n]);
    mask_ = n - 1;
    if (opt_.max_bytes < (1u << 20)) opt_.max_bytes = 1u << 20;
    arena_size_ = std::max<std::size_t>(opt_.arena_bytes, 64u << 10) / 8 * 8;
    arena_.reset(new std::uint64_t[arena_size_ / 8]);
    refresh_caps();
}

RenderSplit::~RenderSplit() { stop(); }

void RenderSplit::refresh_caps() {
    // Stored only on a change: the parse thread reads these per draw, and a store would pull the line off its core.
    const auto set = [](std::atomic<bool>& a, bool v) {
        if (a.load(std::memory_order_relaxed) != v) a.store(v, std::memory_order_relaxed);
    };
    set(gpu_ff_, target_->gpu_ff());
    set(gpu_vp_, target_->gpu_vp());
    set(bc_, target_->texture_bc());
    set(fatal_, target_->fatal());
}

void RenderSplit::start() {
    if (running_.load(std::memory_order_acquire)) return;
    refresh_caps();
    stop_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { run(); });
}

void RenderSplit::stop() {
    if (!running_.load(std::memory_order_acquire)) return;
    drain();
    stop_.store(true, std::memory_order_seq_cst);
    head_seq_.fetch_add(1, std::memory_order_seq_cst);
    dev::addr::wake_all(head_seq_);
    if (thread_.joinable()) thread_.join();
    running_.store(false, std::memory_order_release);
    refresh_caps();
}

// ---- parse thread ----

template <class Pred>
static void wait_for(Pred done, std::atomic<std::uint32_t>& seq, std::atomic<std::uint32_t>& waiting) {
    for (int i = 0; i < kSpins; ++i) {
        if (done()) return;
        std::this_thread::yield();
    }
    while (!done()) {
        waiting.store(1, std::memory_order_seq_cst);
        const std::uint32_t s = seq.load(std::memory_order_seq_cst);
        if (!done()) dev::addr::wait(seq, s, kWaitNs);
        waiting.store(0, std::memory_order_relaxed);
    }
}

void RenderSplit::wait_tail(std::uint64_t until_tail, std::uint64_t* us) {
    if (tail_.load(std::memory_order_acquire) >= until_tail) return;
    ngb::prof::RenderScope phase(ngb::prof::kRenderWait);
    const std::int64_t t0 = now_us();
    wait_for([&] { return tail_.load(std::memory_order_acquire) >= until_tail; }, tail_seq_, parse_waiting_);
    if (us) *us += static_cast<std::uint64_t>(now_us() - t0);
}

RenderSplit::Cmd& RenderSplit::begin(std::uint64_t payload_bytes) {
    const std::uint64_t h = head_.load(std::memory_order_relaxed);
    std::uint64_t waited = 0;
    bool full = false;
    if (h - tail_.load(std::memory_order_acquire) > mask_) {
        full = true;
        wait_tail(h - mask_, &waited);
    }
    // Byte budget: wait for commands to retire while the queue holds more than max_bytes (one oversized command still
    // goes through once the queue is empty).
    while (queued_bytes_.load(std::memory_order_acquire) + payload_bytes > opt_.max_bytes &&
           tail_.load(std::memory_order_acquire) < h) {
        full = true;
        wait_tail(tail_.load(std::memory_order_acquire) + 1, &waited);
    }
    if (full) {
        add(c_full_waits_, 1);
        add(c_full_us_, waited);
    }
    return ring_[h & mask_];
}

void RenderSplit::commit(Cmd& c, bool flip) {
    c.is_flip = flip;
    c.posted_us = flip ? now_us() : 0;
    const std::uint64_t h = head_.load(std::memory_order_relaxed);
    // Everything read from the command is read before it is published (the record thread owns it from then on).
    const std::uint64_t vec_bytes = c.bytes - c.big.size() * 4;   // vectors (copy_attrs counts the attribute bytes)
    const std::uint64_t qb = queued_bytes_.fetch_add(c.bytes, std::memory_order_acq_rel) + c.bytes;
    head_.store(h + 1, std::memory_order_seq_cst);
    if (record_waiting_.load(std::memory_order_seq_cst)) {
        head_seq_.fetch_add(1, std::memory_order_seq_cst);
        dev::addr::wake_all(head_seq_);
    }
    add(c_cmds_, 1);
    add(c_copy_bytes_, vec_bytes);
    const std::uint64_t depth = h + 1 - tail_.load(std::memory_order_acquire);
    max_into(c_depth_max_, depth);
    max_into(c_bytes_max_, qb);
    if (flip) {
        add(c_depth_sum_, depth);
        add(c_depth_samples_, 1);
    }
}

void RenderSplit::drain() {
    if (!running_.load(std::memory_order_acquire)) return;
    const std::uint64_t h = head_.load(std::memory_order_relaxed);
    std::uint64_t us = 0;
    wait_tail(h, &us);
    add(c_drains_, 1);
    add(c_drain_us_, us);
}

std::uint8_t* RenderSplit::arena_alloc(std::size_t n, std::uint64_t* end_pos) {
    n = (n + 7) / 8 * 8;
    std::uint64_t pos = arena_pos_;
    if (pos % arena_size_ + n > arena_size_) pos += arena_size_ - pos % arena_size_;   // no wrap inside a block
    // Room: the block must end before the oldest live byte comes round again. Nothing live (every command holding arena
    // bytes retired): anywhere is free.
    const auto room = [&] {
        const std::uint64_t r = arena_retired_.load(std::memory_order_acquire);
        return r == arena_pos_ || pos + n - r <= arena_size_;
    };
    if (!room()) {
        std::uint64_t waited = 0;
        while (!room()) wait_tail(tail_.load(std::memory_order_acquire) + 1, &waited);
        add(c_full_waits_, 1);
        add(c_full_us_, waited);
    }
    arena_pos_ = pos + n;
    *end_pos = arena_pos_;
    return reinterpret_cast<std::uint8_t*>(arena_.get()) + pos % arena_size_;
}

std::uint64_t RenderSplit::copy_attrs(const std::array<gfx::NvFfAttr, 16>& in, std::array<gfx::NvFfAttr, 16>* out,
                                      Cmd& c) {
    c.arena_end = 0;
    c.big.clear();
    *out = in;
    int order[16], n = 0;
    for (int i = 0; i < 16; ++i) {
        gfx::NvFfAttr& a = (*out)[static_cast<std::size_t>(i)];
        if (a.count && a.data) order[n++] = i;
        else a.data = nullptr;   // never read by the renderer; no guest pointer stays in the command
    }
    if (n == 0) return 0;
    const auto ptr = [&](int i) { return reinterpret_cast<std::uintptr_t>(in[static_cast<std::size_t>(i)].data); };
    std::sort(order, order + n, [&](int a, int b) { return ptr(a) < ptr(b); });
    // The renderer's packing rule (VkNvRenderer ff_ranges): sorted by address, a range starting within 256 bytes of
    // the previous block's end joins it.
    struct Block {
        std::uintptr_t lo, hi;
        std::size_t at;
    } blk[16];
    int group[16];
    int nb = 0;
    for (int k = 0; k < n; ++k) {
        const gfx::NvFfAttr& a = in[static_cast<std::size_t>(order[k])];
        const std::uintptr_t lo = ptr(order[k]), hi = lo + a.bytes;
        if (nb && lo <= blk[nb - 1].hi + kMergeGap) blk[nb - 1].hi = std::max(blk[nb - 1].hi, hi);
        else blk[nb++] = Block{lo, hi, 0};
        group[k] = nb - 1;
    }
    std::size_t off = 0;
    for (int b = 0; b < nb; ++b) {
        off = (off + 3) / 4 * 4 + (blk[b].lo & 3);   // same address modulo 4 as the guest bytes
        blk[b].at = off;
        off += blk[b].hi - blk[b].lo + kBlockGap;
    }
    std::uint8_t* base;
    std::uint64_t counted = 0;
    if (off <= arena_size_ / 2) {
        base = arena_alloc(off, &c.arena_end);
    } else {
        c.big.resize((off + 3) / 4);
        base = reinterpret_cast<std::uint8_t*>(c.big.data());
        counted = c.big.size() * 4;
    }
    for (int b = 0; b < nb; ++b)
        std::memcpy(base + blk[b].at, reinterpret_cast<const void*>(blk[b].lo), blk[b].hi - blk[b].lo);
    for (int k = 0; k < n; ++k) {
        const Block& b = blk[group[k]];
        (*out)[static_cast<std::size_t>(order[k])].data = base + b.at + (ptr(order[k]) - b.lo);
    }
    add(c_copy_bytes_, off);
    return counted;
}

void RenderSplit::clear(const gfx::NvSurface& s, const gfx::IRect& rect, const gfx::Vec4& rgba, unsigned channel_mask) {
    if (!running()) return target_->clear(s, rect, rgba, channel_mask);
    Cmd& c = begin(0);
    c.kind = Cmd::kClear;
    c.s = s;
    c.rect = rect;
    c.rgba = rgba;
    c.mask = channel_mask;
    c.bytes = 0;
    commit(c, false);
}

void RenderSplit::clear_zs(const gfx::NvSurface& s, const gfx::IRect& rect, bool depth, float d, bool stencil, std::uint8_t st) {
    if (!running()) return target_->clear_zs(s, rect, depth, d, stencil, st);
    Cmd& c = begin(0);
    c.kind = Cmd::kClearZs;
    c.s = s;
    c.rect = rect;
    c.depth = depth;
    c.d = d;
    c.stencil = stencil;
    c.sv = st;
    c.bytes = 0;
    commit(c, false);
}

void RenderSplit::draw(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& tris) {
    if (!running()) return target_->draw(s, st, tris);
    Cmd& c = begin(tris.size() * sizeof(gfx::NvVertex));
    c.kind = Cmd::kDraw;
    c.s = s;
    c.st = st;
    c.verts.assign(tris.begin(), tris.end());
    c.bytes = tris.size() * sizeof(gfx::NvVertex);
    commit(c, false);
}

void RenderSplit::draw_indexed(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& verts,
                               const std::vector<std::uint32_t>& idx) {
    if (!running()) return target_->draw_indexed(s, st, verts, idx);
    const std::uint64_t bytes = verts.size() * sizeof(gfx::NvVertex) + idx.size() * 4;
    Cmd& c = begin(bytes);
    c.kind = Cmd::kDrawIndexed;
    c.s = s;
    c.st = st;
    c.verts.assign(verts.begin(), verts.end());
    c.idx.assign(idx.begin(), idx.end());
    c.bytes = bytes;
    commit(c, false);
}

void RenderSplit::draw_ff(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvFfDraw& d) {
    if (!running()) return target_->draw_ff(s, st, d);
    Cmd& c = begin(d.idx ? d.idx->size() * 4 : 0);
    c.kind = Cmd::kDrawFf;
    c.s = s;
    c.st = st;
    if (!c.ff) c.ff.reset(new gfx::NvFfDraw);
    c.ff->vertices = d.vertices;
    c.ff->state = d.state;
    c.ff->variant = d.variant;
    c.ff->idx = nullptr;   // set to c.idx when executed
    std::uint64_t bytes = copy_attrs(d.attr, &c.ff->attr, c);
    if (d.idx) c.idx.assign(d.idx->begin(), d.idx->end());
    c.verts.clear();
    c.bytes = bytes + c.idx.size() * 4;
    if (!d.idx) c.kind = Cmd::kNone;   // the renderer draws nothing without indices
    commit(c, false);
}

void RenderSplit::draw_vp(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvVpDraw& d) {
    if (!running()) return target_->draw_vp(s, st, d);
    Cmd& c = begin(d.idx ? d.idx->size() * 4 : 0);
    c.kind = Cmd::kDrawVp;
    c.s = s;
    c.st = st;
    if (!c.vp) c.vp.reset(new gfx::NvVpDraw);
    c.vp->vertices = d.vertices;
    c.vp->state = d.state;
    c.vp->program_hash = d.program_hash;
    c.vp->const_gen = d.const_gen;
    c.vp->idx = nullptr;
    c.vp->program = nullptr;   // set from c.prog when executed
    if (d.program) {
        if (!(d.program_hash && d.program_hash == last_prog_hash_ && last_prog_)) {
            last_prog_ = std::make_shared<const std::vector<std::uint32_t>>(d.program, d.program + gfx::kNvVpProgramWords);
            last_prog_hash_ = d.program_hash;
            add(c_copy_bytes_, gfx::kNvVpProgramWords * 4);
        }
        c.prog = last_prog_;
    } else {
        c.prog.reset();
    }
    std::uint64_t bytes = copy_attrs(d.attr, &c.vp->attr, c);
    if (d.idx) c.idx.assign(d.idx->begin(), d.idx->end());
    c.verts.clear();
    c.bytes = bytes + c.idx.size() * 4;
    if (!d.idx || !d.program) c.kind = Cmd::kNone;   // the renderer draws nothing without both
    commit(c, false);
}

void RenderSplit::set_quality(const gfx::NvQuality& q) {
    if (!running()) return target_->set_quality(q);
    Cmd& c = begin(0);
    c.kind = Cmd::kQuality;
    c.q = q;
    c.bytes = 0;
    commit(c, false);
}

bool RenderSplit::read(const gfx::NvSurface& s, gfx::Image* out) {
    drain();   // a readback the caller needs now: every queued draw first, then the target on this thread
    return target_->read(s, out);
}

void RenderSplit::post(std::function<void()> fn) {
    if (!running()) {
        if (fn) fn();
        return;
    }
    Cmd& c = begin(0);
    c.kind = Cmd::kCall;
    c.fn = std::move(fn);
    c.bytes = 0;
    commit(c, false);
}

void RenderSplit::flip(std::function<void()> fn) {
    if (!running()) {
        if (fn) fn();
        return;
    }
    Cmd& c = begin(0);
    c.kind = Cmd::kCall;
    c.fn = std::move(fn);
    c.bytes = 0;
    commit(c, true);
    ++flips_posted_;
    if (flips_posted_ > opt_.frames_ahead) {
        const std::uint64_t need = flips_posted_ - opt_.frames_ahead;
        if (flips_done_.load(std::memory_order_acquire) < need) {
            ngb::prof::RenderScope phase(ngb::prof::kRenderWait);
            const std::int64_t t0 = now_us();
            wait_for([&] { return flips_done_.load(std::memory_order_acquire) >= need; }, tail_seq_, parse_waiting_);
            add(c_flip_waits_, 1);
            add(c_flip_us_, static_cast<std::uint64_t>(now_us() - t0));
        }
    }
}

// ---- record thread ----

void RenderSplit::exec(Cmd& c) {
    switch (c.kind) {
        case Cmd::kClear: target_->clear(c.s, c.rect, c.rgba, c.mask); break;
        case Cmd::kClearZs: target_->clear_zs(c.s, c.rect, c.depth, c.d, c.stencil, c.sv); break;
        case Cmd::kDraw: target_->draw(c.s, c.st, c.verts); break;
        case Cmd::kDrawIndexed: target_->draw_indexed(c.s, c.st, c.verts, c.idx); break;
        case Cmd::kDrawFf:
            c.ff->idx = &c.idx;
            target_->draw_ff(c.s, c.st, *c.ff);
            break;
        case Cmd::kDrawVp:
            c.vp->idx = &c.idx;
            c.vp->program = c.prog->data();
            target_->draw_vp(c.s, c.st, *c.vp);
            break;
        case Cmd::kQuality: target_->set_quality(c.q); break;
        case Cmd::kCall:
            if (c.fn) c.fn();
            break;
        case Cmd::kNone: break;
    }
}

void RenderSplit::run() {
    ngb::prof::mark_thread_record();
    if (opt_.on_record_thread) opt_.on_record_thread();
    std::uint64_t t = tail_.load(std::memory_order_relaxed);
    // Busy time is taken per run of commands (from leaving idle to the next idle wait or flip), not per command: the
    // clocks (a per-thread CPU clock is a system call on some hosts) would otherwise cost more than a small draw.
    std::int64_t w0 = now_us(), c0 = thread_cpu_us();
    const auto close_span = [&] {
        const std::int64_t w = now_us(), cpu = thread_cpu_us();
        add(c_busy_us_, static_cast<std::uint64_t>(w - w0));
        add(c_cpu_us_, static_cast<std::uint64_t>(cpu - c0));
        w0 = w;
        c0 = cpu;
        return w;
    };
    for (;;) {
        if (head_.load(std::memory_order_acquire) == t) {
            if (stop_.load(std::memory_order_acquire)) break;
            const std::int64_t i0 = close_span();
            wait_for([&] { return head_.load(std::memory_order_acquire) != t || stop_.load(std::memory_order_acquire); },
                     head_seq_, record_waiting_);
            w0 = now_us();
            c0 = thread_cpu_us();
            add(c_idle_us_, static_cast<std::uint64_t>(w0 - i0));
            continue;
        }
        Cmd& c = ring_[t & mask_];
        const bool flip = c.is_flip;
        if (flip) close_span();   // the flip's present reads the counters (frame log): they cover the frame's draws
        {
            ngb::prof::RenderScope phase(c.kind == Cmd::kCall ? ngb::prof::kSubmit : ngb::prof::kRecord);
            exec(c);
        }
        refresh_caps();
        if (flip) {
            const std::int64_t w1 = now_us();
            const std::uint64_t lag = static_cast<std::uint64_t>(w1 - c.posted_us);
            add(c_lag_sum_, lag);
            max_into(c_lag_max_, lag);
        }
        // Release what the command holds (textures, the program copy, the present closure) before the slot is reused.
        c.fn = nullptr;
        for (gfx::NvTexStage& st : c.st.stages) st.tex.reset();
        c.prog.reset();
        c.big.clear();
        if (c.big.capacity() * 4 > kShrinkBytes) std::vector<std::uint32_t>().swap(c.big);
        if (c.idx.capacity() * 4 > kShrinkBytes) std::vector<std::uint32_t>().swap(c.idx);
        if (c.verts.capacity() * sizeof(gfx::NvVertex) > kShrinkBytes) std::vector<gfx::NvVertex>().swap(c.verts);
        c.kind = Cmd::kNone;
        queued_bytes_.fetch_sub(c.bytes, std::memory_order_acq_rel);
        if (c.arena_end) arena_retired_.store(c.arena_end, std::memory_order_release);   // in order: monotonic
        c.arena_end = 0;
        if (flip) flips_done_.fetch_add(1, std::memory_order_release);
        ++t;
        tail_.store(t, std::memory_order_seq_cst);
        if (parse_waiting_.load(std::memory_order_seq_cst)) {
            tail_seq_.fetch_add(1, std::memory_order_seq_cst);
            dev::addr::wake_all(tail_seq_);
        }
    }
}

RenderSplit::Counters RenderSplit::counters() const {
    Counters c;
    const auto ld = [](const std::atomic<std::uint64_t>& a) { return a.load(std::memory_order_relaxed); };
    c.cmds = ld(c_cmds_);
    c.flips = ld(flips_done_);
    c.drains = ld(c_drains_);
    c.depth_max = ld(c_depth_max_);
    c.bytes_max = ld(c_bytes_max_);
    c.depth_sum = ld(c_depth_sum_);
    c.depth_samples = ld(c_depth_samples_);
    c.copy_bytes = ld(c_copy_bytes_);
    c.parse_full_waits = ld(c_full_waits_);
    c.parse_full_us = ld(c_full_us_);
    c.parse_flip_waits = ld(c_flip_waits_);
    c.parse_flip_us = ld(c_flip_us_);
    c.parse_drain_us = ld(c_drain_us_);
    c.record_busy_us = ld(c_busy_us_);
    c.record_cpu_us = ld(c_cpu_us_);
    c.record_idle_us = ld(c_idle_us_);
    c.lag_us_sum = ld(c_lag_sum_);
    c.lag_us_max = ld(c_lag_max_);
    return c;
}

}  // namespace ngb::pgraph
