// SPDX-License-Identifier: GPL-3.0-or-later
// Presenter: owns the output surface, composes one frame (clear, then the caller's draw list or pixels) and hands it to a
// display backend. The backend seam keeps this file portable: the host uses NullBackend (tests, goldens), the Switch uses
// the libnx framebuffer backend in src/switch/present or, in builds with NXVK (make NGB_VULKAN=1), the Vulkan backend in
// src/switch/present_vk (ADR 0024). Design: docs/architecture/PRESENTER.md.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "../overlay/raster.hpp"

namespace ngb::present {

using overlay::Color;
using overlay::DrawList;
using overlay::Image;

// Console operation mode as the presenter sees it. Output size follows it (ADR 0002 §4 "Output resolution").
enum class OutputMode : std::uint8_t { Handheld, Docked };

struct Extent {
    int w = 0, h = 0;
    bool operator==(const Extent& o) const { return w == o.w && h == o.h; }
    bool operator!=(const Extent& o) const { return !(*this == o); }
};

Extent extent_for(OutputMode m);   // handheld 1280x720, docked 1920x1080
const char* mode_name(OutputMode m);

// Nearest-neighbour scale of src into dst (dst keeps its size; integer maths only, deterministic).
void scale_nearest(const Image& src, Image& dst);

// Display backend: a window plus a swapchain of at least two buffers. All calls come from one thread (the presenter
// thread). submit() receives a complete RGBA8 frame of the current extent and queues it for display; it may block
// until a buffer is free (that is the vsync pacing on the framebuffer backend).
class Backend {
public:
    virtual ~Backend() = default;
    virtual const char* name() const = 0;
    virtual bool open(Extent e) = 0;            // create display + swapchain at e
    virtual bool resize(Extent e) = 0;          // recreate the swapchain at e (mode change)
    virtual bool submit(const Image& frame) = 0;
    // Presents a frame that is only `c` (alpha opaque), cleared by the backend itself (vkCmdClearColorImage on Vulkan)
    // without a CPU-composed image. Backends without a GPU clear return false without side effects, and
    // Presenter::clear() composes and submit()s a cleared frame instead.
    virtual bool clear_present(Color c) {
        (void)c;
        return false;
    }
    virtual void close() = 0;                   // idempotent; releases the swapchain and display
};

struct PresentStats {
    std::uint64_t frames = 0;           // frames the backend accepted
    std::uint64_t recreations = 0;      // swapchain recreations after a mode change
    std::uint64_t submit_failures = 0;
    std::uint64_t gpu_clears = 0;       // frames of `frames` that the backend cleared itself (clear_present)
};

enum class PresenterState : std::uint8_t { Closed, Open, Failed };

class Presenter {
public:
    explicit Presenter(Backend& b) : b_(b) {}
    ~Presenter() { close(); }
    Presenter(const Presenter&) = delete;
    Presenter& operator=(const Presenter&) = delete;

    // Opens the backend at the mode's extent. False (state Failed) when the backend refuses.
    bool open(OutputMode m);
    // Mode change. Recreates the swapchain when the extent changes. Called inside a frame it is deferred to end_frame().
    // Returns false only when a recreation was attempted and failed (state Failed).
    bool set_mode(OutputMode m);
    // Frame composition: begin_frame() returns the frame image, sized to the extent and cleared to `clear` (alpha forced
    // to 255: the display layer is opaque). The caller draws into it; end_frame() submits it.
    Image& begin_frame(Color clear);
    bool end_frame();
    // Convenience: begin_frame(clear), replay the draw list with the software rasteriser, end_frame().
    bool present(const DrawList& dl, Color clear);
    // Composites over a game frame: `base` (nullptr = none) is copied into the cleared frame (same size: verbatim;
    // other sizes: nearest-neighbour scaled to the output, as the Switch scales the internal target to the display),
    // then the draw list is replayed on top. The base is not modified. Same submit path on every backend.
    bool present_over(const Image* base, const DrawList& dl, Color clear);
    // A frame that is only the clear colour: the backend's GPU clear when it has one, else a composed cleared frame.
    // Outside a frame only (returns false inside begin_frame/end_frame).
    bool clear(Color c);
    void close();

    PresenterState state() const { return state_; }
    bool is_open() const { return state_ == PresenterState::Open; }
    OutputMode mode() const { return mode_; }
    Extent extent() const { return extent_; }
    const Image& last_frame() const { return frame_; }
    const PresentStats& stats() const { return stats_; }
    const char* backend_name() const { return b_.name(); }

private:
    bool apply_mode(OutputMode m);
    Backend& b_;
    PresenterState state_ = PresenterState::Closed;
    OutputMode mode_ = OutputMode::Handheld;
    Extent extent_;
    Image frame_;
    bool in_frame_ = false;
    bool mode_pending_ = false;
    OutputMode pending_ = OutputMode::Handheld;
    PresentStats stats_;
};

// Host backend: keeps the last frame in memory and logs every call, so tests can check the swapchain lifecycle and
// compare frames with goldens. Failure injection for the error paths.
class NullBackend : public Backend {
public:
    const char* name() const override { return "null"; }
    bool open(Extent e) override;
    bool resize(Extent e) override;
    bool submit(const Image& frame) override;
    bool clear_present(Color c) override;     // only when gpu_clear is set
    void close() override;

    bool gpu_clear = false;             // pretend to be a GPU backend: clear_present() accepts and logs "clear ..."
    bool fail_open = false, fail_resize = false;
    long fail_submit_at = -1;           // 0-based submit index that fails, -1 never
    bool opened = false;
    Extent extent;
    long submits = 0;
    Image last;
    std::vector<std::string> events;    // "open 1280x720", "submit 1280x720 crc=89abcdef", "clear ...", "resize ...", "close"
};

}  // namespace ngb::present
