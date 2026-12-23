// SPDX-License-Identifier: GPL-3.0-or-later
// Frame capture (RENDERER.md "Frame capture"): one frame of the title's NV2A work, recorded on the device for an
// offline replay (Settings > Lab "Capture next frame"; the harness's --capture-frame). A capture holds
//   - the Kelvin state at the frame's start, as methods (Kelvin::capture_state),
//   - the frame's methods, up to and including its flip,
//   - the NV2A instance memory (RAMIN: the DMA objects) and guest RAM, read at the frame's flip.
// Captures contain game data (textures, vertices). They stay on the device's SD card and the developer's machine:
// never commit, attach, upload or publish one, and never use one in CI or tests (tests build synthetic captures).
//
// File (.ngbcap, little-endian): "NGBCAP01", then sections {u32 tag, u64 size, size bytes} in any order:
//   META  free text (build, flip number, settings; no paths, no keys)
//   PRE0  preamble: n x {u32 method, u32 param} (class 0x97)
//   MTHD  methods: n x {u32 class, u32 method, u32 param}
//   RAMI  RAMIN bytes
//   RAM0  guest RAM bytes from physical address 0
// Unknown sections are skipped. The device writes the file through zstd (<name>.ngbcap.zst, `zstd -d` restores it).
#pragma once
#include "kelvin.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace ngb::gfx {

struct NvCaptureMethod {
    std::uint32_t cls = 0x97, method = 0, param = 0;
};

struct NvCapture {
    std::string meta;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> preamble;
    std::vector<NvCaptureMethod> methods;
    std::vector<std::uint8_t> ramin;
    std::vector<std::uint8_t> ram;
};

// Serialises / parses the file format above. nv_capture_read: false (and *err) on a bad magic or a truncated or
// malformed section.
void nv_capture_write(const NvCapture& c, std::vector<std::uint8_t>* out);
// Everything up to and including the RAM section's header (c.ram is not read): a writer streams `ram_size` bytes of
// guest RAM after it without holding a copy (the device's capture, src/pgraph/frame_capture.cpp).
void nv_capture_write_prefix(const NvCapture& c, std::uint64_t ram_size, std::vector<std::uint8_t>* out);
bool nv_capture_read(const std::uint8_t* p, std::size_t n, NvCapture* out, std::string* err);

// Guest memory of a capture: a DMA object is resolved from the captured RAMIN as Nv2a::dma_object does (word 0 flags,
// adjust in bits 20-31; word 1 limit; word 2 frame), then read from the captured RAM. Out of range: nullptr.
class NvCaptureMemory final : public NvMemory {
public:
    explicit NvCaptureMemory(const NvCapture& c) : c_(&c) {}
    const std::uint8_t* map(std::uint32_t inst, std::uint32_t offset, std::uint32_t len) override;

private:
    const NvCapture* c_;
};

// Replays a capture on `r`: a fresh Kelvin takes the preamble, then the frame's methods `passes` times (a second pass
// gives effects that read the previous frame's targets something drawn in this replay instead of the guest RAM's
// bytes). Every flip calls `present`. Returns the flips seen; *stats gets the last Kelvin's counters.
std::uint64_t nv_capture_replay(const NvCapture& c, NvRenderer& r, int passes, Kelvin::ShadowPolicy shadows,
                                const std::function<void(const NvSurface&)>& present, KelvinStats* stats = nullptr);

}  // namespace ngb::gfx
