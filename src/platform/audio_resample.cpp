// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_resample.hpp"

namespace ngb::platform {

void LinearResampler::set_rates(uint32_t src_hz, uint32_t dst_hz) {
    if (src_hz == 0 || dst_hz == 0) return;
    step_ = (static_cast<uint64_t>(src_hz) << 32) / dst_hz;
    if (step_ == 0) step_ = 1;
}

void LinearResampler::reset() {
    pos_ = 1ull << 32;
    hist_[0] = hist_[1] = 0;
}

size_t LinearResampler::estimate_output(size_t in_frames) const {
    return static_cast<size_t>(static_cast<double>(in_frames) * 4294967296.0 / static_cast<double>(step_)) + 1;
}

size_t LinearResampler::process(const float* in, size_t in_frames, float* out, size_t out_cap, size_t* consumed) {
    // Conceptual extended sequence ext[0] = history frame, ext[i + 1] = in[i].
    auto ext = [&](size_t i, int c) -> float { return i == 0 ? hist_[c] : in[(i - 1) * ch_ + c]; };
    size_t produced = 0;
    while (produced < out_cap) {
        const size_t i = static_cast<size_t>(pos_ >> 32);
        const uint32_t frac_bits = static_cast<uint32_t>(pos_ & 0xFFFFFFFFull);
        // On an exact input position only ext[i] is needed; otherwise ext[i + 1] = in[i] must exist too.
        if (frac_bits == 0 ? i > in_frames : i + 1 > in_frames) break;
        const float frac = static_cast<float>(frac_bits) / 4294967296.0f;
        for (int c = 0; c < ch_; ++c) {
            const float a = ext(i, c);
            out[produced * ch_ + c] = frac_bits == 0 ? a : a + (ext(i + 1, c) - a) * frac;
        }
        ++produced;
        pos_ += step_;
    }
    size_t c = static_cast<size_t>(pos_ >> 32);
    if (c > in_frames) c = in_frames;
    if (c > 0) {
        for (int k = 0; k < ch_; ++k) hist_[k] = in[(c - 1) * ch_ + k];
        pos_ -= static_cast<uint64_t>(c) << 32;
    }
    if (consumed) *consumed = c;
    return produced;
}

}  // namespace ngb::platform
