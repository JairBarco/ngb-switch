// SPDX-License-Identifier: GPL-3.0-or-later
// Interpolation kernels for the audio resamplers (the APU voice mixer and the output pacer), A/B NGB_APU_SRC (apu_ab.hpp,
// default off = linear, the shipped path):
//   - linear: 2 taps (the default; the callers keep their own linear code so its bits do not change).
//   - cubic:  4-tap Catmull-Rom (cubic Hermite through i-1 .. i+2).
//   - sinc:   24-tap Kaiser-windowed sinc (beta 6, about 60 dB stopband), cutoff at the source's Nyquist frequency.
// A kernel is a polyphase table: kPhases + 1 rows of `taps` weights, row p for the fraction p / kPhases; weights for a
// fraction in between are blended linearly from the two neighbouring rows. Tap k weighs the source sample at offset
// k - (taps / 2 - 1) from the integer position, so a kernel reads `taps / 2 - 1` samples before the position and
// `taps / 2` after it. Every row sums to 1 (unity gain at DC); row 0 is the identity for both cubic and sinc (the zero
// crossings of the sinc sit on the integers), so a voice that plays at its own rate (step 1.0) is passed through.
// Header-only: no new source file in the build lists.
#pragma once
#include <cmath>
#include <cstdint>
#include <vector>

namespace ngb::platform {

enum class Interp : uint8_t { Linear = 0, Cubic = 1, Sinc = 2 };

class InterpKernel {
public:
    static constexpr unsigned kPhases = 256;
    static constexpr unsigned kMaxTaps = 24;
    static constexpr unsigned kMaxBefore = kMaxTaps / 2 - 1;  // history samples any kernel reads
    static constexpr unsigned kMaxAfter = kMaxTaps / 2;       // look-ahead samples any kernel reads

    // nullptr for Linear (callers keep their own two-tap code).
    static const InterpKernel* get(Interp m) {
        static const InterpKernel cubic(Interp::Cubic), sinc(Interp::Sinc);
        return m == Interp::Cubic ? &cubic : m == Interp::Sinc ? &sinc : nullptr;
    }

    unsigned taps() const { return taps_; }
    unsigned before() const { return taps_ / 2 - 1; }
    unsigned after() const { return taps_ / 2; }

    // Weights for fraction t in [0, 1) into w[taps()].
    void weights(float t, float* w) const {
        const float x = t * static_cast<float>(kPhases);
        unsigned p = static_cast<unsigned>(x);
        if (p >= kPhases) p = kPhases - 1;
        const float u = x - static_cast<float>(p);
        const float* a = &table_[p * taps_];
        const float* b = a + taps_;
        for (unsigned k = 0; k < taps_; ++k) w[k] = a[k] + (b[k] - a[k]) * u;
    }

    // One channel: s points at the sample at the integer position (s[-before()] .. s[after()] are read).
    float apply(const float* s, const float* w) const {
        float acc = 0.0f;
        const float* p = s - before();
        for (unsigned k = 0; k < taps_; ++k) acc += p[k] * w[k];
        return acc;
    }

private:
    explicit InterpKernel(Interp m) : taps_(m == Interp::Cubic ? 4 : kMaxTaps), table_((kPhases + 1) * taps_) {
        for (unsigned p = 0; p <= kPhases; ++p) {
            const double t = static_cast<double>(p) / kPhases;
            float* row = &table_[p * taps_];
            if (m == Interp::Cubic) {
                const double t2 = t * t, t3 = t2 * t;
                row[0] = static_cast<float>((-t3 + 2 * t2 - t) / 2);
                row[1] = static_cast<float>((3 * t3 - 5 * t2 + 2) / 2);
                row[2] = static_cast<float>((-3 * t3 + 4 * t2 + t) / 2);
                row[3] = static_cast<float>((t3 - t2) / 2);
                continue;
            }
            const double half = taps_ / 2.0, beta = 6.0, kPi = 3.14159265358979323846;
            double w[kMaxTaps], sum = 0;
            for (unsigned k = 0; k < taps_; ++k) {
                const double x = static_cast<double>(k) - (taps_ / 2.0 - 1.0) - t;  // distance from the position
                const double r = x / half;
                const double win = std::fabs(r) >= 1.0 ? 0.0 : bessel_i0(beta * std::sqrt(1.0 - r * r)) / bessel_i0(beta);
                const double s = std::fabs(x) < 1e-12 ? 1.0 : std::sin(kPi * x) / (kPi * x);
                w[k] = s * win;
                sum += w[k];
            }
            for (unsigned k = 0; k < taps_; ++k) row[k] = static_cast<float>(w[k] / sum);
        }
    }
    static double bessel_i0(double x) {
        double s = 1, term = 1;
        for (int k = 1; k < 40; ++k) {
            term *= (x / (2.0 * k)) * (x / (2.0 * k));
            s += term;
        }
        return s;
    }

    unsigned taps_;
    std::vector<float> table_;
};

}  // namespace ngb::platform
