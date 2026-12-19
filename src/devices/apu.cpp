// SPDX-License-Identifier: GPL-3.0-or-later
#include "apu.hpp"

#include "ready_gate.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace ngb::dev {

namespace {
std::atomic<ApuVoiceTap*> g_voice_tap{nullptr};
}  // namespace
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

unsigned Apu::frame() {
    if (pace_.now_ns) {
        // Voice processor on real time (ADR 0039): the 32-sample frames due on the pace clock since the last tick.
        const int64_t now = pace_.now_ns(pace_.user);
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

bool Apu::vp_runnable() const {
    return (reg(kSeCtl) & kSeCtlXcntMode) != 0 && !(reg(kFeCtl) & kFeCtlHalted) && ram_ && reg(kVpVAddr) != 0;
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
        const uint32_t page = s.ssl_base[i] + s.ssl_seg;
        const uint32_t seg_len = phys_rd32(reg(kVpSslAddr) + page * 8 + 4) & 0xFFFF;
        const uint32_t ebo = seg_len ? seg_len - 1 : 0;
        if (tap) {
            // The frame's samples (and one look-ahead) from this segment, then from the next one in play order.
            ApuVoiceFrame f = tap_frame(v, fmt, frac0, step);
            uint32_t need = n + 1;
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
        }
        // Samples 0..len-1 of the segment play; what the frame consumed past its end carries into the next segment
        // (xemu plays on from the next segment within the same frame).
        cbo += n;
        if (cbo > ebo || seg_len == 0) {
            cbo = seg_len ? cbo - seg_len : 0;
            if (++s.ssl_seg >= s.ssl_count[i]) {
                s.ssl_seg = 0;
                s.ssl_index = static_cast<uint8_t>(i ^ 1);
                notify(v, i);
            }
        }
    } else {
        const uint32_t ebo = voice_rd(v, kVoNext) & 0x00FFFFFF;
        if (tap) {
            // Samples cbo..EBO (inclusive, xemu voice_get_samples), then from LBO again for a looping voice.
            ApuVoiceFrame f = tap_frame(v, fmt, frac0, step);
            const uint32_t ba = voice_rd(v, kVoPslStart) & 0x00FFFFFF;
            const uint32_t lbo = voice_rd(v, kVoPshSample) & 0x00FFFFFF;
            uint32_t need = n + 1, from = cbo;
            while (need && f.nruns < ApuVoiceFrame::kMaxRuns && from <= ebo) {
                const uint32_t c = std::min(need, ebo + 1 - from);
                f.runs[f.nruns++] = ApuRun{ba, from, c, 0};
                need -= c;
                if (!(fmt & kFmtLoop)) break;
                from = lbo;
            }
            f.ended = need > 1 && !(fmt & kFmtLoop);
            tap->voice(f);
        }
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
    if (tap) tap->frame_begin(clock_.now_ns ? clock_.now_ns(clock_.user) : -1);
    const bool ok = vp_frame_lists();
    if (tap) tap->frame_end();
    return ok;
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
                    // The driver asked to be told about idle voices: trap the front end with SE2FE_IDLE_VOICE.
                    store(kFeDecMeth, kMethIdleVoice);
                    store(kFeDecParam, v);
                    store(kFeCtl, (reg(kFeCtl) & ~(kFeCtlModeMask | kFeCtlTrapReasonMask)) | kFeCtlTrapped |
                                      kFeCtlTrapRequested);
                    store(kIsts, reg(kIsts) | kIstsFeTrap);
                    update_irq();
                    ++traps_;
                    return false;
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
