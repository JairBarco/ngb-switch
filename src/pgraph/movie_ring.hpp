// SPDX-License-Identifier: GPL-3.0-or-later
// Movie frames (rc11, NvRenderer::texture_movie()): the slot policy every GPU backend uses for a stream's ring of
// images (VkNvRenderer, sw::DkNvRenderer). Kelvin names each rewritten A8R8G8B8 buffer a stream (NvTexture::movie) and
// hands every frame with a hash of its own; a backend keeps a few images per stream and must never rewrite one the GPU
// may still read. No graphics API type here: a backend describes its slots, this picks one.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "../gfx/nv_renderer.hpp"

namespace ngb::pgraph::movie {

constexpr std::size_t kSlots = 4;          // images per stream at most
constexpr std::uint64_t kIdleFrames = 30;  // a stream unused this many presented frames is retired

// Slots in use per stream: one more than the command contexts in flight (a slot the GPU reads, one to write), at
// least 2, at most kSlots.
inline std::size_t ring_size(int contexts) {
    return std::min<std::size_t>(kSlots, static_cast<std::size_t>(std::max(2, contexts + 1)));
}
// A frame the movie path takes: one level of w x h BGRA bytes.
inline bool accepts(const gfx::NvTexture& t) {
    return t.levels() == 1 && t.w > 0 && t.h > 0 && t.rgba.size() == static_cast<std::size_t>(t.w) * t.h * 4;
}
inline bool idle(std::uint64_t last_use, std::uint64_t frames) { return last_use + kIdleFrames < frames; }

struct Slot {
    bool live = false;          // has an image
    std::uint64_t hash = 0;     // the frame it holds (0: none)
    std::uint64_t serial = 0;   // the submit that last read or wrote it
    int w = 0, h = 0;
};
struct Pick {
    int index = -1;
    bool hit = false;      // the slot already holds this frame: sample it
    bool retire = false;   // the slot's image must go (still in use by the GPU, or the wrong size) before a new one
};

// For frame `hash` (w x h) given the first `ring` slots and the last completed submit: a hit; else an idle slot of the
// right size (the oldest), an empty one, or the oldest (retired).
inline Pick pick(const Slot* s, std::size_t ring, std::uint64_t hash, int w, int h, std::uint64_t completed) {
    Pick p;
    for (std::size_t k = 0; k < ring; ++k)
        if (s[k].live && s[k].hash == hash) return Pick{static_cast<int>(k), true, false};
    auto older = [&](int a, std::size_t b) { return a < 0 || s[b].serial < s[a].serial; };
    for (std::size_t k = 0; k < ring; ++k)
        if (s[k].live && s[k].serial <= completed && s[k].w == w && s[k].h == h && older(p.index, k)) p.index = static_cast<int>(k);
    for (std::size_t k = 0; p.index < 0 && k < ring; ++k)
        if (!s[k].live) p.index = static_cast<int>(k);
    if (p.index < 0)
        for (std::size_t k = 0; k < ring; ++k)
            if (older(p.index, k)) p.index = static_cast<int>(k);
    const Slot& c = s[p.index];
    p.retire = c.live && (c.serial > completed || c.w != w || c.h != h);
    return p;
}

// Movie upscaling (NvQuality::movie_fsr, settings v14): a frame of at least min_w x min_h is upscaled with FSR1
// (EASU, then RCAS) to the size of the render target it is drawn into, when that is larger in both directions and not
// equal. One upscale per movie frame; draws of the same frame sample it again.
inline bool fsr_wanted(bool on, int frame_w, int frame_h, int min_w, int min_h, int out_w, int out_h) {
    return on && frame_w >= min_w && frame_h >= min_h && out_w >= frame_w && out_h >= frame_h && !(out_w == frame_w && out_h == frame_h);
}
// The fsr_*.frag parameter block (std140 / push constants): source size, output size, output origin, RCAS sharpness.
struct FsrParams {
    float size[4];
    std::int32_t origin[2];
    float sharp, pad;
};
constexpr float kMovieFsrSharpness = 0.25f;
constexpr int kFsrMinW = 320, kFsrMinH = 240;   // smaller rewritten buffers are not movies (tests lower it)
inline FsrParams fsr_params(int frame_w, int frame_h, int out_w, int out_h) {
    return FsrParams{{static_cast<float>(frame_w), static_cast<float>(frame_h), static_cast<float>(out_w), static_cast<float>(out_h)},
                     {0, 0}, kMovieFsrSharpness, 0.0f};
}

}  // namespace ngb::pgraph::movie
