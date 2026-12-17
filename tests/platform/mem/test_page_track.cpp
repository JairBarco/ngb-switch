// SPDX-License-Identifier: GPL-3.0-or-later
// Acceptance tests for ADR 0035 phase B: page-protection tracking of guest RAM on a real CPU (arm64 Linux/macOS, the
// POSIX GuestSpace and the ADR 0018 handler). Synthetic memory only. Pending until src/platform/mem/page_track.hpp
// exists; each case then runs real loads and stores against a GuestSpace and checks what the tracker recorded.
// Names are fixed; checks may be tightened, never weakened.
#include <cstdio>

#include "../check.hpp"

#if !__has_include("page_track.hpp")
#define PENDING(name, what) \
    TEST(name) { std::printf("  PENDING(Q-06) %s: ADR 0035 %s\n", #name, what); }
// A write to a write-protected page (window or 0x80000000 alias view) faults once, sets the dirty bit of its 4 KiB
// guest page, leaves the host page writable and resumes at the same instruction; a second write does not fault.
PENDING(write_fault_sets_dirty_and_resumes, "phase B item 3")
// Both guest views of one physical page are protected and unprotected together.
PENDING(window_and_alias_views_tracked_together, "phase B item 3")
// The device view (a third mapping of the same backing, used by the pusher and the render thread) never faults,
// whatever the guest views' protection; a write through it is seen by the guest views.
PENDING(device_view_never_faults, "phase B")
// Host pages larger than 4 KiB (Apple Silicon: 16 KiB): a fault marks only the faulting guest page dirty and the
// rest of the host page "untracked until re-protected", which forces a re-hash of the textures there.
PENDING(host_page_larger_than_guest_page, "phase B item 3")
// A no-access page (item 4) faults on a read; the hook runs before resume and may fill the page through the
// device view; the read then returns the filled bytes.
PENDING(read_fault_hook_fills_then_resumes, "phase B item 4")
// A fault in a tracked page from a thread that is not a guest thread is a host bug: the handler chains, the process
// would die (checked with a fork), nothing is unprotected silently.
PENDING(non_guest_thread_fault_is_not_absorbed, "phase B")
// Faults outside tracked pages still reach the ADR 0018 MMIO path unchanged (a device read at 0xFD000000 works
// with tracking on).
PENDING(mmio_faults_unchanged_with_tracking_on, "phase B")
// Tracking off (the default): no mprotect call, no handler change, GuestSpace identical to today.
PENDING(tracking_off_changes_nothing, "phase B")
#endif
