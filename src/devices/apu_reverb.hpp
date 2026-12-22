// SPDX-License-Identifier: GPL-3.0-or-later
// Room reverb for the APU mixer's I3DL2 send (mixbin 10, ADR 0047). The console's global processor runs the title's I3DL2
// reverb on that bin; it is not emulated (ADR 0027), so the send was dropped and every 3D voice played dry. This is a
// small stand-in with the I3DL2 parameter set (the public Interactive 3D Audio Level 2 listener: room, room HF, decay
// time and HF ratio, reflections level and delay, reverb level and delay, diffusion, density, HF reference):
//   - room: a gain (room, mB) and a one-pole low-pass whose attenuation at hf_ref is room_hf (mB), on the input;
//   - reflections: 4 taps around reflections_delay, reflections (mB) in all;
//   - late reverb: a 4-line feedback delay network (Householder mix), each line's loop gain set for decay_s at low
//     frequencies and decay_s * decay_hf_ratio at hf_ref (a one-pole low-pass in the loop), entered after
//     reflections_delay + reverb_delay; the output is scaled so its steady-state power under white noise (the energy of
//     its impulse response) is reverb (mB) relative to the room-filtered input; diffusion and density shorten the line lengths (as I3DL2 describes them);
//   - stereo: the four lines are summed with alternating signs into left and right (decorrelated).
// Mono in (the send), stereo out, added to the mix. Cost: about 40 multiply-adds per output frame.
// Header-only: no new source file in the build lists.
//
// Per-scene parameters: a title sets its environment through the sound library's I3DL2 listener call. When the local
// annotation set hooks that call (hooks.json, hook `ngb_apu_i3dl2_listener_hook`, rt_boot.cpp; the address is title data
// and stays there), the hook decodes the call's parameter block (i3dl2_from_listener: the public listener layout, twelve
// 32-bit words) and posts it to I3dl2ListenerBox; the audio engine (ApuAudio) follows it. Without such a hook nothing is
// posted and the reverb keeps the default environment.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace ngb::dev {

struct I3dl2Params {
    int room_mb = -1000, room_hf_mb = -100;
    float decay_s = 1.49f, decay_hf_ratio = 0.83f;
    int reflections_mb = -2602;
    float reflections_delay_s = 0.007f;
    int reverb_mb = 200;
    float reverb_delay_s = 0.011f;
    float diffusion = 100.0f, density = 100.0f, hf_ref = 5000.0f;
    // The I3DL2 "default" environment (the values above). On the host harness the title's live listener held exactly
    // these from boot through the first mission (a scan of guest RAM for the listener structure; ADR 0047).
    static I3dl2Params defaults() { return I3dl2Params{}; }
    bool operator==(const I3dl2Params& o) const {
        return room_mb == o.room_mb && room_hf_mb == o.room_hf_mb && decay_s == o.decay_s &&
               decay_hf_ratio == o.decay_hf_ratio && reflections_mb == o.reflections_mb &&
               reflections_delay_s == o.reflections_delay_s && reverb_mb == o.reverb_mb &&
               reverb_delay_s == o.reverb_delay_s && diffusion == o.diffusion && density == o.density && hf_ref == o.hf_ref;
    }
    bool operator!=(const I3dl2Params& o) const { return !(*this == o); }
};

// The I3DL2 listener block as a title passes it to the sound library (the public layout, little-endian 32-bit words in
// this order): room, room HF (mB, integers), room rolloff factor, decay time (s), decay HF ratio (floats), reflections
// (mB, integer), reflections delay (s, float), reverb (mB, integer), reverb delay (s, float), diffusion, density (%),
// HF reference (Hz) (floats). Returns false, and leaves *out alone, when a float is not finite (not a listener block);
// every value is otherwise clamped to the range I3DL2 gives it. The rolloff factor is not used (the title's own send
// levels already carry the distance).
inline constexpr unsigned kI3dl2ListenerWords = 12;
inline bool i3dl2_from_listener(const uint32_t w[kI3dl2ListenerWords], I3dl2Params* out) {
    const auto f = [&](unsigned i) {
        float v;
        std::memcpy(&v, &w[i], 4);
        return v;
    };
    const auto mb = [&](unsigned i, int lo, int hi) { return std::clamp(static_cast<int32_t>(w[i]), lo, hi); };
    static const unsigned kFloats[] = {2, 3, 4, 6, 8, 9, 10, 11};
    for (unsigned i : kFloats)
        if (!std::isfinite(f(i))) return false;
    I3dl2Params p;
    p.room_mb = mb(0, -10000, 0);
    p.room_hf_mb = mb(1, -10000, 0);
    p.decay_s = std::clamp(f(3), 0.1f, 20.0f);
    p.decay_hf_ratio = std::clamp(f(4), 0.1f, 2.0f);
    p.reflections_mb = mb(5, -10000, 1000);
    p.reflections_delay_s = std::clamp(f(6), 0.0f, 0.3f);
    p.reverb_mb = mb(7, -10000, 2000);
    p.reverb_delay_s = std::clamp(f(8), 0.0f, 0.1f);
    p.diffusion = std::clamp(f(9), 0.0f, 100.0f);
    p.density = std::clamp(f(10), 0.0f, 100.0f);
    p.hf_ref = std::clamp(f(11), 20.0f, 20000.0f);
    *out = p;
    return true;
}

// The title's latest listener parameters, from whichever thread makes the library call (the hook) to whoever follows
// them (ApuAudio binds itself). The latest post is kept, so a sink bound later still gets it. The sink runs on the
// posting thread with the box locked: it must not post, bind or unbind.
class I3dl2ListenerBox {
public:
    using Sink = void (*)(void* user, const I3dl2Params& p);
    static I3dl2ListenerBox& get() {
        static I3dl2ListenerBox box;
        return box;
    }
    void post(const I3dl2Params& p) {
        std::lock_guard<std::mutex> l(m_);
        latest_ = p;
        have_ = true;
        ++posts_;
        if (sink_) sink_(user_, p);
    }
    void bind(Sink sink, void* user) {
        std::lock_guard<std::mutex> l(m_);
        sink_ = sink;
        user_ = user;
        if (sink_ && have_) sink_(user_, latest_);
    }
    void unbind(const void* user) {
        std::lock_guard<std::mutex> l(m_);
        if (user_ != user) return;
        sink_ = nullptr;
        user_ = nullptr;
    }
    uint64_t posts() {
        std::lock_guard<std::mutex> l(m_);
        return posts_;
    }
    // Forgets the latest post and the sink (tests).
    void reset() {
        std::lock_guard<std::mutex> l(m_);
        sink_ = nullptr;
        user_ = nullptr;
        have_ = false;
        posts_ = 0;
    }

private:
    std::mutex m_;
    Sink sink_ = nullptr;
    void* user_ = nullptr;
    I3dl2Params latest_;
    bool have_ = false;
    uint64_t posts_ = 0;
};

class I3dl2Reverb {
public:
    static constexpr float kRate = 48000.0f;
    static constexpr unsigned kLines = 4;

    I3dl2Reverb() { set(I3dl2Params::defaults()); }
    explicit I3dl2Reverb(const I3dl2Params& p) { set(p); }

    void set(const I3dl2Params& p) {
        p_ = p;
        const auto db = [](int mb) { return std::pow(10.0f, static_cast<float>(mb) / 2000.0f); };
        room_ = db(p.room_mb);
        lp_in_ = lowpass_coef(db(p.room_hf_mb), p.hf_ref);
        // Reflections: 4 taps spread from 0.5x to 1.5x the delay (at least 1 sample), equal shares of the level.
        refl_gain_ = db(p.reflections_mb) * 0.5f;  // 4 taps of 0.5: the same power as one tap at the level
        const float rd = std::max(p.reflections_delay_s, 0.0005f) * kRate;
        static const float kTap[4] = {0.5f, 0.83f, 1.17f, 1.5f};
        for (unsigned i = 0; i < 4; ++i) refl_tap_[i] = std::max(1u, static_cast<unsigned>(rd * kTap[i]));
        // Late reverb enters after both delays.
        late_delay_ = std::max(1u, static_cast<unsigned>((p.reflections_delay_s + p.reverb_delay_s) * kRate));
        pre_len_ = std::max(refl_tap_[3], late_delay_) + 1;
        pre_.assign(pre_len_, 0.0f);
        // Line lengths (mutually prime-ish, 29.7 .. 43.7 ms), shortened by up to 40 % at low density.
        static const float kLenMs[kLines] = {29.7f, 37.1f, 41.1f, 43.7f};
        const float scale = 0.6f + 0.4f * std::clamp(p.density, 0.0f, 100.0f) / 100.0f;
        const float decay = std::max(p.decay_s, 0.1f), ratio = std::clamp(p.decay_hf_ratio, 0.1f, 2.0f);
        for (unsigned i = 0; i < kLines; ++i) {
            len_[i] = std::max(16u, static_cast<unsigned>(kLenMs[i] * scale * kRate / 1000.0f));
            line_[i].assign(len_[i], 0.0f);
            pos_[i] = 0;
            // Loop gain per pass: -60 dB over decay_s (low frequencies) and over decay_s * ratio at hf_ref.
            const float t = static_cast<float>(len_[i]) / kRate;
            g_[i] = std::pow(10.0f, -3.0f * t / decay);
            const float g_hf = std::pow(10.0f, -3.0f * t / (decay * std::min(ratio, 1.0f)));
            lp_[i] = lowpass_coef(g_hf / g_[i], p.hf_ref);
            z_[i] = 0;
        }
        // Diffusion: the share of the input fed to every line rather than to one.
        diffuse_ = std::clamp(p.diffusion, 0.0f, 100.0f) / 100.0f;
        // Level: the late output's steady-state power under white noise is the energy of its impulse response. Measure
        // it (unit room gain, no reflections; at most 3 s, then the rest of the exponential tail added in closed form)
        // and scale it to the reverb level. Runs when the parameters change, not per sample.
        const float keep_room = room_, keep_lp = lp_in_, keep_refl = refl_gain_;
        room_ = 1.0f; lp_in_ = 1.0f; refl_gain_ = 0.0f; out_ = 1.0f;
        reset_state();
        const unsigned n = static_cast<unsigned>(std::min(decay, 3.0f) * kRate);
        double e = 0, e_last = 0;
        float frame[2];
        for (unsigned k = 0; k < n; ++k) {
            const float x = k == 0 ? 1.0f : 0.0f;
            frame[0] = frame[1] = 0;
            process(&x, frame, 1);
            e += double(frame[0]) * frame[0];
            if (k >= n - n / 10) e_last += double(frame[0]) * frame[0];
        }
        // The last tenth decays by 10^(-6 * 0.1 * n / (rate * decay)) in energy per tenth: a geometric tail.
        const double q = std::pow(10.0, -6.0 * 0.1 * n / (kRate * decay));
        if (q < 1.0) e += e_last * q / (1.0 - q);
        room_ = keep_room; lp_in_ = keep_lp; refl_gain_ = keep_refl;
        out_ = db(p.reverb_mb) / static_cast<float>(std::sqrt(std::max(e, 1e-12)));
        reset_state();
    }
    const I3dl2Params& params() const { return p_; }

    void reset_state() {
        std::fill(pre_.begin(), pre_.end(), 0.0f);
        for (unsigned i = 0; i < kLines; ++i) {
            std::fill(line_[i].begin(), line_[i].end(), 0.0f);
            pos_[i] = 0;
            z_[i] = 0;
        }
        pre_pos_ = 0;
        in_z_ = 0;
    }

    // send: n mono samples (full scale 1.0); acc: n interleaved stereo frames the wet signal is added to.
    void process(const float* send, float* acc, unsigned n) {
        for (unsigned k = 0; k < n; ++k) {
            // Room gain and HF on the input.
            in_z_ += lp_in_ * (send[k] * room_ - in_z_);
            pre_[pre_pos_] = in_z_;
            const auto tap = [&](unsigned d) { return pre_[(pre_pos_ + pre_len_ - d) % pre_len_]; };
            float refl = 0;
            for (unsigned i = 0; i < 4; ++i) refl += (i & 1 ? -1.0f : 1.0f) * tap(refl_tap_[i]);
            refl *= refl_gain_;
            const float x = tap(late_delay_);
            pre_pos_ = (pre_pos_ + 1) % pre_len_;
            // FDN: read the line outputs, low-pass them, mix (Householder: y - 2/N * sum), feed back with the input.
            float y[kLines], sum = 0;
            for (unsigned i = 0; i < kLines; ++i) {
                const float v = line_[i][pos_[i]];
                z_[i] += lp_[i] * (v - z_[i]);
                y[i] = z_[i] * g_[i];
                sum += y[i];
            }
            const float h = sum * (2.0f / kLines);
            for (unsigned i = 0; i < kLines; ++i) {
                const float in = diffuse_ * x + (i == 0 ? (1.0f - diffuse_) * x : 0.0f);
                line_[i][pos_[i]] = (y[i] - h) + in;
                pos_[i] = pos_[i] + 1 == len_[i] ? 0 : pos_[i] + 1;
            }
            const float l = (y[0] + y[2]) * out_, r = (y[1] + y[3]) * out_;
            acc[2 * k] += refl + l;
            acc[2 * k + 1] += -refl * 0.9f + r;
        }
    }

private:
    // One-pole low-pass coefficient whose gain at f is `gain` (0 < gain <= 1); 1 (no filtering) for gain >= 1.
    static float lowpass_coef(float gain, float f) {
        if (gain >= 0.9999f) return 1.0f;
        gain = std::max(gain, 1e-4f);
        // |H(w)|^2 = a^2 / (1 - 2(1-a)cos w + (1-a)^2); solve for a at w = 2 pi f / fs.
        const float c = std::cos(2.0f * 3.14159265f * std::min(f, kRate * 0.45f) / kRate), g2 = gain * gain;
        // a^2 (1 - g2) + a * 2 g2 (1 - c) - 2 g2 (1 - c) = 0
        const float A = 1.0f - g2, B = 2.0f * g2 * (1.0f - c), C = -B;
        const float a = (-B + std::sqrt(B * B - 4.0f * A * C)) / (2.0f * A);
        return std::clamp(a, 1e-4f, 1.0f);
    }

    I3dl2Params p_;
    float room_ = 1, lp_in_ = 1, in_z_ = 0, refl_gain_ = 0, out_ = 0, diffuse_ = 1;
    unsigned refl_tap_[4] = {1, 1, 1, 1}, late_delay_ = 1, pre_len_ = 2, pre_pos_ = 0;
    std::vector<float> pre_;
    std::vector<float> line_[kLines];
    unsigned len_[kLines] = {}, pos_[kLines] = {};
    float g_[kLines] = {}, lp_[kLines] = {}, z_[kLines] = {};
};

}  // namespace ngb::dev
