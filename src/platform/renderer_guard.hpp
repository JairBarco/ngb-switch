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

}  // namespace ngb::platform
