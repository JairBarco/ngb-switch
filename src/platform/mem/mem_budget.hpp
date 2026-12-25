// SPDX-License-Identifier: GPL-3.0-or-later
// Whole-process memory budget (ADR 0030 item n, docs/perf/MEMORY_BUDGET.md). Two parts, both portable so they test
// on the host:
//   - MemLedger: per-subsystem byte counters (current and peak, plus the peak of their sum), updated by the code that
//     owns each kind of memory or by a sampler. Counters only, no guest data; the host harness prints them locally.
//   - plan_budget(): the per-subsystem caps for a launch (applet or application), checked against the memory the
//     process has. Over the limit, the reducible caps step down in a fixed order (texture cache, rings, render
//     targets, zpack block cache) until the plan fits; if the floors still do not fit, the plan says so with a
//     message the user can act on.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::mem {

enum class Sub : uint8_t {
    GuestWindow,  // committed guest RAM window (kshim GuestMemory granules)
    Code,         // NRO image: lifted .text + runtime, rodata, data, bss
    Heap,         // C/C++ heap in use (malloc/new), not counting the items below that come from it
    Rings,        // renderer upload rings (vertex, index, combiner state, staging), both submit contexts
    Targets,      // render targets, multisampled targets, zeta buffers
    Textures,     // decoded texture cache
    Zpack,        // zpack decoded-block cache
    Audio,        // audio ring and mixer buffers
    Stacks,       // host stacks of guest threads and fibers, the boot thread
    Overlay,      // overlay frame image, draw list, font
    GpuCmd,       // deko3d command memory (GpuBackend::memory_blocks().cmd); 0 on Vulkan
    GpuData,      // deko3d data blocks (GpuBackend::memory_blocks().data); 0 on Vulkan
    System,       // libnx, NXVK/Mesa internals (BO cache), swapchain
    kCount
};
constexpr int kSubCount = static_cast<int>(Sub::kCount);
const char* to_string(Sub s);

class MemLedger {
public:
    void set(Sub s, uint64_t bytes);
    void add(Sub s, int64_t delta);   // clamps at 0
    uint64_t current(Sub s) const { return cur_[idx(s)].load(std::memory_order_relaxed); }
    uint64_t peak(Sub s) const { return peak_[idx(s)].load(std::memory_order_relaxed); }
    uint64_t total() const;
    uint64_t total_peak() const { return total_peak_.load(std::memory_order_relaxed); }
    void reset();
    // One line: "mem: total_mib=.. total_peak_mib=.. guest_window=cur/peak ..." (MiB, one decimal). Counters only.
    std::string report() const;

private:
    static int idx(Sub s) { return static_cast<int>(s); }
    void bump_peaks(int i, uint64_t v);
    std::atomic<uint64_t> cur_[kSubCount] = {}, peak_[kSubCount] = {};
    std::atomic<uint64_t> total_peak_{0};
};

// The process-wide ledger (the runtime, the renderer glue and the harness sampler write to it).
MemLedger& ledger();

enum class LaunchMode : uint8_t { Applet, Application };
const char* to_string(LaunchMode m);

constexpr uint64_t kMiB = 1ull << 20;

// Caps per subsystem, in bytes. Fixed items are what the build needs (no runtime knob shrinks them); reducible ones
// have a knob and a floor.
struct BudgetConfig {
    // Fixed.
    uint64_t guest_window = 128 * kMiB;  // KernelConfig::window; committed lazily, see GuestMemory
    uint64_t code = 24 * kMiB;           // NRO image (lifted .text dominates; MEMORY_BUDGET.md measures it)
    uint64_t heap = 128 * kMiB;          // runtime heap; host gameplay peak 121 MiB with the renderer (MEMORY_BUDGET.md)
    uint64_t audio = 2 * kMiB;
    uint64_t stacks = 128 * kMiB;        // 8 MiB boot thread + guest threads and fibers at 4 MiB each (host gameplay:
                                         // 6 threads + 16 fibers live = 96 MiB); committed up front on Horizon
    uint64_t overlay = 16 * kMiB;
    uint64_t system = 160 * kMiB;        // libnx + NXVK/Mesa internals (BO cache 128 MiB default) + swapchain
    // Reducible (knob, floor).
    uint64_t textures = 768 * kMiB;      // floor 64 MiB. Was 256 (RENDERER.md §11); rc4 console, first mission: the cap
                                         // full (3,139 evictions, re-uploads) with the process at 981 of 3,189 MiB, so
                                         // the application plan gives the cache 768 (MEMORY_BUDGET.md §4.2)
    uint64_t rings = 304 * kMiB;         // 2 contexts x (64 + 16 + 8 + 64 MiB) caps (ADR 0025 amendment 10); floor 20
    uint64_t targets = 192 * kMiB;       // GpuBackend::set_target_budget (soft); floor 48 MiB
    uint64_t zpack = 1 * kMiB;           // ZpackVfs cache_blocks x 128 KiB (8 blocks); floor 256 KiB

    uint64_t fixed() const { return guest_window + code + heap + audio + stacks + overlay + system; }
    uint64_t reducible() const { return textures + rings + targets + zpack; }
    uint64_t total() const { return fixed() + reducible(); }
};

struct BudgetFloors {
    uint64_t textures = 64 * kMiB, rings = 20 * kMiB, targets = 48 * kMiB, zpack = 256 * 1024;
};

// Documented process sizes (MEMORY_BUDGET.md: hbloader gives the NRO's process all its memory but 2 MiB; about
// 3.2 GB as an application, about 400 MB as a library applet). Used only when the console cannot be asked.
constexpr uint64_t kApplicationLimitDefault = 3200 * kMiB;
constexpr uint64_t kAppletLimitDefault = 400 * kMiB;
// Memory kept free for the unexpected (allocator slack, fragmentation): never planned into a cap.
constexpr uint64_t kHeadroom = 64 * kMiB;

// Defaults per launch mode. Application: the design caps above. Applet: the reducible items start at their floors
// (the applet pool cannot hold the application caps), so an applet launch plans the same way every time.
BudgetConfig default_budget(LaunchMode mode, uint64_t code_bytes = 0);

struct BudgetPlan {
    BudgetConfig caps;                    // what to apply
    uint64_t limit = 0;                   // process memory the plan was checked against
    uint64_t planned = 0;                 // caps.total() + headroom
    bool fits = false;
    std::vector<std::string> fallbacks;   // each step taken, e.g. "textures 256->128 MiB"
    std::string error;                    // !fits: what is over and what the user can do
    std::string summary() const;          // one line for the milestone log
};

// Fits `want` under `limit` (process memory). Steps, each halving until its floor, in order: textures, rings,
// targets, zpack; then everything at its floor. Caps below their floor are raised to it first. limit 0 = unknown:
// no reduction, fits.
BudgetPlan plan_budget(const BudgetConfig& want, uint64_t limit, LaunchMode mode,
                       const BudgetFloors& floors = BudgetFloors());

}  // namespace ngb::mem
