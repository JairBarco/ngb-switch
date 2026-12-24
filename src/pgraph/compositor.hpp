// SPDX-License-Identifier: GPL-3.0-or-later
// The compositor seam (RC13 Lex step, ADR 0048 boundary "present"): what the presenter thread needs from a GPU backend to
// put one frame on screen without a CPU copy. It records, into the target a present::Backend hands out, the renderer's
// kept frame (scaled or upscaled into a picture rectangle) and the overlay draw list on top. Everything the caller needs
// (filter choice, FSR state, errors) is here; the device objects behind it are the backend's own.
//
// Implementations: VkCompositor (vk_compositor.hpp; NXVK on the console, MoltenVK or lavapipe on a host). A deko3d
// compositor plugs in here without touching the callers. No graphics API type in this header: the kept frame is a
// GpuFrameHandle (integers), the target a present::GpuTarget.
#pragma once
#include "../overlay/drawlist.hpp"
#include "../present/presenter.hpp"
#include "gpu_backend.hpp"

#include <cstdint>
#include <string>

namespace ngb::pgraph {

class Compositor {
public:
    // Fsr: FSR1 EASU + RCAS when the frame is an upscale (no axis larger than the picture, one smaller), else the Linear
    // blit. Linear and Nearest never touch an FSR object (frames bit-identical to a build without FSR).
    enum class Filter : std::uint8_t { Nearest, Linear, Fsr };
    // Where the game picture lands on the target (half-open pixel rectangle). A smaller rectangle is a 4:3 pillarbox for a
    // game booted without widescreen; the rest of the target is cleared first.
    struct Picture {
        int x0, y0, x1, y1;
    };

    virtual ~Compositor() = default;
    virtual void close() = 0;
    virtual bool is_open() const = 0;

    // Records the frame into t. `src` may be null (then `clear` fills the target). `dl` may be empty (no overlay pass).
    // `picture` null = the whole target. *out says the state the target is left in.
    virtual bool record(const present::GpuTarget& t, const GpuFrameHandle* src, const overlay::DrawList& dl,
                        overlay::Color clear, Filter filter, present::GpuTargetState* out, const Picture* picture) = 0;
    bool record(const present::GpuTarget& t, const GpuFrameHandle* src, const overlay::DrawList& dl, overlay::Color clear,
                Filter filter, present::GpuTargetState* out) {
        return record(t, src, dl, clear, filter, out, nullptr);
    }

    virtual const std::string& error() const = 0;
    // FSR1 (Filter::Fsr): RCAS sharpness in stops, frames upscaled so far, and why it is off for good when its objects
    // could not be created (then Filter::Fsr records the Linear blit).
    virtual void set_fsr_sharpness(float stops) = 0;
    virtual float fsr_sharpness() const = 0;
    virtual std::uint64_t fsr_frames() const = 0;
    virtual const std::string& fsr_error() const = 0;
    // Stable 30: create the FSR objects on the next recorded frame even while the filter is Linear, so a later switch to
    // Filter::Fsr compiles nothing during play.
    virtual void set_fsr_prewarm(bool on) = 0;
    virtual bool fsr_ready() const = 0;
};

}  // namespace ngb::pgraph
