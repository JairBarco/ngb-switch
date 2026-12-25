// SPDX-License-Identifier: GPL-3.0-or-later
// Command memory for DkNvRenderer's command buffer: one memory block cut into slices. The command buffer starts each
// command list with slice 0; when deko3d runs out it calls back (DkCmdBufMaker::cbAddMem) and gets the next slice.
// Before a draw, a list that used `high` slices is flushed, so the callback always finds room for what one draw
// records. Counts the peak per submit and the flushes forced. Host-tested (tests/pgraph/test_dksh_info.cpp).
#pragma once
#include <algorithm>
#include <cstdint>

namespace ngb::sw {

class CmdMemSlices {
public:
    // `total_bytes` of the block from `base` (one region per command context in flight).
    CmdMemSlices(std::uint32_t total_bytes, std::uint32_t slice_bytes, std::uint32_t high_slices, std::uint32_t base = 0)
        : slice_(slice_bytes), count_(total_bytes / slice_bytes), high_(std::min(high_slices, total_bytes / slice_bytes)), base_(base) {}
    std::uint32_t base() const { return base_; }

    std::uint32_t slice_bytes() const { return slice_; }
    // A new list starts in slice 0 (the caller adds it to the command buffer).
    void reset() {
        note_peak();
        used_ = 1;
    }
    // The next slice's offset for a request of `min_bytes`; false when none is left or the request is larger than a
    // slice (deko3d then reports out of memory: the renderer goes fatal and the owner falls back).
    bool next(std::uint32_t min_bytes, std::uint32_t* offset) {
        if (min_bytes > slice_ || used_ >= count_) return false;
        *offset = base_ + used_ * slice_;
        ++used_;
        note_peak();
        return true;
    }
    // Before a draw: true when the list should be submitted first (and counts it as forced by memory).
    bool should_flush() {
        if (used_ < high_) return false;
        ++forced_;
        return true;
    }
    std::uint32_t used_slices() const { return used_; }
    std::uint64_t peak_bytes() const { return static_cast<std::uint64_t>(peak_) * slice_; }
    std::uint64_t forced_flushes() const { return forced_; }

private:
    void note_peak() { peak_ = std::max(peak_, used_); }
    std::uint32_t slice_, count_, high_, base_, used_ = 1, peak_ = 1;
    std::uint64_t forced_ = 0;
};

}  // namespace ngb::sw
