// SPDX-License-Identifier: GPL-3.0-or-later
// Presenter: owns the output surface, composes one frame (clear, then the caller's draw list or pixels) and hands it to a
// display backend. The backend seam keeps this file portable: the host uses NullBackend (tests, goldens), the Switch uses
// the libnx framebuffer backend in src/switch/present or, in builds with NXVK (make NGB_VULKAN=1), the Vulkan backend in
// src/switch/present_vk (ADR 0024). Design: docs/architecture/PRESENTER.md.
#pragma once
#include <cstdint>
#include <functional>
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

// GPU-recorded frame (zero-copy present, ADR 0025 amendment 5). Vulkan handles travel as integers so this header stays
// free of Vulkan: `cmd` is a VkCommandBuffer in the recording state, `image` the target VkImage (a swapchain image on
// the Switch) in TRANSFER_DST_OPTIMAL, `format` its VkFormat. `slot` names the backend's frame-in-flight whose previous
// submit is complete (per-slot buffers of the recorder are free to reuse); `generation` changes whenever the backend's
// images are recreated (cached views and framebuffers of older images must be dropped).
struct GpuTarget {
    std::uint64_t cmd = 0, image = 0;
    std::uint32_t format = 0;
    Extent extent;
    std::uint32_t slot = 0;
    std::uint64_t generation = 0;
};
// What the recorder left: the image's layout and the last stage/access that wrote it (VkImageLayout,
// VkPipelineStageFlags, VkAccessFlags), so the backend's transition to present orders after it.
struct GpuTargetState {
    std::uint32_t layout = 0, stage = 0, access = 0;
};
using GpuRecorder = std::function<bool(const GpuTarget&, GpuTargetState*)>;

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
    // Zero-copy present: acquires an image, lets `rec` record into it (blit of a renderer image, overlay on the GPU),
    // submits and presents. Backends without a GPU return false without side effects (the caller composes on the CPU).
    virtual bool submit_gpu(const GpuRecorder& rec) {
        (void)rec;
        return false;
    }
    virtual bool gpu_capable() const { return false; }
    // FIFO swap interval (ADR 0031): the display shows each queued frame for at least `n` vblanks (1 = 60 fps, 2 = a 30
    // lock). The backend keeps it across swapchain recreation. False when the backend cannot set it (the presenter then
    // holds frames in software, PresentPacer).
    virtual bool set_swap_interval(int n) {
        (void)n;
        return false;
    }
    virtual void close() = 0;                   // idempotent; releases the swapchain and display
};

struct PresentStats {
    std::uint64_t frames = 0;           // frames the backend accepted
    std::uint64_t recreations = 0;      // swapchain recreations after a mode change
    std::uint64_t recreate_retries = 0;    // a mode-change recreation failed and was tried once more
    std::uint64_t recreate_fallbacks = 0;  // both tries failed and the previous size was restored instead
    std::uint64_t submit_failures = 0;
    std::uint64_t gpu_clears = 0;       // frames of `frames` that the backend cleared itself (clear_present)
    std::uint64_t gpu_frames = 0;       // frames of `frames` recorded on the GPU (present_gpu)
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
    // One retry, then back to the previous size (stats recreate_retries / recreate_fallbacks, the mode still changes);
    // false only when the previous size cannot be restored either (state Failed).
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
    // Same, with the game picture scaled into a rectangle of the frame instead of the whole frame: a 4:3 pillarbox for a game
    // booted without widescreen (src/gfx/effective_state.hpp). The bars are the clear colour. x1 <= x0 means the whole frame.
    struct Picture { int x0 = 0, y0 = 0, x1 = 0, y1 = 0; };
    bool present_over(const Image* base, const DrawList& dl, Color clear, const Picture& pic);
    // A frame that is only the clear colour: the backend's GPU clear when it has one, else a composed cleared frame.
    // Outside a frame only (returns false inside begin_frame/end_frame).
    bool clear(Color c);
    // A frame recorded on the GPU by `rec` (Backend::submit_gpu). False when the backend has no GPU path or the frame
    // failed (submit_failures counts the latter); the caller then presents on the CPU path. Outside a frame only.
    bool present_gpu(const GpuRecorder& rec);
    bool gpu_capable() const { return b_.gpu_capable(); }
    // Sets the display's swap interval (Backend::set_swap_interval). Returns whether the display enforces it.
    bool set_swap_interval(int n);
    int swap_interval() const { return interval_; }
    bool swap_interval_hw() const { return interval_hw_; }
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
    int interval_ = 1;
    bool interval_hw_ = false;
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
    bool submit_gpu(const GpuRecorder& rec) override;   // only when gpu is set: calls rec, logs "gpu WxH slot=N"
    bool gpu_capable() const override { return gpu; }
    bool set_swap_interval(int n) override;   // logs "interval N"; accepted unless no_swap_interval
    void close() override;

    bool no_swap_interval = false;      // pretend the display cannot set the interval (software hold)
    int swap_interval = 1;

    bool gpu = false;                   // pretend to have the zero-copy path (submit_gpu)
    long fail_gpu_at = -1;              // 0-based submit_gpu index that fails, -1 never
    long gpu_submits = 0;
    GpuTargetState last_gpu_state;
    bool gpu_clear = false;             // pretend to be a GPU backend: clear_present() accepts and logs "clear ..."
    bool fail_open = false, fail_resize = false;
    int fail_resizes = 0;               // fail the next N resizes (a transient failure), then succeed
    long fail_submit_at = -1;           // 0-based submit index that fails, -1 never
    bool opened = false;
    Extent extent;
    long submits = 0;
    Image last;
    std::vector<std::string> events;    // "open 1280x720", "submit 1280x720 crc=89abcdef", "clear ...", "resize ...", "close"
};

}  // namespace ngb::present
