// SPDX-License-Identifier: GPL-3.0-or-later
// Raw-attribute draws on the GPU (gfx::NvFfDraw / gfx::NvVpDraw, ADR 0028 and its amendment 4), the part every backend
// decides the same way: which guest byte ranges to copy into the vertex ring and where each lands, the per-draw
// attribute block the FF and VP shaders read (pgraph_attr.glsl, binding 6), whether the triangle list needs indices,
// when a state or program block can be reused instead of written again, and the NGB_PGRAPH_GPU_VP switch. The backends
// (VkNvRenderer, sw::DkNvRenderer) only copy bytes and bind buffers. No graphics API type here.
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "../gfx/nv_renderer.hpp"
#include "../gfx/vtx_index.hpp"

namespace ngb::pgraph::raw {

// GPU vertex programs by default (on since the GFX-12 host gates, ADR 0028 amendment 4); NGB_PGRAPH_GPU_VP=0|1
// (host harness and console ngb-env.txt) overrides it.
constexpr bool kDefaultGpuVp = true;
inline bool gpu_vp_from_env(bool current) {
    const char* e = std::getenv("NGB_PGRAPH_GPU_VP");
    return e ? e[0] != '0' : current;
}

// GPU fixed-function transform unless NGB_PGRAPH_CPU_FF is set (ADR 0028 A/B; any value keeps it on the CPU).
inline bool gpu_ff_from_env(bool current) { return std::getenv("NGB_PGRAPH_CPU_FF") ? false : current; }

constexpr std::size_t kFfStateBytes = gfx::kNvFfStateWords * 4, kDrawBytes = gfx::kNvFfDrawWords * 4;
constexpr std::size_t kVpProgBytes = gfx::kNvVpProgramWords * 4, kVpStateBytes = gfx::kNvVpStateWords * 4;
constexpr std::size_t kVpHeaderBytes = gfx::kNvVpHeaderWords * 4;
// Slack after the copied ranges: the shader's unaligned reads touch the word after an attribute.
constexpr std::size_t kSlack = 8;
// Attribute ranges that start within this many bytes of the previous range's end are copied as one.
constexpr std::uintptr_t kMergeGap = 256;

// The attribute streams of a draw, merged where they overlap or nearly touch (interleaved vertex buffers): each range
// is copied into the vertex ring once. of[i] = the range attribute i is in (attributes with data only).
struct Range {
    std::uintptr_t lo = 0, hi = 0;
    std::size_t len() const { return hi - lo; }
};
struct Ranges {
    int n = 0;
    std::array<Range, 16> r{};
    std::array<int, 16> of{};
};
inline bool has_array(const gfx::NvFfAttr& a) { return a.count && a.data; }

inline Ranges ranges(const std::array<gfx::NvFfAttr, 16>& attr) {
    int order[16], n = 0;
    for (int i = 0; i < 16; ++i)
        if (has_array(attr[static_cast<std::size_t>(i)])) order[n++] = i;
    std::sort(order, order + n, [&](int a, int b) {
        return reinterpret_cast<std::uintptr_t>(attr[static_cast<std::size_t>(a)].data) <
               reinterpret_cast<std::uintptr_t>(attr[static_cast<std::size_t>(b)].data);
    });
    Ranges out;
    for (int k = 0; k < n; ++k) {
        const gfx::NvFfAttr& a = attr[static_cast<std::size_t>(order[k])];
        const std::uintptr_t lo = reinterpret_cast<std::uintptr_t>(a.data), hi = lo + a.bytes;
        Range* last = out.n ? &out.r[static_cast<std::size_t>(out.n - 1)] : nullptr;
        if (last && lo <= last->hi + kMergeGap) {
            last->hi = std::max(last->hi, hi);
        } else {
            out.r[static_cast<std::size_t>(out.n)] = Range{lo, hi};
            ++out.n;
        }
        out.of[static_cast<std::size_t>(order[k])] = out.n - 1;
    }
    return out;
}

// Ring bytes the copies need at most (each range may be shifted by up to its address alignment, plus the slack).
inline std::size_t copy_bytes(const Ranges& rs) {
    std::size_t b = kSlack;
    for (int i = 0; i < rs.n; ++i) b += rs.r[static_cast<std::size_t>(i)].len() + kSlack;
    return b;
}
// Where a range goes after `used` bytes of a ring: the next word plus the range's own address alignment, so aligned
// attributes stay aligned for the shader's word reads.
inline std::size_t place(std::size_t used, const Range& r) { return (used + 3) / 4 * 4 + (r.lo & 3); }

// The per-draw attribute block (binding 6): per attribute i, word 2i = byte offset of vertex 0 from the start of the
// buffer the shader reads (`rbase[k]`: where range k landed), word 2i + 1 = stride | type << 16 | count << 24.
inline void layout(const std::array<gfx::NvFfAttr, 16>& attr, const Ranges& rs, const std::uint64_t* rbase,
                   std::uint32_t out[gfx::kNvFfDrawWords]) {
    std::memset(out, 0, kDrawBytes);
    for (int i = 0; i < 16; ++i) {
        const gfx::NvFfAttr& a = attr[static_cast<std::size_t>(i)];
        if (!has_array(a)) continue;
        const int ri = rs.of[static_cast<std::size_t>(i)];
        const Range& r = rs.r[static_cast<std::size_t>(ri)];
        out[2 * i] = static_cast<std::uint32_t>(rbase[ri] + (reinterpret_cast<std::uintptr_t>(a.data) - r.lo));
        out[2 * i + 1] = (a.stride & 0xFFFFu) | std::uint32_t(a.type) << 16 | std::uint32_t(a.count) << 24;
    }
}

// A sequential triangle list (vertex k = position k) needs no indices: a plain draw names the same vertices in the
// same order. `ring_list`: the producer already wrote the list into the upload ring.
inline bool sequential(const gfx::NvIndexGen* gen, bool ring_list) {
    return gen && !ring_list && !gen->gidx && gen->prim == gfx::vtx::kTriangles;
}

// The FF state block, the VP program block and the VP state block last written into the current ring: a draw whose
// block equals it binds the copy already there. forget() when the ring the copies live in is reset or switched.
class BlockMemo {
public:
    void forget() { ff_ok_ = prog_ok_ = state_ok_ = false; }

    bool ff_same(const gfx::NvFfDraw& d) const {
        return ff_ok_ && std::memcmp(ff_.data(), d.state.data(), kFfStateBytes) == 0;
    }
    void ff_written(const gfx::NvFfDraw& d) {
        ff_ = d.state;
        ff_ok_ = true;
    }
    // Keyed by the program hash when Kelvin gives one, else by the words.
    bool program_same(const gfx::NvVpDraw& d) const {
        return prog_ok_ && (d.program_hash ? d.program_hash == prog_hash_ : std::memcmp(prog_.data(), d.program, kVpProgBytes) == 0);
    }
    void program_written(const gfx::NvVpDraw& d) {
        std::memcpy(prog_.data(), d.program, kVpProgBytes);
        prog_hash_ = d.program_hash;
        prog_ok_ = true;
    }
    // Keyed by the constant generation and the header words when Kelvin gives a generation, else by the whole block.
    bool state_same(const gfx::NvVpDraw& d) const {
        if (!state_ok_) return false;
        return d.const_gen ? d.const_gen == state_gen_ && std::memcmp(state_.data(), d.state.data(), kVpHeaderBytes) == 0
                           : std::memcmp(state_.data(), d.state.data(), kVpStateBytes) == 0;
    }
    void state_written(const gfx::NvVpDraw& d) {
        state_ = d.state;
        state_gen_ = d.const_gen;
        state_ok_ = true;
    }

private:
    bool ff_ok_ = false, prog_ok_ = false, state_ok_ = false;
    std::array<std::uint32_t, gfx::kNvFfStateWords> ff_{};
    std::array<std::uint32_t, gfx::kNvVpProgramWords> prog_{};
    std::array<std::uint32_t, gfx::kNvVpStateWords> state_{};
    std::uint64_t prog_hash_ = 0, state_gen_ = 0;
};

}  // namespace ngb::pgraph::raw
