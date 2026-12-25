// SPDX-License-Identifier: GPL-3.0-or-later
// Crash-loop guard for an experimental renderer (RC13 Renderer row). A marker file lives from just before the backend opens
// until the first game frame is on screen (or a clean exit). A launch that finds the marker still there knows the previous
// launch with that renderer ended early (crash, kill, power loss) and must not choose it again. Pure file operations: the
// caller decides what to fall back to and rewrites its own settings. Not for the default renderer: only arm() when the
// experimental one is about to open.
#pragma once
#include <string>
#include <utility>

namespace ngb::platform {

class RendererGuard {
public:
    explicit RendererGuard(std::string marker_path) : path_(std::move(marker_path)) {}
    // True (once) when the marker of an earlier launch is still there; the marker is consumed.
    bool previous_launch_crashed();
    // Whether the marker is there, without touching it (the front end decides first, see decide_renderer).
    bool marker_present() const;
    // Writes the marker. Call right before the experimental backend opens. False when it cannot be written (the launch goes on
    // unguarded).
    bool arm();
    // Removes the marker: the first game frame was shown, or the launch ended by plan. Safe to call any time, any number of times.
    void disarm();
    bool armed() const { return armed_; }

private:
    std::string path_;
    bool armed_ = false;
};

// Which renderer this launch opens, from what asked for it and whether the last deko3d launch ended early. Pure: the front end
// applies it. `env` is NGB_GFX_BACKEND ("" or null: not set), `settings_deko3d` is Settings > Graphics > Renderer, `marker` is
// RendererGuard::marker_present().
//   - deko3d is wanted when env says "deko3d", or env is unset and the setting says deko3d; env "vulkan" (or anything else) wins.
//   - wanted and the marker is there: Vulkan this time (fell_back). If the env asked for it (env_ignored) the marker STAYS, so every
//     boot keeps ignoring the override until the line is removed (no crash on alternate boots); if the setting asked, the marker is
//     consumed and the front end rewrites the setting to Vulkan.
//   - wanted and no marker: open deko3d guarded (the front end arms the marker before it opens).
//   - not wanted: a stale marker is consumed.
struct RendererDecision {
    bool deko3d = false;         // open deko3d
    bool guarded = false;        // arm the marker before opening it
    bool fell_back = false;      // wanted deko3d but the last launch with it ended early: Vulkan this time
    bool env_ignored = false;    // ... and the env override asked for it: ignored for this boot
    bool consume_marker = false; // remove the marker now (RendererGuard::previous_launch_crashed())
};
inline RendererDecision decide_renderer(const char* env, bool settings_deko3d, bool marker) {
    RendererDecision d;
    const bool env_set = env && *env;
    const bool env_dk = env_set && std::string(env) == "deko3d";
    const bool wanted = env_set ? env_dk : settings_deko3d;
    if (!wanted) {
        d.consume_marker = marker;
        return d;
    }
    if (marker) {
        d.fell_back = true;
        d.env_ignored = env_dk;
        d.consume_marker = !env_dk;
        return d;
    }
    d.deko3d = true;
    d.guarded = true;
    return d;
}

}  // namespace ngb::platform
