// SPDX-License-Identifier: GPL-3.0-or-later
// Core selection for the game NRO's three busy threads (R-05, docs/DECISIONS_LOG.md GN-5). Horizon does not promise to
// time-slice threads of equal priority on one core, and the boot (guest), render and presenter threads all run at
// priority 0x2C, so each gets its own core. Pure logic, no libnx: src/switch/boot/main.cpp feeds it the process core
// mask (svcGetInfo InfoType_CoreMask) and applies the result with svcSetThreadCoreMask / threadCreate.
#pragma once
#include <cstdint>

namespace ngb::platform {

enum class ThreadRole : int { Guest = 0, Render = 1, Presenter = 2 };
constexpr int kThreadRoles = 3;

#ifndef NGB_CORES_DEFAULT
#define NGB_CORES_DEFAULT "0,1,2"   // guest, render, presenter. Override at build time: CXXFLAGS+=-DNGB_CORES_DEFAULT='"0,1,2"'
#endif

// Requested core per role; -1 = leave that thread where the system put it.
struct CoreRequest {
    int core[kThreadRoles] = {0, 1, 2};
};

// Parses "g,r,p" (three core numbers 0-7, "-" or "x" for unpinned) or "off" (no pinning). False on bad text; *out is
// untouched then.
bool parse_core_spec(const char* text, CoreRequest* out);

struct CorePlan {
    int core[kThreadRoles] = {-1, -1, -1};   // chosen core per role, -1 = do not pin
    bool relocated = false;                  // a requested core was not available and a role was moved
    bool shared = false;                     // two roles ended up on one core (fewer cores than roles)
    bool pinned() const { return core[0] >= 0 || core[1] >= 0 || core[2] >= 0; }
    int ideal(ThreadRole r) const { return core[static_cast<int>(r)]; }
    std::uint64_t affinity(ThreadRole r) const { return core[static_cast<int>(r)] < 0 ? 0 : (1ull << core[static_cast<int>(r)]); }
};

// available_mask: bit n set = this process may run on core n (libnx homebrew in application mode gets cores 0-2; core 3
// is kept by the system, so the default layout never asks for it). A requested core outside the mask moves to the
// available core with the fewest roles on it (lowest id wins ties). An empty mask means no pinning.
CorePlan plan_cores(std::uint64_t available_mask, const CoreRequest& want);

// Audio thread (ADR 0027, decision AUD-3): it shares the presenter's core (PLATFORM_LAYER.md section 7 proposal: audio,
// input and presenter on core 2), at a higher priority than the 0x2C threads so its 5 ms blocks preempt the presenter,
// which mostly waits on vsync. Not a fourth ThreadRole: the three busy threads keep their own cores.
constexpr int kAudioThreadPriority = 0x2B;
// The audio thread's core: the presenter's, else the guest's, else -1 (unpinned).
int audio_core(const CorePlan& plan);

// NV2A pusher thread (ADR 0033, opt-in NGB_PUSHER=async): on the render thread's core at 0x2C, one above the renderer's
// 0x2D, so the renderer never preempts it while it holds the device lock; it sleeps when the push buffer is drained.
// Core 0 keeps the guest alone.
constexpr int kPusherThreadPriority = 0x2C;
// The pusher's core (ASYNC-2): the render thread's, else the presenter's, but never the guest's while the guest is pinned
// (a core the guest shares is the parse and the flip wait back on the game's core). -1: leave it unpinned, which on a
// plan where every other core is the guest's means there is no better place.
int pusher_core(const CorePlan& plan);
// Affinity mask for the pusher (and the render thread when its planned core is the guest's): every core in `avail`
// except the guest's; 0 when that leaves nothing.
std::uint64_t non_guest_mask(const CorePlan& plan, std::uint64_t avail);

// Render split record thread (rc8, NGB_RENDER_SPLIT=1, src/pgraph/render_split.hpp): Vulkan recording, submits and the
// flip's snapshot, fed by the render thread (which keeps the Kelvin decode beside the pusher on its core). It goes to the
// presenter's core, which is mostly idle (the presenter waits on vsync, audio is about 2 ms per 33 ms frame), at 0x2D:
// below the presenter (0x2C) and audio (0x2B) so a long record batch never delays a vsync present or an audio block. The
// I/O worker shares 0x2D there; both block often (the record thread at every drained queue, the I/O worker between
// reads), and the I/O worker is busy mostly in load screens.
constexpr int kRecordThreadPriority = 0x2D;
// The record thread's core: the presenter's, else the render thread's, never the guest's while the guest is pinned; -1:
// unpinned (the caller then keeps it off the guest's core with non_guest_mask, as for the pusher).
int record_core(const CorePlan& plan);
// True when the record thread gets a core of its own beside the decode (render) thread and off the guest's, or nothing is
// pinned (the OS places it). False when only the guest's and the render thread's cores are left (fewer than 3 cores):
// the split would then only add queue work on the decode's core, so the game keeps recording inline.
bool split_has_own_core(const CorePlan& plan);

// Self-profiler sampling thread (docs/perf/PROFILER.md): the presenter's core at 0x2A, above audio. It wakes 500 to 1000 times
// a second for about 10 us (pause the guest thread, read its context, resume), so it never competes for long; a lower priority
// would starve it whenever the presenter is busy and the samples would bunch up.
constexpr int kProfilerThreadPriority = 0x2A;

// I/O worker (ADR 0030 items (h) and (m), docs/architecture/IO_PREFETCH.md): overlapped guest reads and zpack
// read-ahead decodes. It shares the presenter's core with audio, below both: audio 0x2B and the presenter 0x2C stay
// ahead of it, and it is the only thread at 0x2D there (TIMING_AND_THREADS section 6: no two busy threads at one
// non-0x3B priority on a core). Its work is bursty (load screens), so it fills the presenter's vsync waits.
constexpr int kIoThreadPriority = 0x2D;
// Pipeline compile worker (src/pgraph/vk_renderer.cpp, ADR 0028 option 4): builds specialised and uber pipelines off the
// render thread. Same core as the I/O worker, one step below it (0x2E), so a compile only fills the presenter's vsync
// waits and never preempts the guest, render, presenter, audio or I/O threads.
constexpr int kCompileThreadPriority = 0x2E;
// rc11 P1: the compile worker's background builds (specialised pipelines, prewarm, cache saves) once an urgent compile
// thread at kCompileThreadPriority takes the twins draws wait for: the application's lowest priority, so they only use
// time nothing else wants and a twin's build preempts them on the shared core.
constexpr int kCompileBackgroundPriority = 0x3B;
// The I/O worker's core: the same rule as audio_core (the presenter's, else the guest's, else -1).
int io_core(const CorePlan& plan);

}  // namespace ngb::platform
