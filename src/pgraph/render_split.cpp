// SPDX-License-Identifier: GPL-3.0-or-later
#include "render_split.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "../devices/addr_wait.hpp"
#include "../gfx/vtx_index.hpp"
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
// Every counter has one writer: a load and a store, no read-modify-write (an exclusive-monitor loop on the A57).
inline void max_into(std::atomic<std::uint64_t>& a, std::uint64_t v) {
    if (v > a.load(std::memory_order_relaxed)) a.store(v, std::memory_order_relaxed);
}
inline void add(std::atomic<std::uint64_t>& a, std::uint64_t v) {
    a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}
constexpr std::size_t kChunk = 16;           // words per state-block delta chunk

constexpr std::uintptr_t kMergeGap = 256;    // VkNvRenderer's ff_ranges(): ranges this close are packed as one
constexpr std::size_t kBlockGap = 264;       // > kMergeGap: blocks the renderer would not merge stay apart
constexpr std::size_t kShrinkBytes = 64u << 10;  // a slot buffer that grew past this is released after use
constexpr int kSpins = 64;
constexpr std::int64_t kWaitNs = 2000000;    // address-wait timeout (a missed wake costs at most this)
}  // namespace

const char* RenderSplit::fallback_name(Fallback f) {
    switch (f) {
        case Fallback::kRecordBusy: return "record_busy";
        case Fallback::kQueueStalls: return "queue_stalls";
        case Fallback::kNone: break;
    }
    return "none";
}

bool render_split_from_env() {
    const char* v = std::getenv("NGB_RENDER_SPLIT");
    return !(v && v[0] == '0' && v[1] == '\0');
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
    std::uint64_t ring_end = 0;         // upload-ring bytes the draw names, up to this position (0: none)
    gfx::NvRingRef ring;                // where the draw's bytes are (attributes and list in the upload ring)
    gfx::NvIndexGen gen;                // the index description handed on (gidx always null)
    bool use_idx = false;               // the list is in `idx`
    // FF / VP draws: the draw minus its state block, which travels as chunk deltas (patch: npatch x [chunk, 16 words]).
    std::array<gfx::NvFfAttr, 16> attr;
    std::uint32_t vertices = 0;
    gfx::NvFfVariant variant;
    std::uint64_t program_hash = 0, const_gen = 0;
    const std::uint32_t* patch = nullptr;
    std::uint32_t npatch = 0;
    std::shared_ptr<const std::vector<std::uint32_t>> prog;
    std::function<void()> fn;
    std::uint64_t bytes = 0;
    std::int64_t posted_us = 0;
};

RenderSplit::RenderSplit(gfx::NvRenderer& target, Options o) : target_(&target), opt_(std::move(o)) {
    if (const char* e = std::getenv("NGB_SPLIT_RETRY_MS")) opt_.retry_ms = static_cast<std::uint32_t>(std::strtoul(e, nullptr, 10));
    // Test knob (harness: forces fallbacks and restarts to compare frames): NGB_SPLIT_WATCH=<watch_ms>:<min_fps>:<busy_pct>.
    if (const char* e = std::getenv("NGB_SPLIT_WATCH")) {
        char* end = nullptr;
        const unsigned long ms = std::strtoul(e, &end, 10);
        const double fps = *end == ':' ? std::strtod(end + 1, &end) : -1.0;
        if (fps >= 0 && *end == ':') {
            opt_.watch_ms = static_cast<std::uint32_t>(ms);
            opt_.min_fps = fps;
            opt_.busy_pct = static_cast<unsigned>(std::strtoul(end + 1, nullptr, 10));
        }
    }
    std::size_t n = 16;
    while (n < opt_.slots) n <<= 1;
    ring_.reset(new Cmd[n]);
    mask_ = n - 1;
    if (opt_.max_bytes < (1u << 20)) opt_.max_bytes = 1u << 20;
    arena_size_ = std::max<std::size_t>(opt_.arena_bytes, 64u << 10) / 8 * 8;
    arena_.reset(new std::uint64_t[arena_size_ / 8]);
    rec_ff_.reset(new gfx::NvFfDraw);
    rec_vp_.reset(new gfx::NvVpDraw);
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
    set(movie_, target_->texture_movie());
    set(fatal_, target_->fatal());
}

void RenderSplit::start() {
    if (running_.load(std::memory_order_acquire)) return;
    refresh_caps();
    // The upload ring (taken once, on the owner's thread before the record thread exists). NGB_SPLIT_RING=0: none;
    // NGB_SPLIT_RING=<n>: n MiB instead of Options::ring_bytes.
    if (!uring_.size) {
        std::size_t bytes = opt_.ring_bytes;
        if (const char* e = std::getenv("NGB_SPLIT_RING")) bytes = std::strtoull(e, nullptr, 10) << 20;
        if (bytes) uring_ = target_->upload_ring(bytes);
    }
    ring_gen_ = uring_.size != 0 && target_->index_gen();
    stop_.store(false, std::memory_order_relaxed);
    win_t0_ = 0;
    bad_run_ = good_run_ = 0;
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { run(); });
}

void RenderSplit::stop() {
    // The owner's stop ends an automatic fallback's probation too: poll() does not start the split again.
    if (auto_inline_.exchange(false, std::memory_order_acq_rel)) {
        add(c_inline_us_, static_cast<std::uint64_t>(now_us() - inline_t0_.load(std::memory_order_relaxed)));
        fallback_.store(0, std::memory_order_relaxed);
    }
    halt();
}

void RenderSplit::halt() {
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
    if (h - tail_cache_ > mask_) {
        tail_cache_ = tail_.load(std::memory_order_acquire);
        if (h - tail_cache_ > mask_) {
            full = true;
            wait_tail(h - mask_, &waited);
            max_into(c_depth_max_, mask_ + 1);
        }
    }
    // Byte budget: wait for commands to retire while the queue holds more than max_bytes (one oversized command still
    // goes through once the queue is empty).
    if (bytes_pushed_ - retired_cache_ + payload_bytes > opt_.max_bytes) {
        for (;;) {
            retired_cache_ = bytes_retired_.load(std::memory_order_acquire);
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (bytes_pushed_ - retired_cache_ + payload_bytes <= opt_.max_bytes || tail_cache_ >= h) break;
            full = true;
            wait_tail(tail_cache_ + 1, &waited);
        }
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
    bytes_pushed_ += c.bytes;
    head_.store(h + 1, std::memory_order_seq_cst);
    if (record_waiting_.load(std::memory_order_seq_cst)) {
        head_seq_.fetch_add(1, std::memory_order_seq_cst);
        dev::addr::wake_all(head_seq_);
    }
    add(c_cmds_, 1);
    add(c_copy_bytes_, vec_bytes);
    // Depth and bytes queued: sampled at flips (fresh positions), and the full waits above.
    if (flip) {
        tail_cache_ = tail_.load(std::memory_order_acquire);
        retired_cache_ = bytes_retired_.load(std::memory_order_acquire);
        const std::uint64_t depth = h + 1 - tail_cache_;
        max_into(c_depth_max_, depth);
        max_into(c_bytes_max_, bytes_pushed_ - retired_cache_);
        add(c_depth_sum_, depth);
        add(c_depth_samples_, 1);
        if (ngb::etrace::on()) ngb::etrace::g_render_queue_depth.store(static_cast<std::uint32_t>(depth), std::memory_order_relaxed);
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
        const auto fits = [&](std::uint64_t r) { return r == arena_pos_ || pos + n - r <= arena_size_; };
        if (fits(arena_cache_)) return true;
        arena_cache_ = arena_retired_.load(std::memory_order_acquire);
        return fits(arena_cache_);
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

std::uint8_t* RenderSplit::ring_alloc(std::size_t n, std::uint64_t* end_pos) {
    n = (n + 7) / 8 * 8;
    if (n > uring_.size / 4) return nullptr;   // a draw this big copies (the ring keeps room for several frames)
    std::uint64_t pos = ring_pos_;
    if (pos % uring_.size + n > uring_.size) pos += uring_.size - pos % uring_.size;   // no wrap inside a block
    // Room as in arena_alloc, against the position the GPU has finished with; never waits.
    const auto fits = [&](std::uint64_t r) { return r == ring_pos_ || pos + n - r <= uring_.size; };
    if (!fits(ring_cache_)) {
        ring_cache_ = ring_retired_.load(std::memory_order_acquire);
        if (!fits(ring_cache_)) {
            add(c_ring_misses_, 1);
            return nullptr;
        }
    }
    ring_pos_ = pos + n;
    *end_pos = ring_pos_;
    add(c_ring_bytes_, n);
    return uring_.map + pos % uring_.size;
}

std::uint64_t RenderSplit::copy_attrs(const std::array<gfx::NvFfAttr, 16>& in, Cmd& c, std::size_t idx_bytes,
                                      std::uint32_t** idx_at) {
    c.big.clear();
    c.ring = gfx::NvRingRef{};
    c.ring_end = 0;
    if (idx_at) *idx_at = nullptr;
    std::array<gfx::NvFfAttr, 16>* out = &c.attr;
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
    std::uint8_t* base = nullptr;
    std::uint64_t counted = 0;
    const std::size_t idx_off = (off + 3) / 4 * 4;
    if (uring_.size && (base = ring_alloc(idx_off + idx_bytes, &c.ring_end)) != nullptr) {
        c.ring.in_ring = true;
        if (idx_at && idx_bytes) *idx_at = reinterpret_cast<std::uint32_t*>(base + idx_off);
    } else if (off <= arena_size_ / 2) {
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
    if (!c.ring.in_ring) add(c_copy_bytes_, off);
    return counted;
}

void RenderSplit::place_indices(const std::vector<std::uint32_t>* idx, const gfx::NvIndexGen& gen, std::uint32_t* ring_at,
                                Cmd& c) {
    c.gen = gfx::NvIndexGen{};
    c.use_idx = false;
    if (ring_at) {   // the list goes into the ring once: Kelvin's list copied, or built from the description
        if (idx) {
            std::memcpy(ring_at, idx->data(), idx->size() * 4);
            c.gen.count = idx->size();
        } else {
            c.gen.prim = gen.prim;
            c.gen.n = gen.n;
            c.gen.count = gfx::vtx::tri_list(gen.prim, gen.n, gen.gidx, gen.base, ring_at);
        }
        c.ring.ring_idx = ring_at;
        return;
    }
    if (idx) {
        c.idx.assign(idx->begin(), idx->end());
        c.use_idx = true;
    } else if (!gen.gidx && gen.prim == gfx::vtx::kTriangles) {   // sequential: the renderer draws it without indices
        c.gen.prim = gen.prim;
        c.gen.n = gen.n;
        c.gen.count = gen.count;
    } else {   // the guest indices are valid for this call only: the list is built now
        c.idx.resize(gen.count);
        c.idx.resize(gfx::vtx::tri_list(gen.prim, gen.n, gen.gidx, gen.base, c.idx.data()));
        c.use_idx = true;
    }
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

template <std::size_t W>
void RenderSplit::delta(const std::array<std::uint32_t, W>& in, std::array<std::uint32_t, W>* shadow,
                        std::size_t first_chunk, std::size_t chunks, Cmd& c) {
    std::uint32_t changed[(W + kChunk - 1) / kChunk];
    std::uint32_t n = 0;
    for (std::size_t k = first_chunk; k < chunks; ++k) {
        const std::size_t at = k * kChunk, len = std::min(kChunk, W - at);
        if (std::memcmp(in.data() + at, shadow->data() + at, len * 4) != 0) changed[n++] = static_cast<std::uint32_t>(k);
    }
    c.npatch = n;
    c.patch = nullptr;
    if (!n) return;
    std::uint32_t* p = reinterpret_cast<std::uint32_t*>(arena_alloc(n * (kChunk + 1) * 4, &c.arena_end));
    c.patch = p;
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::size_t at = changed[i] * kChunk, len = std::min(kChunk, W - at);
        *p++ = changed[i];
        std::memcpy(p, in.data() + at, len * 4);
        std::memcpy(shadow->data() + at, in.data() + at, len * 4);
        p += kChunk;
    }
    add(c_state_bytes_, n * (kChunk + 1) * 4);
    add(c_copy_bytes_, n * (kChunk + 1) * 4);
}

namespace {
// Ring bytes a raw draw's list needs: Kelvin's list, or the one its description builds (none when sequential).
std::size_t list_bytes(const std::vector<std::uint32_t>* idx, const gfx::NvIndexGen& gen) {
    if (idx) return idx->size() * 4;
    return !gen.gidx && gen.prim == gfx::vtx::kTriangles ? 0 : gen.count * 4;
}
template <std::size_t W>
void apply_patch(const std::uint32_t* p, std::uint32_t n, std::array<std::uint32_t, W>* to) {
    for (std::uint32_t i = 0; i < n; ++i, p += kChunk + 1) {
        const std::size_t at = static_cast<std::size_t>(p[0]) * kChunk;
        std::memcpy(to->data() + at, p + 1, std::min(kChunk, W - at) * 4);
    }
}
}  // namespace

void RenderSplit::draw_ff(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvFfDraw& d) {
    if (!running()) return target_->draw_ff(s, st, d);
    const std::size_t icount = d.idx ? d.idx->size() : d.gen.count;
    Cmd& c = begin(icount * 4);
    c.s = s;
    c.st = st;
    c.verts.clear();
    c.arena_end = 0;
    c.ring_end = 0;
    if (icount == 0) {   // the renderer draws nothing without indices (and the state block is left as the record thread has it)
        c.kind = Cmd::kNone;
        c.npatch = 0;
        c.big.clear();
        c.idx.clear();
        c.bytes = 0;
        commit(c, false);
        return;
    }
    c.kind = Cmd::kDrawFf;
    c.vertices = d.vertices;
    c.variant = d.variant;
    delta(d.state, &ff_shadow_, 0, (gfx::kNvFfStateWords + kChunk - 1) / kChunk, c);
    std::uint32_t* ring_idx = nullptr;
    const std::uint64_t bytes = copy_attrs(d.attr, c, list_bytes(d.idx, d.gen), &ring_idx);
    place_indices(d.idx, d.gen, ring_idx, c);
    c.bytes = bytes + (c.use_idx ? c.idx.size() * 4 : 0);
    commit(c, false);
}

void RenderSplit::draw_vp(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvVpDraw& d) {
    if (!running()) return target_->draw_vp(s, st, d);
    const std::size_t icount = d.idx ? d.idx->size() : d.gen.count;
    Cmd& c = begin(icount * 4);
    c.s = s;
    c.st = st;
    c.verts.clear();
    c.arena_end = 0;
    c.ring_end = 0;
    if (icount == 0 || !d.program) {   // the renderer draws nothing without both
        c.kind = Cmd::kNone;
        c.npatch = 0;
        c.prog.reset();
        c.big.clear();
        c.idx.clear();
        c.bytes = 0;
        commit(c, false);
        return;
    }
    c.kind = Cmd::kDrawVp;
    c.vertices = d.vertices;
    c.program_hash = d.program_hash;
    c.const_gen = d.const_gen;
    if (!(d.program_hash && d.program_hash == last_prog_hash_ && last_prog_)) {
        last_prog_ = std::make_shared<const std::vector<std::uint32_t>>(d.program, d.program + gfx::kNvVpProgramWords);
        last_prog_hash_ = d.program_hash;
        add(c_copy_bytes_, gfx::kNvVpProgramWords * 4);
    }
    c.prog = last_prog_;
    // An equal non-zero constant generation means equal constants (NvVpDraw::const_gen): only the header chunks are
    // compared then (the chunk that straddles the header's end compares its constant words too).
    const std::size_t all = (gfx::kNvVpStateWords + kChunk - 1) / kChunk;
    const bool same_consts = d.const_gen != 0 && d.const_gen == vp_shadow_gen_;
    delta(d.state, &vp_shadow_, 0, same_consts ? (gfx::kNvVpHeaderWords + kChunk - 1) / kChunk : all, c);
    vp_shadow_gen_ = d.const_gen;
    std::uint32_t* ring_idx = nullptr;
    const std::uint64_t bytes = copy_attrs(d.attr, c, list_bytes(d.idx, d.gen), &ring_idx);
    place_indices(d.idx, d.gen, ring_idx, c);
    c.bytes = bytes + (c.use_idx ? c.idx.size() * 4 : 0);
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
    max_into(c_ahead_max_, flips_posted_ - flips_done_.load(std::memory_order_acquire));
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
    watch();
}

void RenderSplit::watch() {
    if (!opt_.watch_ms) return;
    const std::int64_t t = now_us();
    const auto busy = [&] { return c_busy_us_.load(std::memory_order_relaxed); };
    if (!win_t0_) {
        win_t0_ = t;
        win_flips0_ = flips_posted_;
        win_busy0_ = busy();
        win_full0_ = c_full_us_.load(std::memory_order_relaxed);
        win_present0_ = c_flip_exec_sum_.load(std::memory_order_relaxed);
        return;
    }
    const std::int64_t span = t - win_t0_;
    if (span < static_cast<std::int64_t>(opt_.watch_ms) * 1000) return;
    // The record thread's busy time is closed at each flip it starts, so it covers this window's flips but the last.
    // Its work is that time without the presents (they wait for the GPU: Options::watch_ms).
    const double fps = static_cast<double>(flips_posted_ - win_flips0_) * 1e6 / static_cast<double>(span);
    const std::uint64_t b = busy() - win_busy0_, pres = c_flip_exec_sum_.load(std::memory_order_relaxed) - win_present0_;
    const std::uint64_t work = b > pres ? b - pres : 0, full = c_full_us_.load(std::memory_order_relaxed) - win_full0_;
    Fallback why = Fallback::kNone;
    if (fps < opt_.min_fps && work * 100 >= static_cast<std::uint64_t>(span) * opt_.busy_pct) why = Fallback::kRecordBusy;
    else if (full * 100 >= static_cast<std::uint64_t>(span) * opt_.stall_pct) why = Fallback::kQueueStalls;
    win_t0_ = 0;   // the next flip starts a new window
    if (why == Fallback::kNone) {
        bad_run_ = 0;
        if (++good_run_ >= opt_.healthy_windows) retry_level_ = 0;   // healthy again: the next fallback is a short one
        return;
    }
    good_run_ = 0;
    add(c_bad_windows_, 1);
    if (++bad_run_ < opt_.bad_windows) return;   // one bad window is a transient (a compile, a load)
    bad_run_ = 0;
    fallback_.store(static_cast<std::uint8_t>(why), std::memory_order_relaxed);
    last_fallback_.store(static_cast<std::uint8_t>(why), std::memory_order_relaxed);
    add(c_fallbacks_, 1);
    // Inline for retry_ms, doubled for each fallback since the split was last healthy.
    std::uint64_t hold = opt_.retry_ms;
    for (unsigned i = 0; i < retry_level_ && hold < opt_.retry_max_ms; ++i) hold *= 2;
    if (hold > opt_.retry_max_ms && opt_.retry_max_ms >= opt_.retry_ms) hold = opt_.retry_max_ms;
    if (retry_level_ < 16) ++retry_level_;
    retry_at_ = t + static_cast<std::int64_t>(hold) * 1000;
    inline_t0_.store(t, std::memory_order_relaxed);
    auto_inline_.store(true, std::memory_order_release);
    halt();   // drains (this frame's present runs first) and joins; every later call goes straight to the target
}

bool RenderSplit::poll() {
    if (running_.load(std::memory_order_acquire)) return true;
    if (!opt_.retry_ms || !auto_inline_.load(std::memory_order_acquire)) return false;
    const std::int64_t t = now_us();
    if (t < retry_at_) return false;
    auto_inline_.store(false, std::memory_order_release);
    add(c_inline_us_, static_cast<std::uint64_t>(t - inline_t0_.load(std::memory_order_relaxed)));
    fallback_.store(0, std::memory_order_relaxed);
    add(c_restarts_, 1);
    start();
    return true;
}

// ---- record thread ----

void RenderSplit::exec(Cmd& c) {
    switch (c.kind) {
        case Cmd::kClear: target_->clear(c.s, c.rect, c.rgba, c.mask); break;
        case Cmd::kClearZs: target_->clear_zs(c.s, c.rect, c.depth, c.d, c.stencil, c.sv); break;
        case Cmd::kDraw: target_->draw(c.s, c.st, c.verts); break;
        case Cmd::kDrawIndexed: target_->draw_indexed(c.s, c.st, c.verts, c.idx); break;
        case Cmd::kDrawFf: {
            gfx::NvFfDraw& f = *rec_ff_;
            apply_patch(c.patch, c.npatch, &f.state);
            f.attr = c.attr;
            f.vertices = c.vertices;
            f.variant = c.variant;
            f.idx = c.use_idx ? &c.idx : nullptr;
            f.gen = c.gen;
            f.ring = c.ring;
            target_->draw_ff(c.s, c.st, f);
            break;
        }
        case Cmd::kDrawVp: {
            gfx::NvVpDraw& v = *rec_vp_;
            apply_patch(c.patch, c.npatch, &v.state);
            v.attr = c.attr;
            v.vertices = c.vertices;
            v.program_hash = c.program_hash;
            v.const_gen = c.const_gen;
            v.program = c.prog->data();
            v.idx = c.use_idx ? &c.idx : nullptr;
            v.gen = c.gen;
            v.ring = c.ring;
            target_->draw_vp(c.s, c.st, v);
            break;
        }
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
    std::int64_t prev_flip_done = 0;
    std::uint64_t head = t;   // the parse thread's head as last read: reloaded only once the commands before it are done
    for (;;) {
        if (head == t) head = head_.load(std::memory_order_acquire);
        if (head == t) {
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
        const std::int64_t x0 = flip ? now_us() : 0;
        {
            ngb::prof::RenderScope phase(c.kind == Cmd::kCall ? ngb::prof::kSubmit : ngb::prof::kRecord);
            exec(c);
        }
        refresh_caps();
        if (c.ring_end) {   // the GPU reads these ring bytes until the submit the draw went into completes
            const std::uint64_t serial = target_->gpu_next();
            if (pend_n_ && pend_[(pend_head_ + pend_n_ - 1) % kRingPend].serial == serial) {
                pend_[(pend_head_ + pend_n_ - 1) % kRingPend].end = c.ring_end;
            } else if (pend_n_ < kRingPend) {
                pend_[(pend_head_ + pend_n_) % kRingPend] = RingPend{serial, c.ring_end};
                ++pend_n_;
            } else {   // full (the GPU is far behind): the newest entry covers these bytes too, retired later
                pend_[(pend_head_ + pend_n_ - 1) % kRingPend] = RingPend{serial, c.ring_end};
            }
            c.ring_end = 0;
        }
        retire_ring();
        if (flip) {
            const std::int64_t w1 = now_us();
            const std::uint64_t lag = static_cast<std::uint64_t>(w1 - c.posted_us);
            add(c_lag_sum_, lag);
            max_into(c_lag_max_, lag);
            max_into(c_lag_queue_max_, static_cast<std::uint64_t>(x0 - c.posted_us));
            add(c_flip_exec_sum_, static_cast<std::uint64_t>(w1 - x0));
            max_into(c_flip_exec_max_, static_cast<std::uint64_t>(w1 - x0));
            if (prev_flip_done > c.posted_us) {
                const std::uint64_t prev = static_cast<std::uint64_t>(prev_flip_done - c.posted_us);
                add(c_lag_prev_sum_, prev);
                max_into(c_lag_prev_max_, prev);
                add(c_lag_prev_flips_, 1);
            }
            prev_flip_done = w1;
        }
        // The present closure goes now; the texture and program references stay until the parse thread reuses the slot
        // (its assignment releases them there), so their reference counts never move between the two cores.
        c.fn = nullptr;
        c.big.clear();
        if (c.big.capacity() * 4 > kShrinkBytes) std::vector<std::uint32_t>().swap(c.big);
        if (c.idx.capacity() * 4 > kShrinkBytes) std::vector<std::uint32_t>().swap(c.idx);
        if (c.verts.capacity() * sizeof(gfx::NvVertex) > kShrinkBytes) std::vector<gfx::NvVertex>().swap(c.verts);
        c.kind = Cmd::kNone;
        bytes_retired_.store(bytes_retired_.load(std::memory_order_relaxed) + c.bytes, std::memory_order_release);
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

void RenderSplit::retire_ring() {
    if (!pend_n_) return;
    const std::uint64_t done = target_->gpu_done();
    while (pend_n_ && pend_[pend_head_].serial <= done) {
        ring_retired_.store(pend_[pend_head_].end, std::memory_order_release);   // in order: monotonic
        pend_head_ = (pend_head_ + 1) % kRingPend;
        --pend_n_;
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
    c.state_bytes = ld(c_state_bytes_);
    c.ring_bytes = ld(c_ring_bytes_);
    c.ring_misses = ld(c_ring_misses_);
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
    c.lag_queue_us_max = ld(c_lag_queue_max_);
    c.flip_exec_us_sum = ld(c_flip_exec_sum_);
    c.flip_exec_us_max = ld(c_flip_exec_max_);
    c.lag_prev_us_sum = ld(c_lag_prev_sum_);
    c.lag_prev_us_max = ld(c_lag_prev_max_);
    c.lag_prev_flips = ld(c_lag_prev_flips_);
    c.ahead_max = ld(c_ahead_max_);
    c.fallbacks = ld(c_fallbacks_);
    c.fallback = static_cast<Fallback>(fallback_.load(std::memory_order_relaxed));
    c.last_fallback = static_cast<Fallback>(last_fallback_.load(std::memory_order_relaxed));
    c.restarts = ld(c_restarts_);
    c.bad_windows = ld(c_bad_windows_);
    c.inline_us = ld(c_inline_us_);
    if (auto_inline_.load(std::memory_order_acquire)) {
        const std::int64_t d = now_us() - inline_t0_.load(std::memory_order_relaxed);
        if (d > 0) c.inline_us += static_cast<std::uint64_t>(d);
    }
    return c;
}

}  // namespace ngb::pgraph
