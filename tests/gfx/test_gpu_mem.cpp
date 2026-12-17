// SPDX-License-Identifier: GPL-3.0-or-later
// Acceptance tests for ADR 0035 (guest CPU writes and reads of GPU-resident memory, board item Q-06 items 3 and 4).
// Synthetic method streams and a synthetic guest RAM (tests/gfx/nv_streams.hpp), rendered by the CPU reference.
//
// Both items are parked (ADR 0035 "Decision"): the measured title never needs them. One test is active now and pins
// today's behaviour (`NGB_GPU_MEM_TRACK=rehash`, the default). The others are skeletons: they report
// "PENDING(Q-06)" until src/gfx/kelvin.hpp defines NGB_HAVE_GPU_MEM_TRACK (phase A, the diagnostic) or
// NGB_HAVE_GPU_WRITEBACK (phase B, item 4); the item 3 `pages` tests wait for NGB_HAVE_GPU_MEM_PAGES (phase B,
// item 3). The implementer keeps the names, writes the bodies the comments describe, and may tighten a check,
// never weaken it. Page-protection mechanics on a real CPU are in tests/platform/mem/test_page_track.cpp.
#include "nv_streams.hpp"
#include "test_util.hpp"

#include "../../src/gfx/image.hpp"

#include <cstdio>

using namespace ngb::gfx;

namespace {
// Methods of a stream except the trailing FLIP_INCREMENT_WRITE (0x012C).
void feed(Kelvin& k, const ngbt_nv::Stream& s, bool with_flip) {
    for (const auto& mp : s.m)
        if (with_flip || mp.first != 0x012C) k.method(0x97, mp.first, mp.second);
}
}  // namespace

// Active now. Today's contract (GFX-9): a texture decoded in a frame is reused for the rest of that frame; its bytes
// are hashed again on the next frame. A CPU write between two uses in one frame is therefore not seen until the next
// frame (the documented limit ADR 0035 measured as never exercised by the title). `rehash` must keep this exactly.
TEST(rehash_default_sees_a_write_on_the_next_frame_only) {
    ngbt_nv::Stream t = ngbt_nv::scene_palette();
    NvCpuRenderer r;
    Kelvin k(r, &t.ram);
    Image img;
    k.set_present([&](const NvSurface& surf) { r.read(surf, &img); });
    feed(k, t, false);                 // frame 1, first use: palette entry 0 is the orange 0xE0....
    t.ram.put32(0x9000, 0xFF0000FFu);  // the CPU makes it blue between two uses in the same frame
    feed(k, t, true);                  // second use, then the flip
    CHECK_EQ(int(img.px(4, 8)[0]), 0xE0);  // stale within the frame (rehash)
    feed(k, t, true);                  // frame 2: re-hashed, decoded again
    CHECK_EQ(int(img.px(4, 8)[0]), 0x00);
    CHECK_EQ(int(img.px(4, 8)[2]), 0xFF);
    CHECK_EQ(k.stats().texture_failures, 0u);
}

#define PENDING(name, what) \
    TEST(name) { std::printf("  PENDING(Q-06) %s: ADR 0035 %s not implemented yet\n", #name, what); }

#ifndef NGB_HAVE_GPU_MEM_TRACK
// Phase A, the diagnostic (`NGB_GPU_MEM_CHECK=1`), driven by a synthetic stream and a synthetic RAM:
//  - gpu_mem_flag_parsing_defaults: NGB_GPU_MEM_TRACK unset/empty/unknown -> rehash, NGB_GPU_WRITEBACK -> off,
//    NGB_GPU_MEM_CHECK unset -> off; exact strings only; one log line for an unknown value.
//  - check_counts_a_write_after_use_within_a_frame: the scene above with the check on reports
//    tex_pages_cpu_w = 1, tex_ranges_changed_flip = 1, tex_reuse_stale = 1 for frame 1 and 0 for frame 2.
//  - check_counts_a_read_of_a_gpu_written_surface: scene_rtt with a guest read of the target's first page after the
//    flip reports rt_cpu_r = 1, rt_cpu_w = 0.
//  - check_ignores_a_colour_masked_pass: a depth-only pass (colour mask 0) at colour offset 0 marks no page as
//    GPU-written (the false positive ADR 0035 measured); a colour clear does.
//  - check_off_changes_nothing: with the check off the method trace, the stats and the image equal a run without
//    the hooks, and no page permission is ever changed.
PENDING(gpu_mem_flag_parsing_defaults, "phase A")
PENDING(check_counts_a_write_after_use_within_a_frame, "phase A")
PENDING(check_counts_a_read_of_a_gpu_written_surface, "phase A")
PENDING(check_ignores_a_colour_masked_pass, "phase A")
PENDING(check_off_changes_nothing, "phase A")
#endif

#ifndef NGB_HAVE_GPU_MEM_PAGES
// Phase B, item 3 (`NGB_GPU_MEM_TRACK=pages`), with a fake tracker that records protect/unprotect calls and lets the
// test raise "write faults" in guest order:
//  - pages_sees_a_same_frame_write: the scene above shows blue already in frame 1.
//  - pages_skips_the_rehash_of_clean_textures: frame 2 with no write hashes 0 texture bytes (KelvinStats counter)
//    and draws the same image as rehash.
//  - pages_fence_on_fault_waits_for_the_render_thread: with a threaded consumer, a guest write to a texture page
//    whose last use the render thread has not decoded blocks until it has; the draw shows the bytes before the
//    write; the wait is bounded (timeout counted, never a hang).
//  - pages_equals_rehash_when_nothing_is_written: identical trace hash, stats and image for every golden stream.
//  - pages_unprotects_on_eviction_and_retracks_on_reuse: a texture evicted from the cache leaves its pages writable;
//    reused, it is protected again.
PENDING(pages_sees_a_same_frame_write, "phase B item 3")
PENDING(pages_skips_the_rehash_of_clean_textures, "phase B item 3")
PENDING(pages_fence_on_fault_waits_for_the_render_thread, "phase B item 3")
PENDING(pages_equals_rehash_when_nothing_is_written, "phase B item 3")
PENDING(pages_unprotects_on_eviction_and_retracks_on_reuse, "phase B item 3")
#endif

#ifndef NGB_HAVE_GPU_WRITEBACK
// Phase B, item 4 (`NGB_GPU_WRITEBACK=fault`), CPU reference renderer:
//  - writeback_off_leaves_guest_bytes: today: the guest reads whatever was in memory (render-to-texture unchanged).
//  - writeback_fault_read_returns_the_rendered_pixels: scene_rtt; a guest read of the target page returns the
//    rendered pixels in the surface format (A8R8G8B8, R5G6B5, X1R5G5B5), pitch and layout (linear and swizzled).
//  - writeback_of_a_scaled_target_downsamples_to_guest_size: the same at render scale 2 (box filter, the golden).
//  - writeback_depth_surface_in_guest_format: Z16 and Z24S8 read back as the guest stores them.
//  - writeback_then_cpu_write_drops_the_render_target_entry: after the write-back a CPU write makes the stage
//    decode guest memory again (rtt_cpu_writes = 1).
//  - writeback_masked_colour_pass_never_faults: the measured false positive does not trigger a readback.
PENDING(writeback_off_leaves_guest_bytes, "phase B item 4")
PENDING(writeback_fault_read_returns_the_rendered_pixels, "phase B item 4")
PENDING(writeback_of_a_scaled_target_downsamples_to_guest_size, "phase B item 4")
PENDING(writeback_depth_surface_in_guest_format, "phase B item 4")
PENDING(writeback_then_cpu_write_drops_the_render_target_entry, "phase B item 4")
PENDING(writeback_masked_colour_pass_never_faults, "phase B item 4")
#endif

int main() { return ngbt::run_all("test_gpu_mem"); }
