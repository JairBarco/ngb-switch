// SPDX-License-Identifier: GPL-3.0-or-later
// Backend choice shared by the hello NRO and the game NRO (ADR 0024): Vulkan on NXVK when the build has it
// (make NGB_VULKAN=1), else, or when the device refuses, the libnx framebuffer. Owns both backends and presenters.
// Emits the same NGB_HELLO milestones the hello NRO always did, through the sink. Compiled by ./Makefile only.
#pragma once
#include <stdio.h>

#include <functional>
#include <string>

#include "fb_backend.hpp"
#if NGB_HAVE_VULKAN
#include "vk_backend.hpp"
#endif
#include "presenter.hpp"

namespace ngb::sw {

// "NGB_HELLO <NAME> <detail>" lines (docs/architecture/PRESENTER.md section 5) to stdout (nxlink), svcOutputDebugString
// and an optional SD log file. Used by both NROs.
class MilestoneLog {
public:
    ~MilestoneLog() { close(); }
    void open(const char* path);   // optional; creates the file's directory chain is the caller's job
    void close();
    void emit(const char* name, const std::string& detail = std::string());
    bool has_file() const { return f_ != nullptr; }
private:
    FILE* f_ = nullptr;
};

class DisplayStack {
public:
    using Sink = std::function<void(const char* milestone, const std::string& detail)>;

    // Opens the display at `mode`. Returns the active presenter, or nullptr when no backend opened.
    // framebuffer_only: never open the Vulkan presenter (the deko3d backend owns the GPU; NXVK and deko3d are not
    // opened in one process).
    present::Presenter* open(present::OutputMode mode, const Sink& sink, bool framebuffer_only = false);
    present::Presenter* presenter() const { return active_; }
    const std::string& gpu_status() const { return gpu_status_; }
    int backend_rc() const;   // last backend result code, for FAIL milestones
    // What the front end asks of whichever GPU backend presents (the present loop never touches a Vulkan type for these):
    // the device is lost or out of memory for good (switch to the framebuffer, R-06), and the last frame was dropped
    // (acquire timeout or out-of-date swapchain; the next frame recreates it). Both false for the framebuffer backend.
    bool gpu_fatal() {
#if NGB_HAVE_VULKAN
        return active_ == &vk_p_ && vk_.fatal();
#else
        return false;
#endif
    }
    bool frame_dropped() {
#if NGB_HAVE_VULKAN
        return active_ == &vk_p_ && vk_.frame_dropped();
#else
        return false;
#endif
    }
#if NGB_HAVE_VULKAN
    // The Vulkan backend when it is the active one (its device is shared with the game NRO's renderer), else nullptr. Only for
    // building the renderer's shared device handles at start-up (VkShared); the present loop uses gpu_fatal()/frame_dropped().
    VkBackend* vulkan() { return active_ == &vk_p_ ? &vk_ : nullptr; }
#endif
    // R-06: Vulkan failed mid-run (device lost, out of memory). Releases the swapchain and surface (the NWindow is
    // free again), keeps the device alive for a renderer that may still hold objects on it, and opens the framebuffer
    // backend at `mode`. Returns the new presenter, or nullptr when the framebuffer does not open either.
    present::Presenter* fallback_to_framebuffer(present::OutputMode mode, const Sink& sink);
    // Destroys the Vulkan device once no renderer uses it (after GameFrames::release_lost_gpu()). Idempotent.
    void release_vulkan();

private:
    FbBackend fb_;
    present::Presenter fb_p_{fb_};
#if NGB_HAVE_VULKAN
    VkBackend vk_;
    present::Presenter vk_p_{vk_};
#endif
    present::Presenter* active_ = nullptr;
    std::string gpu_status_;
};

}  // namespace ngb::sw
