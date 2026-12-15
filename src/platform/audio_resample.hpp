// SPDX-License-Identifier: GPL-3.0-or-later
// Streaming linear-interpolation sample-rate converter (to the 48 kHz output). Fixed-point 32.32 phase, so the result
// does not depend on how the input is chunked. Linear is the "start simple" choice from PLATFORM_LAYER.md section 2;
// a better kernel can replace it behind the same interface if listening tests ask for it.
#pragma once
#include <cstddef>
#include <cstdint>

namespace ngb::platform {

class LinearResampler {
public:
    explicit LinearResampler(int channels = 2) : ch_(channels < 1 ? 1 : (channels > 2 ? 2 : channels)) {}
    void set_rates(uint32_t src_hz, uint32_t dst_hz);  // ratio may change while streaming
    void reset();
    // Consumes input frames and produces up to out_cap output frames (interleaved float). `consumed` receives the
    // number of input frames used up (may be < in_frames only if the output filled first). Returns output frames.
    size_t process(const float* in, size_t in_frames, float* out, size_t out_cap, size_t* consumed);
    // Output frames produced for n input frames, +/-1 (for sizing buffers).
    size_t estimate_output(size_t in_frames) const;
private:
    int ch_;
    uint64_t step_ = 1ull << 32;
    uint64_t pos_ = 1ull << 32;  // position of the next output in input frames from the history frame (index 0)
    float hist_[2] = {0, 0};
};

}  // namespace ngb::platform
