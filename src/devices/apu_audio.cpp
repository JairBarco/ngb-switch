// SPDX-License-Identifier: GPL-3.0-or-later
#include "apu_audio.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

// No fused multiply-add: the mix must give the same bits on every host (golden checksums in tests).
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

namespace ngb::dev {

namespace {
uint64_t now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
size_t pow2_at_least(size_t n) {
    size_t p = 16;
    while (p < n) p <<= 1;
    return p;
}
}  // namespace

ApuAudio::ApuAudio(platform::AudioSink* sink, Options o)
    : sink_(sink), opt_(std::move(o)), ring_(pow2_at_least(opt_.ring_slots)), mask_(ring_.size() - 1),
      mixer_(std::make_unique<ApuMixer>()) {
    if (opt_.block_frames == 0) opt_.block_frames = 240;
    if (opt_.scalar_mixer) mixer_->set_simd(false);
    if (opt_.front_bins_only) mixer_->set_front_bins_only(true);
    mixer_->set_interp(opt_.interp);
    mixer_->set_declick(opt_.declick);
    mixer_->set_iso(opt_.iso_nohrtf, opt_.iso_flat);
    mixer_->set_reverb(opt_.reverb);
    reverb_want_ = opt_.reverb;
    lookahead_ = mixer_->lookahead();
    block_.assign(size_t(opt_.block_frames) * 2, 0);
    timeline_.reserve(opt_.timeline_seconds);
    // Last: the box replays the title's latest listener call into set_listener.
    if (opt_.reverb_scene)
        I3dl2ListenerBox::get().bind([](void* u, const I3dl2Params& p) { static_cast<ApuAudio*>(u)->set_listener(p); }, this);
}

ApuAudio::~ApuAudio() {
    I3dl2ListenerBox::get().unbind(this);
    stop();
}

// ---- per-scene reverb parameters (any thread) ----------------------------------------------------------------------

void ApuAudio::stage_locked(const I3dl2Params& p) {
    staged_ = std::make_unique<I3dl2Reverb>(p);  // measures its impulse response here, not on the audio thread
    staged_ready_.store(true, std::memory_order_release);
}

void ApuAudio::set_reverb(bool on) {
    {
        std::lock_guard<std::mutex> l(lis_m_);
        // Turned on after the title set an environment: prepare it now (it was only remembered while off).
        if (on && !reverb_want_ && opt_.reverb_scene && lis_.have) stage_locked(lis_.latest);
        reverb_want_ = on;
    }
    reverb_req_.store(on ? 1 : 0, std::memory_order_release);
}

void ApuAudio::set_listener(const I3dl2Params& p) {
    std::lock_guard<std::mutex> l(lis_m_);
    ++lis_.calls;
    if (lis_.have && lis_.latest == p) return;
    lis_.have = true;
    lis_.latest = p;
    ++lis_.changes;
    if (reverb_want_) stage_locked(p);
    if (lis_lines_.size() >= 64) {
        lis_lines_.erase(lis_lines_.begin());
        ++lis_lost_;
    }
    const int64_t ns = last_guest_ns_.load(std::memory_order_relaxed);
    char b[320];
    std::snprintf(b, sizeof b,
                  "APU_I3DL2 n=%llu t=%.1fs room=%d room_hf=%d decay_s=%.2f hf_ratio=%.2f refl=%d refl_delay_ms=%.0f "
                  "reverb=%d reverb_delay_ms=%.0f diffusion=%.0f density=%.0f hf_ref=%.0f reverb_on=%d lost=%llu",
                  static_cast<unsigned long long>(lis_.changes), ns < 0 ? -1.0 : static_cast<double>(ns) / 1e9, p.room_mb,
                  p.room_hf_mb, static_cast<double>(p.decay_s), static_cast<double>(p.decay_hf_ratio), p.reflections_mb,
                  static_cast<double>(p.reflections_delay_s) * 1e3, p.reverb_mb, static_cast<double>(p.reverb_delay_s) * 1e3,
                  static_cast<double>(p.diffusion), static_cast<double>(p.density), static_cast<double>(p.hf_ref),
                  reverb_want_ ? 1 : 0, static_cast<unsigned long long>(lis_lost_));
    lis_lines_.emplace_back(b);
}

ApuAudio::ListenerStats ApuAudio::listener_stats() const {
    std::lock_guard<std::mutex> l(lis_m_);
    return lis_;
}

size_t ApuAudio::listener_lines(std::vector<std::string>* out) {
    std::lock_guard<std::mutex> l(lis_m_);
    const size_t n = lis_lines_.size();
    if (out) out->insert(out->end(), lis_lines_.begin(), lis_lines_.end());
    lis_lines_.clear();
    return n;
}

// ---- producer (guest thread) -------------------------------------------------------------------------------------

void ApuAudio::attach(RamView ram) {
    if (ram_ready_.load(std::memory_order_acquire)) return;  // once: the consumer may be reading it
    ram_ = ram;
    ram_ready_.store(true, std::memory_order_release);
}

void ApuAudio::frame_begin(int64_t guest_ns) {
    in_frame_ = true;
    overflow_ = false;
    pending_ = 0;
    w_ = head_.load(std::memory_order_relaxed);
    if (w_ - tail_.load(std::memory_order_acquire) >= ring_.size()) {
        overflow_ = true;
        return;
    }
    Slot& h = ring_[w_ & mask_];
    h.header = 1;
    h.count = 0;
    h.guest_ns = guest_ns;
}

void ApuAudio::voice(const ApuVoiceFrame& f) {
    if (!in_frame_ || overflow_) return;
    const uint64_t at = w_ + 1 + pending_;
    if (at - tail_.load(std::memory_order_acquire) >= ring_.size()) {
        overflow_ = true;
        return;
    }
    Slot& s = ring_[at & mask_];
    s.header = 0;
    s.f = f;
    ++pending_;
}

void ApuAudio::frame_end() {
    if (!in_frame_) return;
    in_frame_ = false;
    if (overflow_) {
        frames_dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ring_[w_ & mask_].count = pending_;
    head_.store(w_ + 1 + pending_, std::memory_order_release);
    frames_in_.fetch_add(1, std::memory_order_relaxed);
    if (opt_.synchronous) drain();
}

// ---- consumer (audio thread) -------------------------------------------------------------------------------------

void ApuAudio::emit(const float* acc, int64_t guest_ns) {
    int16_t* out = block_.data() + block_fill_ * 2;
    uint32_t clipped = 0;
    const uint32_t loud = ApuMixer::emit_block(acc, out, mixer_->simd(), &clipped);
    if (clipped) {
        clipped_samples_.fetch_add(clipped, std::memory_order_relaxed);
        clipped_blocks_.fetch_add(1, std::memory_order_relaxed);
    }
    nonsilent_.fetch_add(loud, std::memory_order_relaxed);
    out_frames_.fetch_add(ApuMixer::kFrame, std::memory_order_relaxed);
    if (guest_ns >= 0 && opt_.timeline_seconds) {
        const size_t sec = static_cast<size_t>(guest_ns / 1000000000ll);
        if (sec < opt_.timeline_seconds) {
            if (timeline_.size() <= sec) timeline_.resize(sec + 1);
            timeline_[sec].frames += ApuMixer::kFrame;
            timeline_[sec].nonsilent += loud;
        }
    }
    block_fill_ += ApuMixer::kFrame;
}

void ApuAudio::flush() {
    if (!block_fill_) return;
    if (sink_) sink_->write(block_.data(), block_fill_);
    blocks_.fetch_add(1, std::memory_order_relaxed);
    mix_ns_.fetch_add(block_ns_, std::memory_order_relaxed);
    if (block_ns_ > max_block_ns_.load(std::memory_order_relaxed)) max_block_ns_.store(block_ns_, std::memory_order_relaxed);
    block_fill_ = 0;
    block_ns_ = 0;
}

size_t ApuAudio::drain() {
    if (ram_ready_.load(std::memory_order_acquire)) mixer_->set_ram(ram_);
    if (const int rv = reverb_req_.exchange(-1, std::memory_order_acq_rel); rv >= 0) mixer_->set_reverb(rv != 0);
    // Per-scene parameters: a reverb prepared by set_listener / set_reverb. A busy lock (another one being prepared)
    // is left for the next call: the audio thread never waits here.
    if (staged_ready_.load(std::memory_order_acquire) && lis_m_.try_lock()) {
        if (staged_ready_.exchange(false, std::memory_order_acq_rel) && staged_) {
            mixer_->swap_reverb(*staged_);
            ++lis_.applied;
        }
        lis_m_.unlock();
    }
    uint64_t t = tail_.load(std::memory_order_relaxed);
    const uint64_t h = head_.load(std::memory_order_acquire);
    size_t frames = 0;
    float acc[ApuMixer::kFrame * 2];
    while (t < h) {
        const Slot& hd = ring_[t & mask_];
        const uint32_t n = hd.header ? hd.count : 0;
        const int64_t gns = hd.guest_ns;
        last_guest_ns_.store(gns, std::memory_order_relaxed);
        const uint64_t t0 = now_ns();
        std::fill(std::begin(acc), std::end(acc), 0.0f);
        mixer_->begin_frame();
        for (uint32_t i = 0; i < n; ++i) mixer_->mix_voice(ring_[(t + 1 + i) & mask_].f, acc);
        mixer_->end_frame(acc);
        mixer_->apply_reverb(acc);
        t += 1 + n;
        tail_.store(t, std::memory_order_release);  // the slots are free once mixed
        if (block_fill_ + ApuMixer::kFrame > opt_.block_frames) flush();
        emit(acc, gns);
        block_ns_ += now_ns() - t0;
        if (block_fill_ + ApuMixer::kFrame > opt_.block_frames) flush();
        voice_records_.fetch_add(n, std::memory_order_relaxed);
        if (n > max_voices_.load(std::memory_order_relaxed)) max_voices_.store(n, std::memory_order_relaxed);
        ++frames;
    }
    frames_mixed_.fetch_add(frames, std::memory_order_relaxed);
    effect_only_.store(mixer_->effect_only(), std::memory_order_relaxed);
    adpcm_rewrites_.store(mixer_->adpcm_rewrites(), std::memory_order_relaxed);
    unsupported_.store(mixer_->unsupported(), std::memory_order_relaxed);
    gain_steps_.store(mixer_->gain_steps(), std::memory_order_relaxed);
    hard_starts_.store(mixer_->hard_starts(), std::memory_order_relaxed);
    hard_stops_.store(mixer_->hard_stops(), std::memory_order_relaxed);
    declicks_.store(mixer_->declicks(), std::memory_order_relaxed);
    return frames;
}

void ApuAudio::run() {
    if (opt_.on_thread_start) opt_.on_thread_start();
    while (running_.load(std::memory_order_acquire)) {
        const size_t n = drain();
        if (sink_) sink_->service();
        if (!n) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

bool ApuAudio::start() {
    if (opt_.synchronous) return true;  // mixed in frame_end
    if (running_.load()) return true;
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { run(); });
    return true;
}

void ApuAudio::stop() {
    if (running_.exchange(false) && thread_.joinable()) thread_.join();
    drain();
    flush();
}

ApuAudio::Stats ApuAudio::stats() const {
    Stats s;
    s.frames_in = frames_in_.load();
    s.frames_dropped = frames_dropped_.load();
    s.frames_mixed = frames_mixed_.load();
    s.voice_records = voice_records_.load();
    s.out_frames = out_frames_.load();
    s.nonsilent_frames = nonsilent_.load();
    s.blocks = blocks_.load();
    s.mix_ns = mix_ns_.load();
    s.max_block_ns = max_block_ns_.load();
    s.max_voices = max_voices_.load();
    s.effect_only = effect_only_.load();
    s.adpcm_rewrites = adpcm_rewrites_.load();
    s.unsupported = unsupported_.load();
    s.clipped_samples = clipped_samples_.load();
    s.clipped_blocks = clipped_blocks_.load();
    s.gain_steps = gain_steps_.load();
    s.hard_starts = hard_starts_.load();
    s.hard_stops = hard_stops_.load();
    s.declicks = declicks_.load();
    return s;
}

}  // namespace ngb::dev
