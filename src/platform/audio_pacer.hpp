// SPDX-License-Identifier: GPL-3.0-or-later
// Real-time reader of the AudioRing for an output device (ADR 0039): the device feeder (audout on Switch, AudioQueue
// on the macOS harness) asks for a fixed number of frames at the device's own rate; the pacer answers from the ring
// with a jitter buffer, underrun concealment and drift correction, so a producer that arrives in bursts (the VP runs
// at the guest's vblank or service tick) or at a slightly different rate is heard as one continuous stream.
//
//   - Jitter buffer: playback (re)starts only once the ring holds `target_frames` (default 60 ms); the device queue
//     adds its own buffers on top (audout: 4 x 512 frames).
//   - Concealment: when the ring cannot cover a request, the frames it has are played, the last sample decays to
//     silence over `fade_frames` (2 ms) and the rest of the request is silence; the next start fades in over the same
//     length. No hard cut from a sample to 0, so no click; counted as one underrun.
//   - Drift: the fill (smoothed over about 0.5 s) steers a linear-interpolation resampler within +-max_ppm (0.5 %,
//     below a tenth of a semitone): above target the stream is read slightly faster, below slightly slower.
//     NGB_APU_SRC (apu_ab.hpp, `interp`, default linear): a cubic or windowed-sinc kernel (audio_interp.hpp) instead,
//     with the kernel's history kept across requests (cleared at each start and overflow cut).
//   - Overflow: a fill above `high_frames` (default 2 x target: a burst after a guest stall, or a producer that runs
//     fast) is cut back to the target at once with a `fade_frames` crossfade, counted as dropped frames.
// One consumer thread only (the ring is SPSC). Counters are atomics so another thread may read stats().
// Header-only so every build that links audio_ring.cpp gets it without a new source file in its lists.
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "audio_interp.hpp"
#include "audio_ring.hpp"

namespace ngb::platform {

struct PacerConfig {
    unsigned target_frames = 2880;  // 60 ms at 48 kHz
    unsigned restart_frames = 0;    // fill needed to (re)start; 0 = target_frames
    unsigned high_frames = 0;       // above it, cut back to target; 0 = 2 * target_frames
    unsigned fade_frames = 96;      // 2 ms
    unsigned replay_frames = 960;   // concealment replays the last 20 ms played, ping-pong (no seam click) ...
    unsigned hold_frames = 2400;    // ... fading out over 50 ms; 0 = just the fade_frames decay of the last sample
                                    // (NGB_APU_CONCEAL=fade, apu_ab.hpp: no audio is repeated)
    unsigned max_ppm = 5000;        // drift correction bound
    double smooth_s = 0.5;          // fill smoothing time constant
    double integral_s = 15.0;       // integral time of the drift controller; 0 = proportional only
    Interp interp = Interp::Linear;  // drift resampler kernel (NGB_APU_SRC)
    // NGB_APU_DRIFT=v2 (RC12 spec 4.5, default off = the shipped controller, bit for bit):
    //  - slew limit: the correction moves by at most slew_ppm_per_s (no audible pitch step);
    //  - anti-windup: the integral does not grow while the output is at its bound and the error pushes further;
    //  - discontinuities (a restart after an underrun, an overflow cut): the integral returns to its last settled value
    //    (what it had learned of the two clocks before the stall bent it) and holds still for settle_s while the fill
    //    average recovers. Rate control never chases a stall.
    bool drift_v2 = false;
    unsigned slew_ppm_per_s = 1000;
    double settle_s = 1.0;
};

class AudioPacer {
public:
    struct Stats {
        uint64_t reads = 0;             // device requests answered
        uint64_t played_frames = 0;     // frames handed to the device since the first start (sound or concealment)
        uint64_t underruns = 0;         // starvations while playing (each one a fade to silence)
        uint64_t concealed_frames = 0;  // silence / decay frames handed out after the first start
        // What the concealed frames were (they add up to concealed_frames): frames replayed from the tail of what was
        // just played (repeated audio), frames made up by decaying the last sample (synthesized), and plain silence
        // (missing audio). An underrun count alone does not say how much of each was heard.
        uint64_t replayed_frames = 0, synthesized_frames = 0, silence_frames = 0;
        uint64_t dropped_frames = 0;    // frames cut on overflow
        uint64_t starts = 0;            // starts and restarts after an underrun
        uint64_t fill_sum = 0, fill_reads = 0;  // ring fill at each request while playing (average = sum / reads)
        uint64_t fill_min = 0, fill_max = 0;    // while playing
        uint64_t fill = 0;              // ring fill at the last request
        int64_t ratio_ppm = 0;          // current read-rate correction
        bool playing = false;
    };

    explicit AudioPacer(AudioRing& r, PacerConfig c = PacerConfig())
        : r_(r), c_(c), kern_(InterpKernel::get(c.interp)) {
        if (!c_.target_frames) c_.target_frames = 1;
        if (!c_.restart_frames) c_.restart_frames = c_.target_frames;
        if (!c_.high_frames) c_.high_frames = 2 * c_.target_frames;
        if (c_.high_frames > r_.capacity()) c_.high_frames = static_cast<unsigned>(r_.capacity());
        if (c_.restart_frames > c_.high_frames) c_.restart_frames = c_.high_frames;
        if (c_.target_frames > c_.high_frames) c_.target_frames = c_.high_frames;
        if (!c_.fade_frames) c_.fade_frames = 1;
        fill_min_.store(UINT64_MAX, std::memory_order_relaxed);
        // RC12 spec 4.3: no allocation on the device thread for any request up to kPreallocFrames (audout asks for
        // 512): the scratch buffers are sized here; a larger request still grows them once.
        const size_t need = kPreallocFrames + kPreallocFrames / 100 + InterpKernel::kMaxTaps + 2;  // +1 % drift, kernel look-ahead
        in_.resize(need * 2);
        xf_.resize(size_t(c_.fade_frames) * 2);
        if (kern_) { fl_.resize(kHist + need); fr_.resize(kHist + need); }
        if (c_.replay_frames && c_.hold_frames) tail_.assign(size_t(c_.replay_frames) * 2, 0);
    }
    static constexpr size_t kPreallocFrames = 4096;
    AudioPacer(const AudioPacer&) = delete;
    AudioPacer& operator=(const AudioPacer&) = delete;

    const PacerConfig& config() const { return c_; }
    AudioRing& ring() { return r_; }

    // Always fills n interleaved stereo frames.
    void read(int16_t* out, size_t n) {
        if (!n) return;
        reads_.fetch_add(1, std::memory_order_relaxed);
        size_t fill = r_.available();
        fill_.store(fill, std::memory_order_relaxed);
        if (!playing_) {
            if (fill < c_.restart_frames) {
                conceal(out, 0, n);
                return;
            }
            playing_ = true;
            playing_flag_.store(true, std::memory_order_relaxed);
            started_ = true;
            starts_.fetch_add(1, std::memory_order_relaxed);
            frac_ = 0.0;
            ema_ = static_cast<double>(fill);
            fade_in_ = c_.fade_frames;
            decay_left_ = 0;
            clear_history();
            drift_discontinuity();
        }
        // Fill statistics and the drift controller.
        fill_sum_.fetch_add(fill, std::memory_order_relaxed);
        fill_reads_.fetch_add(1, std::memory_order_relaxed);
        if (fill < fill_min_.load(std::memory_order_relaxed)) fill_min_.store(fill, std::memory_order_relaxed);
        if (fill > fill_max_.load(std::memory_order_relaxed)) fill_max_.store(fill, std::memory_order_relaxed);
        const double a = std::min(1.0, static_cast<double>(n) / (kOutputRate * std::max(0.001, c_.smooth_s)));
        ema_ += a * (static_cast<double>(fill) - ema_);
        const double err = (ema_ - c_.target_frames) / c_.target_frames;
        // PI controller: the proportional part alone settles with a standing fill error proportional to the rate
        // mismatch (0.3 % -> 30 % under target, so bursts underrun); the integral part learns the mismatch and
        // re-centres the fill on the target.
        const double kp = 2.0 * c_.max_ppm;
        double ppm = err * kp;
        if (c_.integral_s > 0.0) {
            bool integrate = true;
            if (c_.drift_v2) {
                const double un = ppm + i_ppm_;  // unclamped output
                if ((un > double(c_.max_ppm) && err > 0) || (un < -double(c_.max_ppm) && err < 0)) integrate = false;
                if (settle_left_ > 0.0) integrate = false;
            }
            if (integrate) i_ppm_ += err * kp * (static_cast<double>(n) / kOutputRate) / c_.integral_s;
            i_ppm_ = std::max(-double(c_.max_ppm), std::min(double(c_.max_ppm), i_ppm_));
            ppm += i_ppm_;
        }
        ppm = std::max(-double(c_.max_ppm), std::min(double(c_.max_ppm), ppm));
        if (c_.drift_v2) {
            const double dt = static_cast<double>(n) / kOutputRate;
            const double step = double(c_.slew_ppm_per_s) * dt;
            ppm = std::max(out_ppm_ - step, std::min(out_ppm_ + step, ppm));
            out_ppm_ = ppm;
            if (settle_left_ > 0.0) {
                settle_left_ -= dt;
            } else if (std::fabs(err) < 0.25) {
                // The integral while the loop is quiet: what it knows of the clocks (5 s average).
                i_settled_ += (i_ppm_ - i_settled_) * std::min(1.0, dt / 5.0);
            }
        }
        const double ratio = 1.0 + ppm * 1e-6;
        ratio_ppm_.store(static_cast<int64_t>(std::lround(ppm)), std::memory_order_relaxed);

        // Overflow: cut back to the target with a crossfade from the old position into the new one.
        size_t xf = 0;
        if (fill > c_.high_frames) {
            xf = std::min<size_t>({c_.fade_frames, n, fill});
            ensure(xf_, xf);
            const size_t got = r_.peek(xf_.data(), 0, xf);
            xf = got;
            const size_t cut = r_.consume(fill - c_.target_frames);
            dropped_.fetch_add(cut, std::memory_order_relaxed);
            fill -= cut;
            frac_ = 0.0;
            ema_ = static_cast<double>(fill);
            clear_history();
            drift_discontinuity();
        }

        const size_t need = static_cast<size_t>(std::floor(frac_ + double(n - 1) * ratio)) + 1 + (kern_ ? kern_->after() : 1);
        if (fill < need) {
            // Underrun: play what is there at the nominal rate, then decay to silence; restart on refill.
            size_t k = std::min(fill, n);
            if (k) {
                k = r_.peek(out, 0, k);
                r_.consume(k);
                apply_fades(out, k, xf);
                last_[0] = out[(k - 1) * 2];
                last_[1] = out[(k - 1) * 2 + 1];
                remember(out, k);
            }
            underruns_.fetch_add(1, std::memory_order_relaxed);
            decay_total_ = (c_.hold_frames && c_.replay_frames && tail_n_) ? c_.hold_frames : c_.fade_frames;
            decay_left_ = (last_[0] | last_[1]) ? decay_total_ : 0;
            playing_ = false;
            playing_flag_.store(false, std::memory_order_relaxed);
            played_.fetch_add(k, std::memory_order_relaxed);
            conceal(out, k, n);
            return;
        }
        ensure(in_, need);
        r_.peek(in_.data(), 0, need);
        if (kern_) {
            resample_kernel(out, n, need, ratio, xf);
            return;
        }
        double pos = frac_;
        for (size_t i = 0; i < n; ++i) {
            const size_t j = static_cast<size_t>(pos);
            const float t = static_cast<float>(pos - double(j));
            for (int ch = 0; ch < 2; ++ch) {
                const float s0 = in_[j * 2 + ch], s1 = in_[(j + 1) * 2 + ch];
                out[i * 2 + ch] = clamp16(s0 + (s1 - s0) * t);
            }
            pos += ratio;
        }
        const size_t used = static_cast<size_t>(pos);
        r_.consume(used);
        frac_ = pos - double(used);
        apply_fades(out, n, xf);
        last_[0] = out[(n - 1) * 2];
        last_[1] = out[(n - 1) * 2 + 1];
        remember(out, n);
        played_.fetch_add(n, std::memory_order_relaxed);
    }

    // NGB_APU_DRIFT=v2: after a restart or an overflow cut the integral goes back to its settled value and waits.
    void drift_discontinuity() {
        if (!c_.drift_v2) return;
        i_ppm_ = i_settled_;
        out_ppm_ = i_settled_;  // a restart fades in from silence, a cut crossfades: no pitch step to hide
        settle_left_ = c_.settle_s;
    }
    void clear_history() {
        std::fill(std::begin(hist_l_), std::end(hist_l_), 0.0f);
        std::fill(std::begin(hist_r_), std::end(hist_r_), 0.0f);
    }
    // The kernel path of read(): in_ holds `need` frames from the ring's read point; the kernel's history (the frames
    // consumed before it) sits in front of them.
    void resample_kernel(int16_t* out, size_t n, size_t need, double ratio, size_t xf) {
        const size_t h = kern_->before();
        if (fl_.size() < h + need) { fl_.resize(h + need); fr_.resize(h + need); }
        for (size_t j = 0; j < h; ++j) { fl_[j] = hist_l_[kHist - h + j]; fr_[j] = hist_r_[kHist - h + j]; }
        for (size_t j = 0; j < need; ++j) { fl_[h + j] = in_[j * 2]; fr_[h + j] = in_[j * 2 + 1]; }
        float w[InterpKernel::kMaxTaps];
        double pos = frac_;
        for (size_t i = 0; i < n; ++i) {
            const size_t j = static_cast<size_t>(pos);
            kern_->weights(static_cast<float>(pos - double(j)), w);
            out[i * 2] = clamp16(kern_->apply(&fl_[h + j], w));
            out[i * 2 + 1] = clamp16(kern_->apply(&fr_[h + j], w));
            pos += ratio;
        }
        const size_t used = static_cast<size_t>(pos);
        // The kHist frames before the new read point (fl_ index h + used); a short request keeps older history.
        float nl[kHist], nr[kHist];
        for (size_t j = 0; j < kHist; ++j) {
            const size_t at = h + used + j;  // fl_ index (fl_[0, h) mirrors the tail of the old history)
            nl[j] = at >= kHist ? fl_[at - kHist] : hist_l_[at - h];
            nr[j] = at >= kHist ? fr_[at - kHist] : hist_r_[at - h];
        }
        std::copy(std::begin(nl), std::end(nl), std::begin(hist_l_));
        std::copy(std::begin(nr), std::end(nr), std::begin(hist_r_));
        r_.consume(used);
        frac_ = pos - double(used);
        apply_fades(out, n, xf);
        last_[0] = out[(n - 1) * 2];
        last_[1] = out[(n - 1) * 2 + 1];
        remember(out, n);
        played_.fetch_add(n, std::memory_order_relaxed);
    }

    Stats stats() const {
        Stats s;
        s.reads = reads_.load(std::memory_order_relaxed);
        s.played_frames = played_.load(std::memory_order_relaxed);
        s.underruns = underruns_.load(std::memory_order_relaxed);
        s.concealed_frames = concealed_.load(std::memory_order_relaxed);
        s.replayed_frames = replayed_.load(std::memory_order_relaxed);
        s.synthesized_frames = synthesized_.load(std::memory_order_relaxed);
        s.silence_frames = silence_.load(std::memory_order_relaxed);
        s.dropped_frames = dropped_.load(std::memory_order_relaxed);
        s.starts = starts_.load(std::memory_order_relaxed);
        s.fill_sum = fill_sum_.load(std::memory_order_relaxed);
        s.fill_reads = fill_reads_.load(std::memory_order_relaxed);
        const uint64_t mn = fill_min_.load(std::memory_order_relaxed);
        s.fill_min = mn == UINT64_MAX ? 0 : mn;
        s.fill_max = fill_max_.load(std::memory_order_relaxed);
        s.fill = fill_.load(std::memory_order_relaxed);
        s.ratio_ppm = ratio_ppm_.load(std::memory_order_relaxed);
        s.playing = playing_flag_.load(std::memory_order_relaxed);
        return s;
    }

private:
    static int16_t clamp16(float v) {
        const long r = std::lround(v);
        return static_cast<int16_t>(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
    static void ensure(std::vector<int16_t>& v, size_t frames) {
        if (v.size() < frames * 2) v.resize(frames * 2);
    }
    // Fade-in after a start, and the overflow crossfade (xf frames of the old position fading out).
    void apply_fades(int16_t* out, size_t n, size_t xf) {
        for (size_t i = 0; i < xf && i < n; ++i) {
            const float w = float(i + 1) / float(xf + 1);
            for (int ch = 0; ch < 2; ++ch)
                out[i * 2 + ch] = clamp16(float(xf_[i * 2 + ch]) * (1.0f - w) + float(out[i * 2 + ch]) * w);
        }
        if (!fade_in_) return;
        const unsigned total = c_.fade_frames;
        for (size_t i = 0; i < n && fade_in_; ++i, --fade_in_) {
            const float g = float(total - fade_in_ + 1) / float(total + 1);
            out[i * 2] = clamp16(out[i * 2] * g);
            out[i * 2 + 1] = clamp16(out[i * 2 + 1] * g);
        }
    }
    // Keep the newest replay_frames played, for concealment.
    void remember(const int16_t* out, size_t n) {
        const size_t R = c_.replay_frames;
        if (!R || !c_.hold_frames) return;
        if (tail_.size() < R * 2) tail_.assign(R * 2, 0);
        if (n >= R) {
            std::copy(out + (n - R) * 2, out + n * 2, tail_.begin());
            tail_n_ = R;
        } else {
            std::copy(tail_.begin() + n * 2, tail_.begin() + R * 2, tail_.begin());
            std::copy(out, out + n * 2, tail_.begin() + (R - n) * 2);
            tail_n_ = std::min<size_t>(R, tail_n_ + n);
        }
    }
    // Frames [from, n): the last sample played decays to 0 over fade_frames (after an underrun), then silence.
    void conceal(int16_t* out, size_t from, size_t n) {
        size_t replayed = 0, synthesized = 0;
        for (size_t i = from; i < n; ++i) {
            if (decay_left_) {
                const float g = float(decay_left_) / float(decay_total_ + 1);
                if (decay_total_ == c_.fade_frames && !(c_.hold_frames && c_.replay_frames && tail_n_)) {
                    out[i * 2] = clamp16(last_[0] * g);
                    out[i * 2 + 1] = clamp16(last_[1] * g);
                    ++synthesized;
                } else {
                    // Ping-pong through the tail, newest sample first: continuous with what was just played.
                    const size_t L = tail_n_, t = decay_total_ - decay_left_ + 1, p = t % (2 * L);
                    const size_t idx = p < L ? L - 1 - p : p - L;
                    out[i * 2] = clamp16(tail_[idx * 2] * g);
                    out[i * 2 + 1] = clamp16(tail_[idx * 2 + 1] * g);
                    ++replayed;
                }
                --decay_left_;
            } else {
                out[i * 2] = out[i * 2 + 1] = 0;
            }
        }
        if (started_ && n > from) {
            concealed_.fetch_add(n - from, std::memory_order_relaxed);
            replayed_.fetch_add(replayed, std::memory_order_relaxed);
            synthesized_.fetch_add(synthesized, std::memory_order_relaxed);
            silence_.fetch_add(n - from - replayed - synthesized, std::memory_order_relaxed);
            played_.fetch_add(n - from, std::memory_order_relaxed);
        }
    }

    AudioRing& r_;
    PacerConfig c_;
    std::vector<int16_t> in_, xf_;
    static constexpr size_t kHist = InterpKernel::kMaxBefore;
    const InterpKernel* kern_ = nullptr;
    std::vector<float> fl_, fr_;
    float hist_l_[kHist] = {}, hist_r_[kHist] = {};
    bool playing_ = false, started_ = false;
    double frac_ = 0.0, ema_ = 0.0, i_ppm_ = 0.0;
    double out_ppm_ = 0.0, i_settled_ = 0.0, settle_left_ = 0.0;  // drift_v2
    unsigned fade_in_ = 0, decay_left_ = 0, decay_total_ = 0;
    std::vector<int16_t> tail_;  // newest replay_frames played (oldest first, right-aligned)
    size_t tail_n_ = 0;
    int16_t last_[2] = {0, 0};
    std::atomic<uint64_t> reads_{0}, played_{0}, underruns_{0}, concealed_{0}, dropped_{0}, starts_{0}, fill_sum_{0},
        fill_reads_{0}, fill_min_{0}, fill_max_{0}, fill_{0}, replayed_{0}, synthesized_{0}, silence_{0};
    std::atomic<int64_t> ratio_ppm_{0};
    std::atomic<bool> playing_flag_{false};
};

}  // namespace ngb::platform
