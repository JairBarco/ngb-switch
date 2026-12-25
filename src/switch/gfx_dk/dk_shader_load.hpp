// SPDX-License-Identifier: GPL-3.0-or-later
// Loads one DKSH program (uam output) into a code memory block: its code at the next aligned offset, its control
// section read in place (the caller keeps `dksh` alive). Refuses a malformed file, one that does not fit, and one that
// needs more per-warp scratch than `max_scratch` (the queue that runs it was made with that much). Shared by the
// renderer and the compositor (dk_renderer.cpp, dk_present.cpp).
#pragma once
#include <deko3d.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "dksh_info.hpp"

namespace ngb::sw {

inline bool dk_load_shader(DkMemBlock code, std::uint32_t capacity, std::uint32_t* used, const unsigned char* dksh, std::size_t size,
                           std::uint32_t max_scratch, DkShader* out) {
    const dksh::Info h = dksh::parse(dksh, size);
    if (!h.ok || h.scratch > max_scratch) return false;
    const std::uint32_t off = (*used + DK_SHADER_CODE_ALIGNMENT - 1) & ~(DK_SHADER_CODE_ALIGNMENT - 1);
    if (off + h.code_bytes + DK_SHADER_CODE_UNUSABLE_SIZE > capacity) return false;
    std::memcpy(static_cast<std::uint8_t*>(dkMemBlockGetCpuAddr(code)) + off, dksh + h.control_bytes, h.code_bytes);
    *used = off + h.code_bytes;
    DkShaderMaker sm;
    dkShaderMakerDefaults(&sm, code, off);
    sm.control = dksh;   // the control section is the file's first control_sz bytes (header included)
    sm.programId = 0;
    dkShaderInitialize(out, &sm);
    return dkShaderIsValid(out);
}

}  // namespace ngb::sw
