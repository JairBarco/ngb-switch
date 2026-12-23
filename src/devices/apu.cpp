// SPDX-License-Identifier: GPL-3.0-or-later
#include "apu.hpp"

#include "ready_gate.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>

namespace ngb::dev {

namespace {
std::atomic<ApuVoiceTap*> g_voice_tap{nullptr};
}  // namespace
void (*apu_vp_thread_start_hook)() = nullptr;
void set_apu_voice_tap(ApuVoiceTap* t) { g_voice_tap.store(t, std::memory_order_release); }
ApuVoiceTap* apu_voice_tap() { return g_voice_tap.load(std::memory_order_acquire); }

void Apu::set_ram(RamView ram) {
    ram_ = ram;
    if (ApuVoiceTap* t = apu_voice_tap()) {
        attached_tap_ = t;
        t->attach(ram);
    }
}

void Apu::reset() {
    regs_.reset();
    for (VoiceState& v : voices_) v = VoiceState{};
    ssl_base_page_ = 0;
    inbuf_sge_handle_ = 0;
    for (uint8_t i = 0; i < 4; ++i) hrtf_submix_[i] = i;
    vp_last_ns_ = -1;
    pace_last_ns_ = pace_origin_ns_ = -1;
    pace_origin_guest_ns_ = 0;
    pace_skipped_ = 0;
    feed_ = FeedStats{};
    notifier_writes_ = pio_free_reads_ = gp_commands_ = 0;
    vp_frames_ = vp_methods_ = voices_on_ = voices_ended_ = notifies_ = traps_ = 0;
    update_irq();
}

void Apu::store(uint32_t off, uint32_t v) { regs_.poke(off, 4, v); }

void Apu::update_irq() {
    // GINTSTS (bit 0) mirrors "an enabled source is pending" (xemu apu.c update_irq); the line follows the sources.
    const uint32_t ists = reg(kIsts), pending = ists & ~kIstsGint & reg(kIen);
    store(kIsts, pending ? (ists | kIstsGint) : (ists & ~kIstsGint));
    if (irq_) irq_->set_level(IrqSource::Apu, pending != 0);
}

int64_t Apu::pace_due(int64_t now) {
    if (pace_last_ns_ < 0 || now < pace_last_ns_) {
        pace_last_ns_ = now;
        if (pace_origin_ns_ < 0) {
            pace_origin_ns_ = now;
            pace_origin_guest_ns_ = clock_.now_ns ? clock_.now_ns(clock_.user) : 0;
        }
    }
    int64_t due = (now - pace_last_ns_) / kFrameNs;
    if (due > kMaxCatchupFrames) {  // a long stall: play the last 100 ms, skip the rest (as vblanks are skipped)
        pace_skipped_ += static_cast<uint64_t>(due - kMaxCatchupFrames);
        pace_last_ns_ += (due - kMaxCatchupFrames) * kFrameNs;
        due = kMaxCatchupFrames;
    }
    pace_last_ns_ += due * kFrameNs;
    return due;
}

void Apu::lock() const {
    while (mu_.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
}

bool Apu::start_vp_thread(void (*on_start)(), void (*wake)(void*), void* wake_user) {
    if (!pace_.now_ns || vp_thread_on_.load(std::memory_order_acquire)) return false;
    {
        // The guest clock origin is taken here, on the guest thread (pace_due reads the scheduler clock only then).
        Guard g(*this);
        pace_due(pace_.now_ns(pace_.user));
    }
    guest_alive_ns_.store(pace_.now_ns(pace_.user), std::memory_order_release);
    vp_thread_stop_.store(false, std::memory_order_relaxed);
    vp_thread_on_.store(true, std::memory_order_release);
    vp_thread_ = std::thread([this, on_start, wake, wake_user] { vp_thread_main(on_start, wake, wake_user); });
    return true;
}

void Apu::stop_vp_thread() {
    if (!vp_thread_.joinable()) return;
    vp_thread_stop_.store(true, std::memory_order_release);
    vp_thread_.join();
    vp_thread_on_.store(false, std::memory_order_release);
}

void Apu::vp_thread_main(void (*on_start)(), void (*wake)(void*), void* wake_user) {
    if (on_start) on_start();
    // The first VP frame waits for the audio engine (ready gate) here, outside the lock.
    if (!audio_gate_passed_) {
        gate::await(gate::Id::Audio, "the first audio frame");
        audio_gate_passed_ = true;
    }
    auto next = std::chrono::steady_clock::now();
    auto ns_since = [](std::chrono::steady_clock::time_point a) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a).count();
    };
    while (!vp_thread_stop_.load(std::memory_order_acquire)) {
        int64_t due;
        {
            const auto lw0 = std::chrono::steady_clock::now();
            Guard g(*this);
            diag_max(diag_lock_max_, ns_since(lw0));
            const int64_t now = pace_.now_ns(pace_.user);
            due = pace_due(now);
            guest_stalled_ = now - guest_alive_ns_.load(std::memory_order_acquire) > guest_stall_ns_;
        }
        bool raised = false;
        while (due > 0 && !vp_thread_stop_.load(std::memory_order_relaxed)) {
            const unsigned n = static_cast<unsigned>(std::min<int64_t>(due, kVpThreadChunk));
            const auto lw0 = std::chrono::steady_clock::now();
            Guard g(*this);
            const auto held0 = std::chrono::steady_clock::now();
            diag_max(diag_lock_max_, std::chrono::duration_cast<std::chrono::nanoseconds>(held0 - lw0).count());
            const uint64_t before = notifies_ + traps_;
            vp_guest_ns_ = pace_origin_guest_ns_ + (pace_last_ns_ - due * kFrameNs - pace_origin_ns_);
            const unsigned done = vp_run(n);
            diag_max(diag_chunk_max_, ns_since(held0));
            raised |= notifies_ + traps_ != before;
            if (done < n) {  // trapped or halted: the rest of this step is not run (as vp_run on the guest thread)
                const uint64_t lost = static_cast<uint64_t>(due - done);
                const uint32_t mode = reg(kFeCtl) & kFeCtlModeMask;
                if (mode == kFeCtlTrapped) feed_.lost_trapped += lost;
                else if (mode & kFeCtlHalted) feed_.lost_halted += lost;
                else feed_.lost_other += lost;
                break;
            }
            due -= n;
        }
        if (raised && wake) wake(wake_user);
        next += std::chrono::nanoseconds(kVpThreadPeriodNs);
        const auto now = std::chrono::steady_clock::now();
        if (next < now) next = now;
        std::this_thread::sleep_until(next);
        diag_max(diag_late_max_, ns_since(next));
        diag_iters_.fetch_add(1, std::memory_order_relaxed);
    }
}

unsigned Apu::frame() {
    if (vp_threaded()) {
        // The VP runs on its own thread (start_vp_thread): only the GP mailbox here, under the shared lock, and the
        // guest's sign of life for the guest-fed voices.
        guest_alive_ns_.store(pace_.now_ns(pace_.user), std::memory_order_release);
        Guard g(*this);
        return gp_mailbox();
    }
    if (pace_.now_ns) {
        // Voice processor on real time (ADR 0039): the 32-sample frames due on the pace clock since the last tick.
        const int64_t due = pace_due(pace_.now_ns(pace_.user));
        if (due > 0) vp_run(static_cast<unsigned>(due));
    } else if (clock_.now_ns) {
        // Voice processor: the 32-sample frames due on the guest clock since the last tick.
        const int64_t now = clock_.now_ns(clock_.user);
        if (vp_last_ns_ < 0 || now < vp_last_ns_) vp_last_ns_ = now;
        int64_t due = (now - vp_last_ns_) / kFrameNs;
        vp_last_ns_ += due * kFrameNs;
        if (due > 512) due = 512;  // after a long stall, do not replay seconds of audio at once
        if (due > 0) vp_run(static_cast<unsigned>(due));
    }
    return gp_mailbox();
}

unsigned Apu::gp_mailbox() {
    if ((reg(kGpRst) & kRstRunning) != kRstRunning || !ram_) return 0;
    const uint32_t table = reg(kGpSAddr), max = reg(kGpSMaxSge);
    const uint32_t page = kGpMailbox / 4096;
    if (!table || page > max) return 0;
    const uint8_t* e = ram_.map(ram_.user, table + 8 * page, 4);
    if (!e) return 0;
    const uint32_t pa = uint32_t(e[0]) | uint32_t(e[1]) << 8 | uint32_t(e[2]) << 16 | uint32_t(e[3]) << 24;
    uint8_t* w = ram_.map(ram_.user, (pa & ~0xFFFu) + kGpMailbox % 4096, 4);
    if (!w || !(w[0] | w[1] | w[2] | w[3])) return 0;
    w[0] = w[1] = w[2] = w[3] = 0;
    ++gp_commands_;
    return 1;
}

void Apu::raise(uint32_t bits) {
    store(kIsts, reg(kIsts) | bits);
    update_irq();
}

// ---- voice processor ------------------------------------------------------------------------------------------

uint32_t Apu::phys_rd32(uint32_t pa) const {
    const uint8_t* p = ram_ ? ram_.map(ram_.user, pa, 4) : nullptr;
    return p ? uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24 : 0;
}

void Apu::phys_wr32(uint32_t pa, uint32_t v) {
    if (uint8_t* p = ram_ ? ram_.map(ram_.user, pa, 4) : nullptr) {
        p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
    }
}

uint32_t Apu::voice_rd(uint32_t v, uint32_t field) const { return phys_rd32(reg(kVpVAddr) + v * kVoiceSize + field); }

void Apu::voice_wr(uint32_t v, uint32_t field, uint32_t mask, uint32_t value) {
    const uint32_t pa = reg(kVpVAddr) + v * kVoiceSize + field;
    phys_wr32(pa, (phys_rd32(pa) & ~mask) | (value & mask));
}

void Apu::notify(uint32_t v, unsigned notifier) {
    // Notifier records are 16 bytes; the last byte is the status, the one before it the envelope state.
    const uint32_t pa = reg(kFeNAddr) + 16 * (2 + v * 4 + notifier) + 15;
    if (uint8_t* p = ram_ ? ram_.map(ram_.user, pa - 1, 2) : nullptr) {
        p[0] = 1;
        p[1] = 1;  // NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS
    }
    ++notifies_;
    store(kIsts, reg(kIsts) | kIstsFeVoice | kIstsFeNotify);
    update_irq();
}

void Apu::voice_off(uint32_t v) {
    voice_wr(v, kVoState, kStateActive, 0);
    const bool stream = voice_rd(v, kVoFmt) & kFmtStream;
    notify(v, stream ? voices_[v].ssl_index : 0);  // SSLA_DONE (+ the current list for a stream)
}

void Apu::fe_method(uint32_t m, uint32_t arg) {
    ++vp_methods_;
    store(kFeDecMeth, m);
    store(kFeDecParam, arg);
    const uint32_t cur = reg(kFeCv) & 0xFFFF;
    const bool cur_ok = cur < kMaxVoices;
    switch (m) {
        case kMAntecedent: store(kFeAv, arg); return;
        case kMCurrentVoice: store(kFeCv, arg); return;
        case kMVoiceLock:
            if (cur_ok) voices_[cur].locked = arg & 1;
            return;
        case kMVoiceOn: {
            const uint32_t v = arg & 0xFFFF;
            if (v >= kMaxVoices) return;
            const uint32_t list = (reg(kFeAv) >> 16) & 3;
            if (list) {
                const uint32_t top = list == 1 ? kTvl2d : list == 2 ? kTvl3d : kTvlMp;  // added at the head
                voice_wr(v, kVoPitchLink, 0xFFFF, reg(top));
                store(top, v);
            } else {
                const uint32_t ante = reg(kFeAv) & 0xFFFF;  // added after the antecedent voice
                if (ante >= kMaxVoices) return;
                voice_wr(v, kVoPitchLink, 0xFFFF, voice_rd(ante, kVoPitchLink));
                voice_wr(ante, kVoPitchLink, 0xFFFF, v);
            }
            voice_wr(v, kVoOffset, 0x00FFFFFF, 0);
            VoiceState& s = voices_[v];
            s.ssl_index = s.ssl_seg = 0;
            s.frac = 0;
            s.ssl_armed[0] = false;  // list A plays from now on; B is still fresh
            s.ssl_armed[1] = true;
            s.hold = 0;
            s.rb_blk = 0;
            s.resume = false;
            s.fresh = true;
            // Envelope phases from the argument (EF in bits 24-27, EA in 28-31), into PAR_STATE EFCUR/EACUR.
            voice_wr(v, kVoState, 0xFF000000u, ((arg >> 24) & 0xF) << 24 | ((arg >> 28) & 0xF) << 28);
            voice_wr(v, kVoState, kStateActive | kStateNew, kStateActive | kStateNew);
            ++voices_on_;
            return;
        }
        case kMVoiceRelease:
            if ((arg & 0xFFFF) < kMaxVoices)
                voice_wr(arg & 0xFFFF, kVoState, 0xFF000000u, kEnvRelease << 24 | kEnvRelease << 28);
            return;
        case kMVoiceOff:
            if ((arg & 0xFFFF) < kMaxVoices) voice_off(arg & 0xFFFF);
            return;
        case kMVoicePause:
            if ((arg & 0xFFFF) < kMaxVoices) voice_wr(arg & 0xFFFF, kVoState, kStatePaused, (arg & (1u << 18)) ? kStatePaused : 0);
            return;
        case kMCurrentSsl: ssl_base_page_ = arg; return;
        case kMInbufSge: inbuf_sge_handle_ = arg; return;
        case kMInbufSgeOffset:
            // One page of the table buffer voices are read through (xemu fe_method: VPSGEADDR + handle * 8).
            phys_wr32(reg(kVpSgeAddr) + inbuf_sge_handle_ * 8, arg & 0xFFFFF000u);
            return;
        case kMHrtfSubmixes:
            for (int i = 0; i < 4; ++i) hrtf_submix_[i] = static_cast<uint8_t>((arg >> (8 * i)) & 0x1F);
            return;
        case kMSslA: case kMSslB:
            if (cur_ok) {
                const int i = m == kMSslB;
                voices_[cur].ssl_base[i] = arg >> 8;
                voices_[cur].ssl_count[i] = static_cast<uint8_t>(arg & 0xFF);
                voices_[cur].ssl_armed[i] = true;
            }
            return;
        case kMPitch:
            if (cur_ok) voice_wr(cur, kVoPitchLink, 0xFFFF0000u, arg & 0xFFFF0000u);
            return;
        case kMBufBase: if (cur_ok) voice_wr(cur, kVoPslStart, 0x00FFFFFF, arg); return;
        case kMBufLbo: if (cur_ok) voice_wr(cur, kVoPshSample, 0x00FFFFFF, arg); return;
        case kMBufCbo: if (cur_ok) voice_wr(cur, kVoOffset, 0x00FFFFFF, arg); return;
        case kMBufEbo: if (cur_ok) voice_wr(cur, kVoNext, 0x00FFFFFF, arg); return;
        default: break;
    }
    if (m >= kMSslSegFirst && m <= kMSslSegLast && !(m & 3)) {
        // 64 (offset, length) pairs from the current segment-list page.
        phys_wr32(reg(kVpSslAddr) + ssl_base_page_ * 8 + (m - kMSslSegFirst), arg);
        ssl_written(ssl_base_page_ + (m - kMSslSegFirst) / 8);
        return;
    }
    // Whole-register voice fields: CFG_VBIN..CFG_MISC (0x300-0x318 -> 0x00-0x18), TAR_VOLA..C (0x360-0x368 ->
    // 0x60-0x68), LFO_ENV (0x36C -> 0x6C), TAR_FCA/FCB (0x374/0x378 -> 0x74/0x78), TAR_HRTF (0x31C -> 0x1C, handle).
    if (!cur_ok) return;
    if (m >= 0x300 && m <= 0x318 && !(m & 3)) voice_wr(cur, m - 0x300, 0xFFFFFFFFu, arg);
    else if (m == 0x31C) voice_wr(cur, 0x1C, 0xFFFF, arg);
    else if (m >= 0x360 && m <= 0x36C && !(m & 3)) voice_wr(cur, m - 0x300, 0xFFFFFFFFu, arg);
    else if (m == 0x374 || m == 0x378) voice_wr(cur, m - 0x300, 0xFFFFFFFFu, arg);
    // Everything else (HRTF, SGE, output buffers, submix headroom, context DMAs): accepted, no position effect.
}

void Apu::ssl_written(uint32_t page) {
    // A segment entry written into a page some voice's list covers re-arms that list.
    for (VoiceState& s : voices_)
        for (int i = 0; i < 2; ++i)
            if (s.ssl_count[i] && page >= s.ssl_base[i] && page < s.ssl_base[i] + s.ssl_count[i]) s.ssl_armed[i] = true;
}

namespace {
// Bytes per sample frame (PCM) or per 64-sample block (ADPCM) of a voice format (apu_mixer.cpp's Fetch rules).
uint32_t fmt_unit(uint32_t fmt, uint32_t* samples_per_unit) {
    const uint32_t container = fmt >> 30, spb = 1 + ((fmt >> 16) & 0x1F), ch = (fmt & (1u << 27)) ? 2 : 1;
    static constexpr uint32_t kBytes[4] = {1, 2, 0, 4};
    if (container == 2) {
        *samples_per_unit = 64;
        return 36 * std::max(spb, ch);
    }
    *samples_per_unit = 1;
    return kBytes[container] * std::max(spb, ch);
}
}  // namespace

uint32_t Apu::buf_hash(uint32_t ba, uint32_t fmt, uint32_t s0, uint32_t s1) const {
    // FNV-1a over the bytes of sample frames s0..s1-1 of a buffer voice (through the VP SGE table, page by page).
    // 0 means "all silent" (all bytes 0, or 0x80 for 8-bit PCM): never treated as stale.
    uint32_t spu = 1;
    const uint32_t unit = fmt_unit(fmt, &spu);
    uint32_t off = s0 / spu * unit;
    const uint32_t end = (s1 + spu - 1) / spu * unit;
    const uint8_t quiet = (fmt >> 30) == 0 && ((fmt >> 28) & 3) == 0 ? 0x80 : 0x00;
    uint32_t h = 2166136261u;
    bool silent = true;
    const uint32_t sge = reg(kVpSgeAddr);
    while (off < end) {
        const uint32_t lin = ba + off, n = std::min(end - off, 4096 - lin % 4096);
        const uint32_t pa = phys_rd32(sge + (lin / 4096) * 8) + lin % 4096;
        const uint8_t* p = ram_.map(ram_.user, pa, n);
        if (p) {
            for (uint32_t k = 0; k < n; ++k) {
                silent = silent && p[k] == quiet;
                h = (h ^ p[k]) * 16777619u;
            }
        }
        off += n;
    }
    return silent ? 0 : (h ? h : 1);
}

bool Apu::ring_check(uint32_t v, VoiceState& s, uint32_t fmt, uint32_t cbo, uint32_t n, uint32_t lbo, uint32_t ebo) {
    // A looping buffer the guest rewrites while it plays (a DirectSound streaming ring): the guest writes behind the
    // read point; a block ahead of it that still holds the bytes the processor played there one lap ago is past the
    // guest's write point. Blocks of kMinBlockFrames or more, at most kRingBlocks per buffer.
    const uint32_t ba = voice_rd(v, kVoPslStart) & 0x00FFFFFF;
    uint32_t* sig = rb_sig_[v];
    if (s.rb_blk == 0 || s.rb_ba != ba || s.rb_lbo != lbo || s.rb_ebo != ebo || s.rb_fmt != fmt) {
        s.rb_ba = ba; s.rb_lbo = lbo; s.rb_ebo = ebo; s.rb_fmt = fmt;
        const uint32_t len = ebo + 1, b = std::max<uint32_t>(kMinBlockFrames, (len + kRingBlocks - 1) / kRingBlocks);
        s.rb_blk = (b + 63) / 64 * 64;
        s.rb_cur = -1;
        s.rb_fed = false;
        s.hold = 0;
        for (uint32_t i = 0; i < kRingBlocks; ++i) sig[i] = 0;
    }
    if (lbo > ebo) return true;
    const uint32_t loop_len = ebo + 1 - lbo;
    const auto at = [&](uint64_t p) {  // position p samples after cbo, in play order
        const uint64_t q = uint64_t(cbo) + p;
        return static_cast<uint32_t>(q <= ebo ? q : lbo + (q - ebo - 1) % loop_len);
    };
    const auto block_of = [&](uint32_t pos) { return static_cast<int32_t>(pos / s.rb_blk); };
    const auto range = [&](int32_t b, uint32_t* s0, uint32_t* s1) {
        *s0 = static_cast<uint32_t>(b) * s.rb_blk;
        *s1 = std::min(*s0 + s.rb_blk, ebo + 1);
    };
    // Blocks the frame enters (up to the last sample it reads, plus the look-ahead one) and the block after them.
    int32_t entered[8];
    uint32_t hashes[8];
    unsigned ne = 0;
    int32_t last = s.rb_cur;
    for (uint64_t p = 0; p <= n && ne < 8;) {
        const uint32_t pos = at(p);
        const int32_t b = block_of(pos);
        if (b != last && b < static_cast<int32_t>(kRingBlocks)) entered[ne++] = last = b;
        p += std::min<uint32_t>((static_cast<uint32_t>(b) + 1) * s.rb_blk, ebo + 1) - pos;  // to the next block
    }
    int32_t la = -1;
    {
        const uint32_t lpos = at(n);
        uint32_t s0, s1;
        range(block_of(lpos), &s0, &s1);
        const uint32_t nxt = s1 > ebo ? lbo : s1;  // first sample of the following block in play order
        la = block_of(nxt);
        if (la >= static_cast<int32_t>(kRingBlocks)) la = -1;
    }
    bool stale_enter = false, stale_ahead = false, rewritten = false;
    for (unsigned i = 0; i < ne; ++i) {
        uint32_t s0, s1;
        range(entered[i], &s0, &s1);
        hashes[i] = buf_hash(ba, fmt, s0, s1);
        const uint32_t old = sig[entered[i]];
        if (old && hashes[i] && old != hashes[i]) rewritten = true;
        else if (old && hashes[i] == old && s.rb_fed) stale_enter = true;
    }
    if (la >= 0 && s.rb_fed) {
        uint32_t s0, s1;
        range(la, &s0, &s1);
        const uint32_t h = buf_hash(ba, fmt, s0, s1), old = sig[la];
        stale_ahead = old && h == old;
    }
    if (rewritten) {
        if (!s.rb_fed) ++feed_.ring_voices;
        s.rb_fed = true;
    }
    // Optionally resume only once the guest has written feed_resume_ frames ahead (or half the ring): fewer, longer
    // pauses (set_feed_resume_frames; the default 0 resumes as soon as the next blocks are fresh).
    bool short_ahead = false;
    if (feed_hold_ && s.rb_fed && s.hold && !stale_enter && !stale_ahead && feed_resume_) {
        const uint32_t want = std::min<uint32_t>(feed_resume_, loop_len / 2);
        uint32_t fresh = 0, pos = at(0);
        int32_t b = block_of(pos);
        if (b == s.rb_cur) {  // the block the read point is in was played on entry: count from the next one
            uint32_t s0, s1;
            range(b, &s0, &s1);
            fresh = s1 - pos;
            pos = s1 > ebo ? lbo : s1;
        }
        while (fresh < want) {
            b = block_of(pos);
            if (b >= static_cast<int32_t>(kRingBlocks)) break;
            uint32_t s0, s1;
            range(b, &s0, &s1);
            const uint32_t h = buf_hash(ba, fmt, s0, s1);
            if (sig[b] && h == sig[b]) break;  // stale: the guest's write point
            fresh += s1 - pos;
            pos = s1 > ebo ? lbo : s1;
            if (fresh >= loop_len) break;
        }
        short_ahead = fresh < want;
    }
    if (feed_hold_ && s.rb_fed && (stale_enter || stale_ahead || short_ahead)) {
        if (s.hold < kMaxHoldFrames) {
            if (s.hold++ == 0) ++feed_.holds;
            ++feed_.held_frames;
            return false;
        }
        ++feed_.hold_timeouts;  // the guest did not write: play on and learn the buffer again
        s.rb_fed = false;
    }
    if (stale_enter) ++feed_.ring_stale;  // old samples are played (a replay)
    if (s.hold) s.resume = true;
    s.hold = 0;
    for (unsigned i = 0; i < ne; ++i) sig[entered[i]] = hashes[i];
    if (ne) s.rb_cur = entered[ne - 1];
    return true;
}

bool Apu::vp_runnable() const {
    // The trapped mode (0xE0) includes the halted bit: off, a pending trap stops the VP. trap_run_ (VP thread only): only
    // a guest halt does.
    const uint32_t fe = reg(kFeCtl);
    const bool stopped = trap_run_ && vp_threaded() ? (fe & kFeCtlModeMask) == kFeCtlHalted : (fe & kFeCtlHalted) != 0;
    return (reg(kSeCtl) & kSeCtlXcntMode) != 0 && !stopped && ram_ && reg(kVpVAddr) != 0;
}

bool Apu::stall_pause(uint32_t v, VoiceState& s, uint32_t fmt, uint32_t frac, double step, uint32_t la) {
    const bool fed = (fmt & kFmtStream) || ((fmt & kFmtLoop) && s.rb_fed);
    if (!guest_stalled_ || !fed) {
        if (s.stalled) {
            s.stalled = false;
            s.resume = true;  // a buffer voice fades in on its next record
        }
        return false;
    }
    ++feed_.stall_frames;
    if (s.stalled) return true;
    s.stalled = true;
    ++feed_.stall_pauses;
    ApuVoiceTap* const tap = (list_mute_ >> cur_list_ & 1u) ? nullptr : apu_voice_tap();
    if (tap && !(fmt & kFmtStream)) {
        // The first paused frame: the samples there fade out over one frame (no click), as the feed hold does.
        const uint32_t cbo = voice_rd(v, kVoOffset) & 0x00FFFFFF, ebo = voice_rd(v, kVoNext) & 0x00FFFFFF;
        const uint32_t n = static_cast<uint32_t>((uint64_t(frac) + uint64_t(step < 0 ? 0 : step)) >> 16);
        ApuVoiceFrame f = tap_frame(v, fmt, frac, step);
        if (cbo <= ebo) {
            f.runs[f.nruns++] = ApuRun{voice_rd(v, kVoPslStart) & 0x00FFFFFF, cbo, std::min(n + 1 + la, ebo + 1 - cbo), 0};
            f.fade = 2;
            tap->voice(f);
            s.fresh = false;
        }
    }
    return true;
}

void Apu::vp_voice(uint32_t v) {
    VoiceState& s = voices_[v];
    const uint32_t state = voice_rd(v, kVoState);
    voice_wr(v, kVoState, kStateNew, 0);
    if ((state & kStatePaused) || s.locked) return;
    const uint32_t fmt = voice_rd(v, kVoFmt);
    // Samples consumed this frame: 32 * 2^(pitch / 4096), pitch a signed 16-bit field.
    const int16_t pitch = static_cast<int16_t>(voice_rd(v, kVoPitchLink) >> 16);
    const double step = kSamplesPerFrame * std::exp2(pitch / 4096.0) * 65536.0;
    const uint32_t frac0 = s.frac;
    ApuVoiceTap* const tap = (list_mute_ >> cur_list_ & 1u) ? nullptr : apu_voice_tap();
    const uint32_t la = tap ? tap->lookahead() : 0;  // extra look-ahead for a longer interpolation kernel (default 0)
    if (stall_pause(v, s, fmt, frac0, step, la)) return;
    const uint64_t acc = uint64_t(s.frac) + uint64_t(step < 0 ? 0 : step);
    s.frac = static_cast<uint32_t>(acc & 0xFFFF);
    const uint32_t n = static_cast<uint32_t>(acc >> 16);
    uint32_t cbo = voice_rd(v, kVoOffset) & 0x00FFFFFF;
    if (fmt & kFmtStream) {
        if (!(fmt & kFmtPersist) && ((state >> 28) & 0xF) < kEnvRelease) {
            voice_off(v);  // a non-persistent stream ends at once unless its envelope is releasing (xemu)
            ++voices_ended_;
            return;
        }
        const unsigned i = s.ssl_index & 1;
        if (s.ssl_count[i] == 0) {  // the stream has run out of packets
            voice_wr(v, kVoOffset, 0x00FFFFFF, 0);
            s.ssl_seg = 0;
            if (!(fmt & kFmtPersist)) {
                s.ssl_index = 0;
                voice_off(v);
                ++voices_ended_;
            } else {
                notify(v, i);
            }
            return;
        }
        if (s.hold) {
            // Held at the start of a list the guest has not re-armed (feed hold): wait for its SSL method or a segment
            // write, at most kMaxHoldFrames, then play it as before.
            if (!s.ssl_armed[i] && s.hold <= kMaxHoldFrames) {
                ++s.hold;
                ++feed_.held_frames;
                if (s.hold == 2) ++feed_.holds;
                return;
            }
            if (!s.ssl_armed[i]) ++feed_.hold_timeouts;
            s.ssl_armed[i] = false;
            s.hold = 0;
        }
        const uint32_t page = s.ssl_base[i] + s.ssl_seg;
        const uint32_t seg_len = phys_rd32(reg(kVpSslAddr) + page * 8 + 4) & 0xFFFF;
        const uint32_t ebo = seg_len ? seg_len - 1 : 0;
        if (tap) {
            // The frame's samples (and one look-ahead) from this segment, then from the next one in play order.
            ApuVoiceFrame f = tap_frame(v, fmt, frac0, step);
            uint32_t need = n + 1 + la;
            const auto seg = [&](uint32_t pg, uint32_t from) {
                const uint32_t len = phys_rd32(reg(kVpSslAddr) + pg * 8 + 4) & 0xFFFF;
                if (from >= len || !need || f.nruns >= ApuVoiceFrame::kMaxRuns) return;
                const uint32_t c = std::min(need, len - from);
                f.runs[f.nruns++] = ApuRun{phys_rd32(reg(kVpSslAddr) + pg * 8), from, c, 1};
                need -= c;
            };
            seg(page, cbo);
            if (s.ssl_seg + 1u < s.ssl_count[i]) seg(page + 1, 0);
            else if (s.ssl_count[i ^ 1]) seg(s.ssl_base[i ^ 1], 0);
            tap->voice(f);
            s.fresh = false;
        }
        // Samples 0..len-1 of the segment play; what the frame consumed past its end carries into the next segment
        // (xemu plays on from the next segment within the same frame).
        cbo += n;
        if (cbo > ebo || seg_len == 0) {
            cbo = seg_len ? cbo - seg_len : 0;
            if (++s.ssl_seg >= s.ssl_count[i]) {
                s.ssl_seg = 0;
                s.ssl_index = static_cast<uint8_t>(i ^ 1);
                ++feed_.ssl_flips;
                if (s.ssl_count[i ^ 1] && !s.ssl_armed[i ^ 1]) {
                    ++feed_.ssl_stale;  // the next list holds packets the processor already played
                    if (feed_hold_) s.hold = 1;
                }
                s.ssl_armed[i ^ 1] = false;  // played from now on
                notify(v, i);
            }
        }
    } else {
        const uint32_t ebo = voice_rd(v, kVoNext) & 0x00FFFFFF;
        if ((fmt & kFmtLoop) && !ring_check(v, s, fmt, cbo, n, voice_rd(v, kVoPshSample) & 0x00FFFFFF, ebo)) {
            s.frac = frac0;  // held at the guest's write point (feed hold): no advance, nothing to the mixer
            if (tap && s.hold == 1) {
                // The first held frame: the samples there fade out over one frame (no click from a cut).
                ApuVoiceFrame f = tap_frame(v, fmt, frac0, step);
                const uint32_t ba = voice_rd(v, kVoPslStart) & 0x00FFFFFF;
                f.runs[f.nruns++] = ApuRun{ba, cbo, std::min(n + 1 + la, ebo + 1 - cbo), 0};
                f.fade = 2;
                tap->voice(f);
                s.fresh = false;
            }
            return;
        }
        if (tap) {
            // Samples cbo..EBO (inclusive, xemu voice_get_samples), then from LBO again for a looping voice.
            ApuVoiceFrame f = tap_frame(v, fmt, frac0, step);
            const uint32_t ba = voice_rd(v, kVoPslStart) & 0x00FFFFFF;
            const uint32_t lbo = voice_rd(v, kVoPshSample) & 0x00FFFFFF;
            uint32_t need = n + 1 + la, from = cbo;
            while (need && f.nruns < ApuVoiceFrame::kMaxRuns && from <= ebo) {
                const uint32_t c = std::min(need, ebo + 1 - from);
                f.runs[f.nruns++] = ApuRun{ba, from, c, 0};
                need -= c;
                if (!(fmt & kFmtLoop)) break;
                from = lbo;
            }
            f.ended = need > 1 + la && !(fmt & kFmtLoop);
            if (s.resume) f.fade = 1;
            tap->voice(f);
            s.fresh = false;
        }
        s.resume = false;
        // A looping voice plays through EBO (inclusive) and on from LBO; the overshoot carries into the loop.
        cbo += n;
        if ((fmt & kFmtLoop) ? cbo > ebo : cbo >= ebo) {
            if (fmt & kFmtLoop) {
                const uint32_t lbo = voice_rd(v, kVoPshSample) & 0x00FFFFFF;
                const uint32_t len = ebo >= lbo ? ebo + 1 - lbo : 0;
                cbo = len ? lbo + (cbo - ebo - 1) % len : lbo;
            } else {
                cbo = ebo;
                voice_off(v);
                ++voices_ended_;
            }
        }
    }
    voice_wr(v, kVoOffset, 0x00FFFFFF, cbo);
}

ApuVoiceFrame Apu::tap_frame(uint32_t v, uint32_t fmt, uint32_t frac, double step_per_frame) const {
    ApuVoiceFrame f;
    f.voice = static_cast<uint16_t>(v);
    f.fmt = fmt;
    f.vbin = voice_rd(v, kVoVbin);
    for (int i = 0; i < 3; ++i) f.vol[i] = voice_rd(v, kVoTarVolA + 4 * i);
    f.sge = reg(kVpSgeAddr);
    f.frac = frac;
    f.step = static_cast<uint32_t>(step_per_frame / kSamplesPerFrame + 0.5);
    const VoiceState& s = voices_[v];
    f.fresh = s.fresh ? 1 : 0;
    const uint64_t adv = (uint64_t(frac) + uint64_t(step_per_frame < 0 ? 0 : step_per_frame)) >> 16;  // as vp_voice
    f.adv = static_cast<uint16_t>(std::min<uint64_t>(adv, 0xFFFF));
    for (int i = 0; i < 4; ++i) f.hrtf_bins[i] = hrtf_submix_[i];
    return f;
}

bool Apu::vp_frame() {
    // Ready gate Id::Audio (ready_gate.hpp): the first voice-processor frame is the first audio buffer. The engine may
    // still be starting on the presenter thread; wait for it (bounded), then attach it if it came after set_ram().
    if (!audio_gate_passed_) {
        gate::await(gate::Id::Audio, "the first audio frame");
        audio_gate_passed_ = true;
    }
    ApuVoiceTap* const tap = apu_voice_tap();
    if (tap && tap != attached_tap_ && ram_) {
        attached_tap_ = tap;
        tap->attach(ram_);
    }
    // On the VP thread the guest clock is not read (it belongs to the guest thread): the pace clock's guest time.
    if (tap) tap->frame_begin(vp_threaded() ? vp_guest_ns_ : clock_.now_ns ? clock_.now_ns(clock_.user) : -1);
    const bool ok = vp_frame_lists();
    if (tap) tap->frame_end();
    return ok;
}

void Apu::idle_voice_trap(uint32_t v) {
    store(kFeDecMeth, kMethIdleVoice);
    store(kFeDecParam, v);
    store(kFeCtl, (reg(kFeCtl) & ~(kFeCtlModeMask | kFeCtlTrapReasonMask)) | kFeCtlTrapped | kFeCtlTrapRequested);
    store(kIsts, reg(kIsts) | kIstsFeTrap);
    update_irq();
    ++traps_;
}

bool Apu::vp_frame_lists() {
    static constexpr uint32_t kTops[3] = {kTvl2d, kTvl3d, kTvlMp};
    // Each voice is processed at most once per frame: a cyclic or cross-linked list in guest RAM (a VOICE_ON of a
    // voice that is already the list head links it to itself) stops at the first voice already seen.
    uint8_t seen[kMaxVoices / 8] = {};
    for (unsigned li = 0; li < 3; ++li) {
        const uint32_t top = kTops[li];
        cur_list_ = li;
        uint32_t v = reg(top) & 0xFFFF;
        while (v != kNoVoice && v < kMaxVoices && !(seen[v >> 3] & (1u << (v & 7)))) {
            seen[v >> 3] |= static_cast<uint8_t>(1u << (v & 7));
            const uint32_t next = voice_rd(v, kVoPitchLink) & 0xFFFF;
            if (!(voice_rd(v, kVoState) & kStateActive)) {
                if (reg(kFeTForce1) & kForceIdleVoice) {
                    // The driver asked to be told about idle voices: trap the front end with SE2FE_IDLE_VOICE. Off, the
                    // frame ends here and the VP stops until the guest clears the trap. trap run (VP thread, NGB_APU_TRAP): only
                    // when no trap is pending (the next idle voice is reported once the guest acknowledged this one), and
                    // the frame plays on.
                    const bool run_on = trap_run_ && vp_threaded();
                    if (!run_on || (reg(kFeCtl) & kFeCtlModeMask) != kFeCtlTrapped) idle_voice_trap(v);
                    if (!run_on) return false;
                }
            } else {
                ++list_voices_[li];
                vp_voice(v);
            }
            v = next;
        }
    }
    return true;
}

unsigned Apu::vp_run(unsigned frames) {
    unsigned done = 0;
    while (done < frames && vp_runnable()) {
        const bool ok = vp_frame();
        ++done;
        ++vp_frames_;
        if (!ok) break;
    }
    if ((reg(kFeCtl) & kFeCtlModeMask) == kFeCtlTrapped && !(reg(kIsts) & kIstsFeTrap)) {
        store(kIsts, reg(kIsts) | kIstsFeTrap);  // still trapped: keep the trap interrupt pending (xemu)
        update_irq();
    }
    return done;
}

// ---- MMIO ------------------------------------------------------------------------------------------------------

bool Apu::mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value) {
    auto* a = static_cast<Apu*>(user);
    Guard g(*a);  // the VP thread (start_vp_thread) changes registers and voice state
    if (size == 4 && off == kVpPioFree) {
        ++a->pio_free_reads_;
        a->store(off, kPioFreeValue);
    } else if (size == 4 && off == kXgsCnt && (a->clock_.now_ns || a->pace_.now_ns)) {
        // The sample counter follows the clock the voice processor runs on (ADR 0039 when paced).
        const int64_t ns = a->pace_.now_ns && a->pace_origin_ns_ >= 0
                               ? a->pace_origin_guest_ns_ + (a->pace_.now_ns(a->pace_.user) - a->pace_origin_ns_)
                               : a->clock_.now_ns ? a->clock_.now_ns(a->clock_.user) : 0;
        const uint64_t samples = ns > 0 ? static_cast<uint64_t>(ns) / 1000u * kSampleRate / 1000000u : 0;
        a->store(off, static_cast<uint32_t>(samples / kSamplesPerFrame * kSamplesPerFrame));
    }
    return StubDevice::mmio_read(&a->regs_, off, size, value);
}

bool Apu::mmio_write(void* user, uint32_t off, unsigned size, uint64_t value) {
    auto* a = static_cast<Apu*>(user);
    Guard g(*a);
    if (size == 4 && off == kIsts) {
        // Write 1 to clear; the access is still logged and counted through the storage below.
        const uint32_t left = a->reg(kIsts) & ~static_cast<uint32_t>(value);
        if (!StubDevice::mmio_write(&a->regs_, off, size, value)) return false;
        a->store(kIsts, left);
        a->update_irq();
        return true;
    }
    if (!StubDevice::mmio_write(&a->regs_, off, size, value)) return false;
    if (size == 4 && off == kIen) a->update_irq();
    if (size == 4 && off == kFeMemData && a->ram_) {
        if (uint8_t* p = a->ram_.map(a->ram_.user, a->reg(kFeMemAddr), 4)) {
            const uint32_t v = static_cast<uint32_t>(value);
            p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
            ++a->notifier_writes_;
        }
    }
    if (size == 4 && off >= kVpBase && off < kVpBase + kVpSize && off != kVpPioFree)
        a->fe_method(off - kVpBase, static_cast<uint32_t>(value));
    return true;
}

}  // namespace ngb::dev
