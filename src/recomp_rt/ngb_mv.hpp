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
//   runtime  NGB_MOVIE_KERNELS=off forces the lifted path for the movie kernels; NGB_MV_OFF=colour,idct,... for some.
//            NGB_HOT_HOOKS=off does the same for the gameplay hot-function hooks (kHk*, ngb_hk.cpp); build switch
//            -DNGB_HOT_HOOKS=0.
//   G2       NGB_MV_DIFF=1: every call runs the kernel, undoes it, runs the lifted function, and compares the guest
//            memory each wrote and the registers (local differential, ADR 0037 G2). NGB_MV_DIFF_FULL=<n> also
//            compares all of guest RAM on the first 4 calls of each kernel and then every n-th call.
//   stats    NGB_MV_STATS=1 prints per-kernel counters at exit (always printed in diff mode).
#pragma once

#include <cstddef>
#include <cstdint>

extern "C" int32_t ngb_rt_entry_left;  // ngb_rt.h: the entry checkpoint countdown

namespace ngb::mv {

enum Kernel : unsigned {
    kColour = 0,
    kCoeffIntra,
    kCoeffInter,
    kIdct,
    kMcIntra,   // block reconstruction, intra (clamp table)
    kMcInter,   // block reconstruction, one prediction plus residual
    kMcBidir,   // block reconstruction, two predictions averaged plus residual
    kMcHalfHV,  // half-pel prediction in both directions
    kMcCopy,    // full-pel prediction (copy)
    kMcHalfH,   // half-pel prediction, horizontal
    kMcHalfV,   // half-pel prediction, vertical (two rows averaged)
    // Macroblock level (one call per macroblock; ngb_mv_mb.cpp): each does what the stages above do for a whole
    // macroblock, plus the player's own glue around them, and falls back to the lifted function (which then calls
    // the block-level hooks) when it declines.
    kMbIntra,       // six intra blocks: coefficients, then the IDCT stage (full IDCT or DC fill per block)
    kMbInter,       // the coded non-intra blocks: coefficients, then the IDCT stage
    kMbReconIntra,  // intra reconstruction with the macroblock's destinations
    kMbFwd,         // one-direction prediction (forward reference) and reconstruction
    kMbBwd,         // one-direction prediction (backward reference) and reconstruction
    kMbBidir,       // both predictions, averaged, and reconstruction
    // Gameplay hot functions (ngb_hk.cpp, docs/perf/FRAME_BUDGET.md): self-contained routines the profile names, same
    // contract and gates as the movie kernels. Switched as a group by NGB_HOT_HOOKS=off (and NGB_MV_OFF=hot).
    kHkFtol,  // the C runtime's float-to-integer helper (x87 top of stack to a 64-bit integer, truncated)
    kKernelCount
};

// Short names used by NGB_MV_OFF and the statistics; NGB_MV_OFF also takes the groups "coeff", "mc" and "mb".
const char* kernel_name(Kernel k);

class Call;

// The hooks' inline path (run below): set once the shared state is known, and only when neither the differential
// mode nor the statistics are on.
struct Fast {
    bool ready = false;
    bool on[kKernelCount] = {};
    uint8_t* base = nullptr;
    uint32_t window = 0, ram = 0;
    // The calling thread's eight general registers in the lifter's register block, in the order of Call::gpr; a
    // kernel reads and writes them in place (nullptr: the block is not laid out that way, or is per host thread).
    uint32_t* gpr = nullptr;
};
extern Fast g_fast;

// One hooked call: the guest's general registers at entry (eax ecx edx esp ebx esi edi ebp; esp points at the
// return address), the guest window, and the journal the differential mode keeps. A kernel changes gpr only after
// it has decided to do the call (after charge()); what it leaves there is what the guest sees on return.
class Call {
public:
    enum { EAX, ECX, EDX, ESP, EBX, ESI, EDI, EBP };
    uint32_t* gpr;

    // The inline path: registers in place.
    Call(unsigned kernel, uint32_t* regs)
        : gpr(regs), kernel_(kernel), base_(g_fast.base), window_(g_fast.window), ram_(g_fast.ram) {}

    // Host pointer to the guest range [va, va+len) when every byte is plain guest RAM (the window, or the 0x80000000
    // alias that folds onto it), else nullptr. No fault is reported: a kernel that gets nullptr declines.
    uint8_t* ptr(uint32_t va, uint32_t len) const {
        uint32_t off;
        return canon(va, len, off) ? base_ + off : nullptr;
    }
    // The canonical window offset of [va, va+len) (the alias folded), for overlap checks; false as ptr() nullptr.
    // The alias's first 0x60000 bytes (kernel image page and below) are not plain RAM for lifted code: refused.
    bool canon(uint32_t va, uint32_t len, uint32_t& off) const {
        const uint64_t end = uint64_t(va) + len;
        if (va >= 0x10000u && end <= window_) {
            off = va;
            return true;
        }
        if (va >= 0x80060000u && end <= 0x80000000ull + ram_) {
            off = va - 0x80000000u;
            return true;
        }
        return false;
    }
    // 32-bit guest load at va (the range must have been checked with ptr()).
    uint32_t rd32(uint32_t va) const {
        uint32_t v;
        __builtin_memcpy(&v, base_ + (va >= 0x80000000u ? va - 0x80000000u : va), 4);
        return v;
    }
    // Reads a dword the kernel has not checked yet: false when it is not plain RAM.
    bool get32(uint32_t va, uint32_t& v) const {
        const uint8_t* p = ptr(va, 4);
        if (!p) return false;
        __builtin_memcpy(&v, p, 4);
        return true;
    }
    // Stack argument i (0-based) of a cdecl/stdcall call: esp+4+4i.
    bool arg(unsigned i, uint32_t& v) const { return get32(gpr[ESP] + 4 + 4 * i, v); }

    // Before the first guest-visible write: charges the guest time of the lifted path's `entries` function entries
    // (the lifted body and the lifted functions it calls each pass one RECOMP_ENTRY checkpoint), so the guest clock
    // and the scheduler's preemption points are the same with the kernel as without. Call it once, after the
    // decision to do the call and before writing.
    void charge(uint32_t entries) {
        charged_ = true;
        entries_ += entries;
        if (diff_) return;  // the lifted run that follows charges them
        if (__builtin_expect(ngb_rt_entry_left > int32_t(entries), 1)) ngb_rt_entry_left -= int32_t(entries);
        else charge_slow(entries);
    }
    // Every guest range a kernel writes is announced first (the differential mode saves its old bytes, to undo the
    // kernel and run the lifted function on the same state). Cheap when not diffing.
    void will_write(uint32_t va, uint32_t len) {
        if (journal_) save(va, len);
    }

    // Declines the call: returns false, and counts `why` (a fixed string) for the statistics.
    bool no(const char* why);

    // Data names of the local annotation set (data.json). Look them up once (the binding does not change while
    // the game runs) and keep the result.
    static bool data(const char* name, uint32_t& va);

private:
    friend int run_slow(Kernel, const char*, bool (*)(Call&), int*);
    Call() : gpr(own_) {}
    uint32_t own_[8] = {};
    bool diff_ = false;
    bool charged_ = false;
    uint32_t entries_ = 0;
    unsigned kernel_ = 0;
    uint8_t* base_ = nullptr;
    uint32_t window_ = 0, ram_ = 0;
    void save(uint32_t va, uint32_t len);
    void charge_slow(uint32_t entries);
    void* journal_ = nullptr;
};

// The body of every hook: run `Fn` for kernel k. `symbol` is the hooks.json symbol of the hooked function (the
// differential mode calls the lifted function through its wrapper). `reentry` is the hook's own re-entry flag.
// Returns what the hooks.json wrapper expects: 1 when the call is done, 0 to run the lifted body.
// The common case is inline (one flag test, the kernel inlined, the registers in place, nothing copied or
// counted); the first call, the differential mode and the statistics take run_slow.
int run_slow(Kernel k, const char* symbol, bool (*fn)(Call&), int* reentry);
template <bool (*Fn)(Call&)>
inline int run(Kernel k, const char* symbol, int* reentry) {
    if (__builtin_expect(g_fast.ready, 1)) {
        if (!g_fast.on[k]) return 0;
        Call c(k, g_fast.gpr);
        return Fn(c) ? 1 : 0;
    }
    return run_slow(k, symbol, Fn, reentry);
}

// Prints the per-kernel counters to stdout when NGB_MV_STATS or NGB_MV_DIFF is set (hosts that leave with _Exit).
void report();

// Whether kernel k may run (build switch, NGB_MOVIE_KERNELS, NGB_MV_OFF). Read once.
bool enabled(Kernel k);

// The guest address of a hooked function by its hooks.json symbol (0 when the local annotation set has no such
// hook). The macroblock kernels use it to recognise the player's function pointers. Looked up once per symbol.
uint32_t hook_va(const char* symbol);

}  // namespace ngb::mv
