// SPDX-License-Identifier: GPL-3.0-or-later
// Host harness renderer (ADR 0025, local only): PgraphTap -> Kelvin -> VkNvRenderer (Khronos loader + MoltenVK on
// macOS, loaded with dlopen) -> FrameDumpBackend, a present::Backend that writes every Nth presented frame as PNG.
// The output directory must be under ~/ngb-local and outside any git checkout (frames of the title are game-derived and
// stay local; default ~/ngb-local/host-boot/frames/, see frame_dir.hpp). Reports counts only.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "../present/presenter.hpp"
#include "gpu_backend.hpp"

namespace ngb::pgraph {

// present::Backend that writes frame k when k % every == 0, as <dir>/frame_<k>.png. Counts non-empty frames (any pixel
// different from the first one).
class FrameDumpBackend final : public present::Backend {
public:
    FrameDumpBackend(std::string dir, unsigned every) : dir_(std::move(dir)), every_(every ? every : 1) {}
    const char* name() const override { return "frame-dump"; }
    bool open(present::Extent) override { return true; }
    bool resize(present::Extent) override { return true; }
    bool submit(const present::Image& frame) override;
    void close() override {}

    // Whether frame k is written (the caller reads back only those).
    bool wants(std::uint64_t k) const { return k % every_ == 0; }
    void skip() { ++frames; }   // a presented frame that was not read back
    std::uint64_t frames = 0, written = 0, non_empty = 0, write_failures = 0;
    std::uint64_t inspected = 0;   // frames whose pixels were seen (non_empty counts among these)

private:
    std::string dir_;
    unsigned every_;
};


// Stable 30 on the harness (NGB_STABLE30=1, local measurement; docs/perf/QUALITY_KNOBS.md section 5). The flip probe
// (tools/host-boot, where the load models know when a frame is shown) reports each shown frame; the render thread feeds
// them to gfx::Stable30Controller at its next flip and applies the level. Without a caller the renderer times its own
// flips. host_flip_gpu_ms() is the GPU time (timestamp queries) of the newest flip that has one, for the gpu-scale model.
void stable30_host_frame(double frame_ms, double cpu_ms, double gpu_ms);
double host_flip_gpu_ms();

class HostFrames {
public:
    struct Options {
        std::string dir;         // frame directory (created; must be under ~/ngb-local, refused inside a checkout)
        unsigned every = 60;     // write every Nth presented frame
        int flip_wait_ms = 50;
        // Scripted overlay check (F2, local only): from presented frame `overlay_chord_frame` (>0) the harness holds
        // Minus+R for 20 frames, runs the in-game settings overlay (overlay::Session, settings file in `dir`) and draws
        // it on the GPU over the game frame. The summary counts the frames with the menu open.
        unsigned overlay_chord_frame = 0;
        // Draw only once this returns true (checked at each flip; local triage of late scenes). Before it, the decoder
        // keeps state but nothing is drawn or presented (gfx::Kelvin::set_state_only). Empty: draw from the start.
        std::function<bool()> draw_from;
        // Q-02: a recipes file (recipes.bin format) merged into the pipeline prewarm list at startup (host-boot
        // --prewarm-from, or NGB_PGRAPH_PREWARM_FROM). Recipes are derived from a game's draw state: local files only,
        // never committed or packaged.
        std::string prewarm_from;
        // Injected backend (RC13 deko3d lane, host stand-in): when set, called once instead of opening the Vulkan renderer. It
        // returns an open GpuBackend or null with the reason in its argument. The Vulkan-only parts (snapshot, compositor,
        // zero-copy presenter) are skipped for it, and frames are written through GpuBackend::read(). Empty: Vulkan, as before.
        std::function<std::unique_ptr<GpuBackend>(std::string*)> open_native;
    };
    // Installs the process-wide NV2A method tap and starts the render thread. Returns null (with *err) on failure:
    // no Vulkan loader or device, or a refused directory.
    static std::unique_ptr<HostFrames> start(const Options& o, std::string* err);
    ~HostFrames();
    // One line of counts (frames, written, non-empty, draws, unimplemented methods, ring counters).
    std::string summary() const;
    // The UNDER30 lines (src/gfx/under30.hpp) with this prefix, one per class; classes when a profiler ran.
    std::string under30_lines(const char* prefix, bool fight_route = false) const;
    // Stops the render thread and saves the pipeline cache (host-boot ends with _Exit, which skips destructors). Idempotent.
    void finish();
    // Local log lines (unimplemented methods, first use) go here; default stderr.
    struct Impl;

private:
    explicit HostFrames(std::unique_ptr<Impl> i);
    std::unique_ptr<Impl> impl_;
};

}  // namespace ngb::pgraph
