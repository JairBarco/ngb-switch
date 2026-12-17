// SPDX-License-Identifier: GPL-3.0-or-later
// Native kernels for the game's movie decoder (ADR 0037): the host side every kernel hook shares.
//
// Each kernel replaces one hot stage of the game's MPEG-1 player (colour conversion, coefficient decode, motion
// compensation, IDCT) through the local annotation set's hooks.json (`fallback: true`): the hook either does the
// whole call, bit for bit as the lifted function would, or declines before it changes anything and the lifted body
// runs. Nothing game-derived is here: the binding (which guest function is which stage, the game variables a stage
// touches) is in the local annotation set (hooks.json and data.json, RECOMP_PIPELINE.md section 3), and the game's
// tables are read from guest memory at run time.
//
// Switches:
//   build    -DNGB_MOVIE_KERNELS=0 compiles every hook to "decline" (the lifted path only).
//   runtime  NGB_MOVIE_KERNELS=off forces the lifted path for all kernels; NGB_MV_OFF=colour,idct,... for some.
//   G2       NGB_MV_DIFF=1: every call runs the kernel, undoes it, runs the lifted function, and compares the guest
//            memory each wrote and the registers (local differential, ADR 0037 G2). NGB_MV_DIFF_FULL=<n> also
//            compares all of guest RAM on the first 4 calls of each kernel and then every n-th call.
//   stats    NGB_MV_STATS=1 prints per-kernel counters at exit (always printed in diff mode).
#pragma once

#include <cstddef>
#include <cstdint>

namespace ngb::mv {

enum Kernel : unsigned {
    kColour = 0,
    kCoeffIntra,
    kCoeffInter,
    kMc,
    kIdct,
    kKernelCount
};

// Short names used by NGB_MV_OFF and the statistics.
const char* kernel_name(Kernel k);

// One hooked call: the guest's general registers at entry (eax ecx edx esp ebx esi edi ebp; esp points at the
// return address), the guest window, and the journal the differential mode keeps.
class Call {
public:
    enum { EAX, ECX, EDX, ESP, EBX, ESI, EDI, EBP };
    uint32_t gpr[8];

    // Host pointer to the guest range [va, va+len) when every byte is plain guest RAM (the window, or the 0x80000000
    // alias that folds onto it), else nullptr. No fault is reported: a kernel that gets nullptr declines.
    uint8_t* ptr(uint32_t va, uint32_t len) const;
    // The canonical window offset of [va, va+len) (the alias folded), for overlap checks; false as ptr() nullptr.
    bool canon(uint32_t va, uint32_t len, uint32_t& off) const;
    // 32-bit guest load at va (the range must have been checked with ptr()).
    uint32_t rd32(uint32_t va) const;
    // Reads a dword the kernel has not checked yet: false when it is not plain RAM.
    bool get32(uint32_t va, uint32_t& v) const;
    // Stack argument i (0-based) of a cdecl/stdcall call: esp+4+4i.
    bool arg(unsigned i, uint32_t& v) const { return get32(gpr[ESP] + 4 + 4 * i, v); }

    // Before the first guest-visible write: charges the guest time of the lifted path's `entries` function entries
    // (the lifted body and the lifted functions it calls each pass one RECOMP_ENTRY checkpoint), so the guest clock
    // and the scheduler's preemption points are the same with the kernel as without. Call it once, after the
    // decision to do the call and before writing.
    void charge(uint32_t entries);
    // Every guest range a kernel writes is announced first (the differential mode saves its old bytes, to undo the
    // kernel and run the lifted function on the same state). Cheap when not diffing.
    void will_write(uint32_t va, uint32_t len);

    // Declines the call: returns false, and counts `why` (a fixed string) for the statistics.
    bool no(const char* why);

    // Data names of the local annotation set (data.json), cached per name slot.
    static bool data(const char* name, uint32_t& va);

private:
    friend int run(Kernel, const char*, bool (*)(Call&), int*);
    bool diff_ = false;
    bool charged_ = false;
    uint32_t entries_ = 0;
    unsigned kernel_ = 0;
    void* journal_ = nullptr;
};

// The body of every hook: run `fn` for kernel k. `symbol` is the hooks.json symbol of the hooked function (the
// differential mode calls the lifted function through its wrapper). `reentry` is the hook's own re-entry flag.
// Returns what the hooks.json wrapper expects: 1 when the call is done, 0 to run the lifted body.
int run(Kernel k, const char* symbol, bool (*fn)(Call&), int* reentry);

// Prints the per-kernel counters to stdout when NGB_MV_STATS or NGB_MV_DIFF is set (hosts that leave with _Exit).
void report();

// Whether kernel k may run (build switch, NGB_MOVIE_KERNELS, NGB_MV_OFF). Read once.
bool enabled(Kernel k);

}  // namespace ngb::mv
