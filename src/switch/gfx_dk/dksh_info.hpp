// SPDX-License-Identifier: GPL-3.0-or-later
// What a DKSH file (uam output, deko3d's shader format) says about the one program in it, read without deko3d: the
// layout is deko3d's source/dksh.h (DkshHeader, then DkshProgramHeader), the same fields scripts/dksh_gate.py checks.
// Used by DkNvRenderer to size the queue's per-warp scratch memory (local memory) before any shader is loaded: a
// program that needs more scratch than its queue was created with reads and writes past the queue's scratch buffer
// on the GPU (deko3d does not check it at bind time). Host-tested (tests/pgraph/test_dksh_info.cpp).
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ngb::sw::dksh {

constexpr std::uint32_t kMagic = 0x48534B44;   // "DKSH"
// deko3d.h: DK_PER_WARP_SCRATCH_MEM_ALIGNMENT, and dkQueueMakerDefaults' perWarpScratchMemorySize (4 x the alignment).
constexpr std::uint32_t kScratchAlign = 0x200;
constexpr std::uint32_t kDefaultScratch = 4 * kScratchAlign;

struct Info {
    bool ok = false;
    std::uint32_t type = 0;           // DkshProgramType: 0 vertex, 1 fragment, ...
    std::uint32_t gprs = 0;
    std::uint32_t scratch = 0;        // per_warp_scratch_sz: local memory per warp, bytes
    std::uint32_t control_bytes = 0, code_bytes = 0;
};

// The header of `p` (`n` bytes). ok = false for anything deko3d's loader would not take as one well-formed program.
inline Info parse(const unsigned char* p, std::size_t n) {
    Info info;
    std::uint32_t h[6];   // magic, header_sz, control_sz, code_sz, programs_off, num_programs
    if (!p || n < sizeof h) return info;
    std::memcpy(h, p, sizeof h);
    const std::uint32_t control = h[2], code = h[3], programs_off = h[4], count = h[5];
    if (h[0] != kMagic || h[1] != sizeof h || count == 0) return info;
    if (control > n || code > n - control) return info;
    std::uint32_t prog[6];   // type, entrypoint, num_gprs, constbuf1_off, constbuf1_sz, per_warp_scratch_sz
    if (programs_off > control || control - programs_off < sizeof prog) return info;
    std::memcpy(prog, p + programs_off, sizeof prog);
    if (prog[0] > 5 || prog[2] == 0 || prog[2] > 255) return info;
    info.ok = true;
    info.type = prog[0];
    info.gprs = prog[2];
    info.scratch = prog[5];
    info.control_bytes = control;
    info.code_bytes = code;
    return info;
}

// DkQueueMaker::perWarpScratchMemorySize for programs that need up to `need` bytes per warp: never below deko3d's
// default, aligned as deko3d requires.
inline std::uint32_t queue_scratch(std::uint32_t need) {
    const std::uint64_t aligned = (static_cast<std::uint64_t>(need) + kScratchAlign - 1) / kScratchAlign * kScratchAlign;
    return static_cast<std::uint32_t>(std::max<std::uint64_t>(kDefaultScratch, std::min<std::uint64_t>(aligned, 0xFFFFFE00u)));
}

}  // namespace ngb::sw::dksh
