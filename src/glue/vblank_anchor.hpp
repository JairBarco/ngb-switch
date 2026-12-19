// SPDX-License-Identifier: GPL-3.0-or-later
// Guest-to-wall time anchor for the guest's vblank (frame pacing, ADR 0031; used by VblankSource in vblank.hpp). Header
// only and dependency-free, so the host pacing harness (tests/present/pace_harness.cpp) uses the same logic.
#pragma once
#include <cstdint>

namespace ngb::glue {

// Maps guest time to wall time for the real-time anchor. Pure: tests drive it with a fake clock.
// wait_ns() returns how long to wait so that guest time `guest_ns` is not shown before its wall time. A guest that fell
// more than max_lag_ns behind is re-anchored at the current wall time (the debt is dropped, so it never catches up with
// a burst of fast vblanks); a guest that is ahead waits. The first call anchors.
class RealtimeAnchor {
public:
    explicit RealtimeAnchor(int64_t max_lag_ns = 2 * 16'666'667) : max_lag_(max_lag_ns) {}
    int64_t wait_ns(int64_t guest_ns, int64_t wall_ns);
    int64_t wall_for(int64_t guest_ns) const { return offset_ + guest_ns; }  // wall time guest_ns is due at
    bool anchored() const { return anchored_; }
    uint64_t reanchors() const { return reanchors_; }  // times the guest fell behind by more than max_lag_ns
    void reset() { anchored_ = false; }
    // Phase lock (opt-in, NGB_PACE_PHASE_LOCK=1): moves every later due time by `delta_ns` (positive: later). The
    // presenter steers the guest's vblank phase against the display's vsync with small steps; guest time is untouched.
    void nudge(int64_t delta_ns) {
        if (anchored_) offset_ += delta_ns;
    }

private:
    int64_t max_lag_;
    int64_t offset_ = 0;  // wall - guest
    bool anchored_ = false;
    uint64_t reanchors_ = 0;
};

inline int64_t RealtimeAnchor::wait_ns(int64_t guest_ns, int64_t wall_ns) {
    if (!anchored_) {
        offset_ = wall_ns - guest_ns;
        anchored_ = true;
        return 0;
    }
    const int64_t due = offset_ + guest_ns;
    if (due >= wall_ns) return due - wall_ns;
    if (wall_ns - due > max_lag_) {  // behind real time: run late from here on, never catch up in a burst
        offset_ = wall_ns - guest_ns;
        ++reanchors_;
    }
    return 0;
}

}  // namespace ngb::glue
