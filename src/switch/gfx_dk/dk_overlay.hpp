// SPDX-License-Identifier: GPL-3.0-or-later
// The overlay draw list on deko3d's GPU (RC13 plan C(d)): the quads src/present/overlay_draw.hpp builds over its glyph
// atlas, drawn with overlay.vert / overlay.frag (the Vulkan compositor's shaders, through uam) and the Vulkan
// compositor's blend (straight alpha: colour SrcAlpha / InvSrcAlpha, alpha One / InvSrcAlpha). This is the deko3d half
// only: which cells and vertices to draw is overlay_draw's job; when and onto which image is the compositor's
// (dk_present.cpp). Host-tested on the deko3d stand-in (tests/pgraph/test_dk_shim.cpp) against overlay::render.
#pragma once
#include <deko3d.h>

#include <cstdint>
#include <string>
#include <vector>

#include "../../overlay/drawlist.hpp"
#include "../../present/overlay_draw.hpp"

namespace ngb::sw {

class DkOverlayPass {
public:
    static constexpr int kSlots = 2;   // frame slots: a slot's buffers are rewritten only after its previous frame completed

    explicit DkOverlayPass(DkDevice dev) : dev_(dev) {}
    ~DkOverlayPass() { close(); }
    DkOverlayPass(const DkOverlayPass&) = delete;
    DkOverlayPass& operator=(const DkOverlayPass&) = delete;

    // Shaders, the atlas image and its descriptors. False (error() says why) when deko3d refuses any of them.
    bool open();
    // Frees everything; the caller's queue no longer runs anything recorded by record().
    void close();
    bool is_open() const { return open_; }
    const std::string& error() const { return err_; }

    // Records into `cmd`, for frame slot `slot` (its previous frame completed), the quads of `dl` over `dst` (w x h, RGBA8,
    // render usage). Uploads the glyph cells the draw list needs first. Binds its own render target, viewport, scissor,
    // state, shaders and descriptor sets; the caller binds what it needs again afterwards. False on a memory failure
    // (nothing drawn).
    bool record(DkCmdBuf cmd, int slot, const DkImage* dst, int w, int h, const overlay::DrawList& dl);

    std::uint64_t quads() const { return quads_; }
    std::uint64_t glyph_uploads() const { return glyph_uploads_; }

private:
    struct Block {
        DkMemBlock mem = nullptr;
        std::uint32_t size = 0;
    };
    // `b` holds at least `bytes` (CPU-visible): a bigger block replaces it (its slot's previous frame completed).
    bool reserve(Block* b, std::uint32_t bytes);

    DkDevice dev_;
    bool open_ = false, first_ = true;
    std::string err_;
    DkMemBlock code_ = nullptr, desc_ = nullptr, atlas_mem_ = nullptr;
    std::uint32_t code_used_ = 0;
    DkShader vs_{}, fs_{};
    DkImage atlas_{};
    Block staging_[kSlots], vtx_[kSlots], ubo_[kSlots];
    present::OverlayBatch batch_;
    std::vector<present::OverlayVertex> verts_;
    std::vector<std::uint32_t> uploads_;
    std::uint64_t quads_ = 0, glyph_uploads_ = 0;
};

}  // namespace ngb::sw
