// SPDX-License-Identifier: GPL-3.0-or-later
// MCPX APU register model, minimal: enough register behaviour for the XDK audio library's start-up and its PIO
// method path to complete, with no sound produced (the audio output of this port is the HLE mixer,
// PLATFORM_CODE.md section 3). Everything not listed below is plain storage, as StubDevice.
//
// Modelled (offsets inside the 512 KiB window at 0xFE800000):
//   0x01000 ISTS       interrupt status, write 1 to clear; the line follows ISTS & IEN (level-triggered).
//   0x01004 IEN        interrupt enable (storage; re-evaluates the line).
//   0x01334 FEMEMDATA  a write stores the value at the guest physical address held in FEMEMADDR (0x01324): the
//                      front end's notifier write, completed at once.
//   0x0200C XGSCNT     global sample counter: samples at 48 kHz since the clock origin, in steps of one 32-sample
//                      frame.
//   0x20010 VP PIO_FREE (NV1BA0 class) free space of the voice processor's PIO method FIFO: always 0x80 (the FIFO is
//                      drained at once, so a caller that waits for space never spins).
//   GP command mailbox: the global processor (a DSP56300 running a program the audio library loads) is not emulated.
//                      Instead, once per APU service tick (frame()), while the GP is out of reset (GPRST 0x3FFFC
//                      bits 0 and 1 set) and its scratch scatter-gather table is set (GPSADDR 0x02040, entries of 8
//                      bytes whose first word is a physical page, xemu gp_ep.c scatter_gather_rw), a nonzero word at
//                      a mailbox offset of the GP scratch space is consumed (set to 0): the command is acknowledged
//                      as the DSP program would after running it. Default mailbox: scratch offset 0x810, observed on
//                      the host boot harness (the audio library writes a command there and spins until it reads 0;
//                      counts only, no title data). The same acknowledgement is done by ngbrecomp's xboxrecomp
//                      src/apu/apu_dsp.c "DSP doorbell ack" at fixed addresses (read for facts only).
//   VP front end (NV1BA0 PIO methods at 0x20000 + method): the voice-setup methods are applied to the voice
//                      structures in guest RAM (NV_PAPU_VPVADDR, 0x80 bytes per voice), VOICE_ON links a voice into a
//                      voice list (TVL2D/3D/MP heads at 0x2054/0x2060/0x206C, chained through the voice's
//                      TAR_PITCH_LINK), VOICE_OFF/RELEASE/PAUSE update its PAR_STATE, and the stream segment list
//                      methods fill NV_PAPU_VPSSLADDR. FEDECMETH/FEDECPARAM hold the last method.
//   VP voice processing: once per 32-sample frame at 48 kHz on the guest clock (run from frame(), while SECTL
//                      XCNTMODE is on and the front end is neither halted nor trapped), every active, unpaused,
//                      unlocked voice in the three lists advances its current buffer offset (PAR_OFFSET CBO) by
//                      32 * 2^(pitch/4096) samples. A buffer voice plays through EBO and loops to LBO (the
//                      overshoot carried) or ends at EBO (voice off); a stream voice walks its segment list (the
//                      overshoot carried into the next segment) and posts the SSL A/B done notifiers. The VP itself
//                      fetches no samples: it keeps the playback position, which is what the audio library polls
//                      (play cursors, voice stop, stream packet completion). A listed voice that is no longer active traps the front end
//                      (FECTL TRAPPED, FEDECMETH = SE2FE_IDLE_VOICE, ISTS FETINTSTS) when FETFORCE1 bit 15 asks for
//                      it, so the driver's interrupt handler can unlink it; processing waits until FECTL is rewritten.
//                      Notifier: status byte 0x01 (done) at FENADDR + 16 * (2 + 4 * voice + n) + 15, with ISTS
//                      FEVINTSTS | FENINTSTS. Envelopes are not stepped (pitch scale ignored). GINTSTS (ISTS bit 0)
//                      mirrors "an enabled source is pending".
//   VP sample output:  the VP still mixes nothing itself. Each frame, every voice it advances is reported to the
//                      process-wide ApuVoiceTap (apu_voice_tap.hpp) as source-sample runs, so the audio thread can
//                      fetch, decode and mix them (apu_audio.hpp, ADR 0027). The inbuf SGE methods (0x804/0x808: the
//                      page table buffer voices are read through, xemu fe_method and get_data_ptr) and the HRTF
//                      submixes (0x2C0) are applied for that.
// Behaviour taken from xemu hw/xbox/mcpx/apu/apu.c (mcpx_apu_read/mcpx_apu_write), apu_regs.h and vp/vp.c (vp_read),
// https://github.com/xemu-project/xemu, read 2026-12-15 for facts only (LGPL-2.1+); no code copied. VP facts from
// hw/xbox/mcpx/apu/vp/vp.c (fe_method, voice_get_samples, mcpx_apu_vp_frame) and apu.c (update_irq, frame gating),
// read 2026-12-15.
// Register names follow xemu's apu_regs.h. One source: unverified against hardware.
//
// The access callbacks run inside the MMIO fault handler: no allocation, no locks, no logging (async-signal-safe).
#pragma once
#include <atomic>
#include <cstdint>
#include <thread>

#include "apu_voice_tap.hpp"
#include "irq.hpp"
#include "mmio_bus.hpp"
#include "nv2a.hpp"  // RamView
#include "stub_device.hpp"

namespace ngb::dev {

// Runs first on the paced voice processor's own thread (Apu::start_vp_thread): the console pins it to the audio core at
// the audio priority. Null: nothing.
extern void (*apu_vp_thread_start_hook)();

class Apu {
public:
    static constexpr uint32_t kSize = 0x80000;
    static constexpr uint32_t kIsts = 0x1000, kIen = 0x1004, kFeMemAddr = 0x1324, kFeMemData = 0x1334,
                              kXgsCnt = 0x200C, kVpPioFree = 0x20010;
    static constexpr uint32_t kPioFreeValue = 0x80;
    static constexpr uint32_t kSampleRate = 48000, kSamplesPerFrame = 32;
    static constexpr uint32_t kGpSAddr = 0x2040, kGpSMaxSge = 0x20D4, kGpRst = 0x3FFFC, kRstRunning = 0x3;
    static constexpr uint32_t kGpMailbox = 0x810;  // GP scratch offset (see above)
    // VP front end and voice processor (xemu apu_regs.h names).
    static constexpr uint32_t kFeCtl = 0x1100, kFeCv = 0x1110, kFeAv = 0x1118, kFeNAddr = 0x115C,
                              kFeDecMeth = 0x1300, kFeDecParam = 0x1304, kFeTForce1 = 0x1504, kSeCtl = 0x2000,
                              kVpVAddr = 0x202C, kVpSslAddr = 0x2034, kTvl2d = 0x2054, kTvl3d = 0x2060,
                              kTvlMp = 0x206C;
    static constexpr uint32_t kVpBase = 0x20000, kVpSize = 0x10000;
    static constexpr uint32_t kIstsGint = 1u << 0, kIstsFeTrap = 1u << 4, kIstsFeNotify = 1u << 5,
                              kIstsFeVoice = 1u << 6;
    static constexpr uint32_t kFeCtlModeMask = 0xE0, kFeCtlHalted = 0x80, kFeCtlTrapped = 0xE0,
                              kFeCtlTrapReasonMask = 0xF00, kFeCtlTrapRequested = 0xF00;
    static constexpr uint32_t kForceIdleVoice = 1u << 15, kMethIdleVoice = 0x8000;
    static constexpr uint32_t kSeCtlXcntMode = 0x18;
    static constexpr unsigned kMaxVoices = 256;
    static constexpr uint32_t kVoiceSize = 0x80, kNoVoice = 0xFFFF;
    // Voice structure fields (NV_PAVS_VOICE_*).
    static constexpr uint32_t kVoFmt = 0x04, kVoPslStart = 0x20, kVoPshSample = 0x24, kVoState = 0x54,
                              kVoOffset = 0x58, kVoNext = 0x5C, kVoPitchLink = 0x7C;
    static constexpr uint32_t kFmtPersist = 1u << 23, kFmtStream = 1u << 24, kFmtLoop = 1u << 25;
    static constexpr uint32_t kStatePaused = 1u << 18, kStateNew = 1u << 20, kStateActive = 1u << 21;
    static constexpr uint32_t kEnvRelease = 6;
    // NV1BA0 PIO methods (offsets inside the VP window).
    static constexpr uint32_t kMAntecedent = 0x120, kMVoiceOn = 0x124, kMVoiceOff = 0x128, kMVoiceRelease = 0x12C,
                              kMVoicePause = 0x140, kMCurrentSsl = 0x190, kMCurrentVoice = 0x2F8,
                              kMVoiceLock = 0x2FC, kMSslA = 0x320, kMSslB = 0x35C, kMPitch = 0x37C,
                              kMBufBase = 0x3A0, kMBufLbo = 0x3A4, kMBufCbo = 0x3D8, kMBufEbo = 0x3DC,
                              kMSslSegFirst = 0x600, kMSslSegLast = 0x7FF,
                              kMInbufSge = 0x804, kMInbufSgeOffset = 0x808, kMHrtfSubmixes = 0x2C0;
    static constexpr uint32_t kVpSgeAddr = 0x2030, kVoVbin = 0x00, kVoTarVolA = 0x60;

    // Guest time source for XGSCNT, in nanoseconds (the scheduler's clock in the runtime). Must be signal-safe.
    struct Clock {
        void* user = nullptr;
        int64_t (*now_ns)(void* user) = nullptr;
    };

    Apu() : regs_(IrqSource::Apu, kSize) {}
    ~Apu() { stop_vp_thread(); }
    Apu(const Apu&) = delete;
    Apu& operator=(const Apu&) = delete;

    void reset();
    void set_ram(RamView ram);
    void set_clock(Clock c) { clock_ = c; }
    // Real-time pacing (ADR 0039; the game NRO, where vblanks follow the wall clock): with a pace clock set, the voice
    // processor's frames are due on it (48 kHz of real time) instead of on the guest clock, so a guest that runs
    // slower than the console (CPU-bound) still gets its voices played, its stream packets consumed and its notifiers
    // posted at the hardware rate; XGSCNT then counts the same samples (continuing from the guest value at the first
    // tick). A catch-up after a stall is capped at kMaxCatchupFrames (100 ms); the rest is skipped and counted. Unset
    // (the default, every replay and the host harness): the guest clock, as before. Must be signal-safe.
    void set_pace_clock(Clock c) { pace_ = c; }
    bool paced() const { return pace_.now_ns != nullptr; }
    uint64_t pace_skipped_frames() const { return pace_skipped_; }
    static constexpr int64_t kFrameNs = 1000000000ll * kSamplesPerFrame / kSampleRate;  // 666 666 ns
    static constexpr int64_t kMaxCatchupFrames = 150;
    void set_irq_sink(IrqSink* s) { irq_ = s; }

    mem::MmioOps ops() { return mem::MmioOps{this, &Apu::mmio_read, &Apu::mmio_write}; }
    const StubDevice& regs() const { return regs_; }
    uint64_t reads() const { return regs_.reads(); }
    uint64_t writes() const { return regs_.writes(); }
    uint64_t notifier_writes() const { return notifier_writes_; }
    uint64_t pio_free_reads() const { return pio_free_reads_; }

    // APU service tick (the runtime calls it once per vblank, outside the fault handler): acknowledges GP mailbox
    // commands. Returns the number acknowledged.
    unsigned frame();
    uint64_t gp_commands() const { return gp_commands_; }

    // Paced voice processor on its own host thread (ADR 0039 option 2, ADR 0046). With a pace clock set, the frames due
    // on it run on this thread every kVpThreadPeriodNs of real time instead of from frame() on the guest thread, so a
    // guest thread that stalls (a long flip wait, a hitch) no longer starves the output: on the console (rc9, 773 s)
    // 135,219 VP frames (90 s) were skipped and 99 s concealed because the 4 ms service tick ran late. frame() then only
    // acknowledges GP commands. The VP and the MMIO handlers serialise on one spin lock (held for at most
    // kVpThreadChunk frames). An interrupt the VP raises is posted as before (IrqSink, lock-free) and `wake` (any host
    // thread; the game passes the scheduler's wake_idle) makes an idle dispatcher see it. on_start runs first on the
    // thread (the console pins it next to the audio thread). Returns false without a pace clock. Off (the default,
    // every replay and the harness without --apu-pace): nothing changes.
    // While the guest thread has not called frame() for kGuestStallNs of real time (a stall: a long flip wait, a
    // compile), the guest-fed voices (stream voices and the looping buffers the guest rewrites, ADR 0043) pause where
    // they are, fading out over one frame, and fade in when the guest is back: their writer is the stalled guest, so
    // playing on would only run them into the feed hold, which a title that refills from the play cursor answers with
    // no writes at all (on the host harness a 400 ms stall every 3 s gave 24 holds given up and 9 % replayed blocks).
    // Every other voice plays on. The guest calls frame() at least every 4 ms of its own time (the service tick).
    static constexpr int64_t kGuestStallNs = 50'000'000;
    static constexpr int64_t kVpThreadPeriodNs = 2'000'000;
    static constexpr unsigned kVpThreadChunk = 8;
    // rc11 audio diagnostics (no effect on the audio): per reading interval, how late the VP thread woke past its 2 ms period,
    // how long it waited for the shared spin lock, and how long one locked chunk of voice frames took (that is how long a
    // guest MMIO access can wait). vp_diag_take() returns the maxima since the last call and resets them.
    struct VpDiag {
        uint64_t iters = 0, late_max_ns = 0, lock_wait_max_ns = 0, chunk_max_ns = 0;
    };
    VpDiag vp_diag_take() {
        VpDiag d;
        d.iters = diag_iters_.exchange(0, std::memory_order_relaxed);
        d.late_max_ns = diag_late_max_.exchange(0, std::memory_order_relaxed);
        d.lock_wait_max_ns = diag_lock_max_.exchange(0, std::memory_order_relaxed);
        d.chunk_max_ns = diag_chunk_max_.exchange(0, std::memory_order_relaxed);
        return d;
    }
    bool start_vp_thread(void (*on_start)(), void (*wake)(void*), void* wake_user);
    void stop_vp_thread();
    bool vp_threaded() const { return vp_thread_on_.load(std::memory_order_acquire); }

    // Raises interrupt status bits (a source inside the APU model; none yet besides tests).
    void raise(uint32_t ists_bits);

    // Voice processor: runs `frames` 32-sample frames now (frame() calls it on the guest clock; tests call it
    // directly). Returns the frames run (fewer when the front end traps or is halted, or XCNTMODE is off).
    unsigned vp_run(unsigned frames);
    uint64_t vp_frames() const { return vp_frames_; }
    uint64_t vp_methods() const { return vp_methods_; }
    uint64_t vp_voices_on() const { return voices_on_; }
    uint64_t vp_voices_ended() const { return voices_ended_; }
    // Voice records the processor handled per list (0: 2D, 1: 3D, 2: multipass), counted per voice and frame.
    uint64_t vp_list_voices(unsigned list) const { return list < 3 ? list_voices_[list] : 0; }
    // A/B (apu_ab.hpp, default 0): bit n set = the voices of list n still run but are not reported to the mixer.
    void set_list_mute(unsigned mask) { list_mute_ = mask & 7u; }
    // Feed tracking (ADR 0043): where a guest-fed voice's read point passes the guest's write point.
    //  - stream voices: an SSL list (A or B) the processor moves on to that the guest has not re-armed since the
    //    processor last played it (no SSL A/B method, no segment write into its pages) would replay old packets;
    //  - looping buffer voices the guest rewrites in place (a streaming ring: a chunk's bytes were seen to change
    //    between two passes of the read point): the read point entering a chunk whose bytes are the same as the last
    //    time it played it would replay old samples.
    // Counted always ("stale"). With feed holds on (set_feed_hold, the default in the game NRO) such a voice is held at
    // that point instead (no position advance, no notifier, nothing to the mixer: silence for that voice only) until
    // the guest writes, at most kMaxHoldFrames per hold, so the processor never plays a guest-fed stream faster than
    // the guest feeds it. Every other voice keeps playing at the pace clock.
    struct FeedStats {
        uint64_t ssl_flips = 0, ssl_stale = 0;            // stream list changes; changes onto a list not re-armed
        uint64_t ring_voices = 0, ring_rewrites = 0, ring_stale = 0;  // looping buffers seen rewritten; stale entries
        uint64_t held_frames = 0, holds = 0, hold_timeouts = 0;       // voice frames held; holds; holds given up
        // ADR 0046 (the VP on its own thread): guest-fed voices paused while the guest thread is stalled; voice frames
        uint64_t stall_pauses = 0, stall_frames = 0;
        // rc11 lane C: frames due on the VP thread that did not run (their time is gone: the output falls short of 48 kHz
        // of real time and the pacer conceals the gap). By the front end's mode when the step stopped: trapped (an
        // idle-voice trap the guest has not acknowledged yet; the FE mode bits include the halted bit), halted (the guest
        // halted the FE), other (XCNTMODE off, no voice table).
        uint64_t lost_trapped = 0, lost_halted = 0, lost_other = 0;
    };
    const FeedStats& feed_stats() const { return feed_; }
    // rc11 lane C (VP thread only; the game NRO and the harness turn it on unless NGB_APU_TRAP=0; the class default stays
    // off for replays and unit tests): a pending idle-voice trap no longer stops the voice processor. The trapping frame plays on; while the trap waits for the guest, further idle voices are skipped (each is
    // reported once the guest acknowledges the one before, as now). Off: the VP stops at the trap until the guest clears it.
    void set_trap_run(bool on) { trap_run_ = on; }
    // rc11 lane C (NGB_APU_STALL_MS, harness/console A/B): the guest-stall pause threshold (kGuestStallNs by default).
    void set_guest_stall_ms(unsigned ms) { guest_stall_ns_ = ms ? int64_t(ms) * 1'000'000 : kGuestStallNs; }
    int64_t guest_stall_ns() const { return guest_stall_ns_; }
    bool trap_run() const { return trap_run_; }
    void set_feed_hold(bool on) { feed_hold_ = on; }
    void set_feed_resume_frames(uint32_t n) { feed_resume_ = n; }  // default kResumeFrames (harness A/B)
    bool feed_hold() const { return feed_hold_; }
    static constexpr unsigned kRingBlocks = 1024, kMinBlockFrames = 64;
    // Frames the guest must have written ahead before a held ring voice resumes. 0 (resume at once) measured best on the
    // host harness: 50 ms halves the number of pauses but doubles the silence (ADR 0043). Harness A/B only.
    static constexpr uint32_t kResumeFrames = 0;
    // 2 s, then play on (a writer that rewrote the same bytes). 500 ms before ADR 0046: with the voice processor on its
    // own thread a guest stall (up to 916 ms on the console) no longer stops it, and a 400 ms stall every 3 s gave 21
    // timeouts and 2.8 % replayed output blocks on the host harness.
    static constexpr uint32_t kMaxHoldFrames = 3000;
    uint64_t vp_notifies() const { return notifies_; }
    uint64_t vp_traps() const { return traps_; }

    static bool mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value);
    static bool mmio_write(void* user, uint32_t off, unsigned size, uint64_t value);

private:
    uint32_t reg(uint32_t off) const { return static_cast<uint32_t>(regs_.peek(off, 4)); }
    void store(uint32_t off, uint32_t v);
    void update_irq();
    // Voice processor internals (apu.cpp). Voice structure access goes through ram_; a missing page reads 0.
    void fe_method(uint32_t method, uint32_t arg);
    uint32_t voice_rd(uint32_t v, uint32_t field) const;
    void voice_wr(uint32_t v, uint32_t field, uint32_t mask, uint32_t value);
    uint32_t phys_rd32(uint32_t pa) const;
    void phys_wr32(uint32_t pa, uint32_t v);
    void voice_off(uint32_t v);
    void notify(uint32_t v, unsigned notifier);
    bool vp_runnable() const;
    bool vp_frame();  // false: the front end trapped
    bool vp_frame_lists();
    void idle_voice_trap(uint32_t v);  // SE2FE_IDLE_VOICE: the FE trapped, the trap interrupt raised
    ApuVoiceFrame tap_frame(uint32_t v, uint32_t fmt, uint32_t frac, double step_per_frame) const;
    void vp_voice(uint32_t v);

    struct VoiceState {
        uint32_t ssl_base[2] = {0, 0};
        uint8_t ssl_count[2] = {0, 0};
        uint8_t ssl_index = 0, ssl_seg = 0;
        bool locked = false;
        uint32_t frac = 0;  // sub-sample position, 1/65536
        // Feed tracking (see FeedStats).
        bool ssl_armed[2] = {true, true};  // re-armed by the guest since the processor last played the list
        uint32_t hold = 0;                 // frames held in the current hold (0: not held)
        uint32_t rb_ba = 0, rb_lbo = 0, rb_ebo = 0, rb_fmt = 0, rb_blk = 0;  // the tracked buffer (0 blk: none)
        int32_t rb_cur = -1;               // block the read point is in
        bool rb_fed = false;               // a block was seen rewritten: a guest-fed ring
        bool resume = false;               // the next record fades in (after a hold)
        bool fresh = false;                // switched on since the last record (ApuVoiceFrame::fresh)
        bool stalled = false;              // paused while the guest thread is stalled (ADR 0046)
    };
    // Per voice: block hashes taken when the read point entered each block (0: not played or silent).
    uint32_t rb_sig_[kMaxVoices][kRingBlocks] = {};
    void ssl_written(uint32_t page);
    uint32_t buf_hash(uint32_t ba, uint32_t fmt, uint32_t s0, uint32_t s1) const;
    bool ring_check(uint32_t v, VoiceState& s, uint32_t fmt, uint32_t cbo, uint32_t n, uint32_t lbo, uint32_t ebo);

    StubDevice regs_;
    VoiceState voices_[kMaxVoices];
    uint32_t ssl_base_page_ = 0;
    uint32_t inbuf_sge_handle_ = 0;
    uint8_t hrtf_submix_[4] = {0, 1, 2, 3};
    int64_t vp_last_ns_ = -1;
    Clock pace_;
    int64_t pace_last_ns_ = -1, pace_origin_ns_ = -1, pace_origin_guest_ns_ = 0;
    uint64_t pace_skipped_ = 0;
    uint64_t list_voices_[3] = {0, 0, 0};
    FeedStats feed_;
    bool feed_hold_ = false;
    bool trap_run_ = false;
    uint32_t feed_resume_ = kResumeFrames;
    unsigned list_mute_ = 0, cur_list_ = 0;
    uint64_t vp_frames_ = 0, vp_methods_ = 0, voices_on_ = 0, voices_ended_ = 0, notifies_ = 0, traps_ = 0;
    RamView ram_;
    ApuVoiceTap* attached_tap_ = nullptr;   // the tap attach() was last called on
    bool audio_gate_passed_ = false;
    Clock clock_;
    IrqSink* irq_ = nullptr;
    uint64_t notifier_writes_ = 0, pio_free_reads_ = 0, gp_commands_ = 0;

    // The VP thread (start_vp_thread) and the lock it shares with the MMIO handlers and frame(). A spin lock, not a
    // mutex: the MMIO handlers may run in the fault handler, and the holder keeps it for microseconds.
    mutable std::atomic_flag mu_ = ATOMIC_FLAG_INIT;
    void lock() const;
    void unlock() const { mu_.clear(std::memory_order_release); }
    struct Guard {
        const Apu& a;
        explicit Guard(const Apu& x) : a(x) { a.lock(); }
        ~Guard() { a.unlock(); }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    };
    unsigned gp_mailbox();  // the GP command acknowledgement of frame()
    int64_t pace_due(int64_t now);  // frames due on the pace clock at `now` (catch-up capped, the rest skipped)
    void vp_thread_main(void (*on_start)(), void (*wake)(void*), void* wake_user);
    std::thread vp_thread_;
    std::atomic<bool> vp_thread_on_{false}, vp_thread_stop_{false};
    int64_t vp_guest_ns_ = -1;  // on the VP thread: the guest time of the frame being run (pace clock based)
    std::atomic<uint64_t> diag_iters_{0}, diag_late_max_{0}, diag_lock_max_{0}, diag_chunk_max_{0};   // vp_diag_take()
    static void diag_max(std::atomic<uint64_t>& a, int64_t v) {   // one writer (the VP thread): no CAS needed
        if (v > 0 && static_cast<uint64_t>(v) > a.load(std::memory_order_relaxed)) a.store(static_cast<uint64_t>(v), std::memory_order_relaxed);
    }
    std::atomic<int64_t> guest_alive_ns_{-1};  // pace clock at the guest thread's last frame()
    bool guest_stalled_ = false;               // VP thread: the guest-fed voices pause (kGuestStallNs)
    int64_t guest_stall_ns_ = kGuestStallNs;   // set_guest_stall_ms
    bool stall_pause(uint32_t v, VoiceState& s, uint32_t fmt, uint32_t frac, double step, uint32_t la);
};

}  // namespace ngb::dev
