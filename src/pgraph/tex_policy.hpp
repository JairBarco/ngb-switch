// SPDX-License-Identifier: GPL-3.0-or-later
// Texture decisions every GPU backend makes the same way (VkNvRenderer, sw::DkNvRenderer): whether DXT textures may
// stay compressed (BC1-3, MEM-7 / ADR 0030 item j) and which bytes a texture level uploads. No graphics API type here;
// whether the device can sample BC formats at all is each backend's own question.
#pragma once
#include <algorithm>
#include <cstdlib>
#include <vector>

#include "../gfx/nv_renderer.hpp"

namespace ngb::pgraph::tex {

// NGB_PGRAPH_NO_BC (any value) keeps the CPU DXT decode (A/B on the harness and the console).
inline bool bc_allowed_from_env() { return std::getenv("NGB_PGRAPH_NO_BC") == nullptr; }

// The bytes of level `l` as uploaded: the BC blocks of a compressed texture, else its RGBA8 (or BGRA8) texels.
inline const std::vector<std::uint8_t>& level_data(const gfx::NvTexture& t, int l) {
    return t.bc ? t.blocks[static_cast<std::size_t>(l)] : t.level(l);
}

// NGB_PGRAPH_MOVIE=0 turns the movie-frame path off (Kelvin then hashes and decodes rewritten buffers as textures).
inline bool movie_allowed_from_env() {
    const char* e = std::getenv("NGB_PGRAPH_MOVIE");
    return !(e && e[0] == '0');
}

// NGB_PGRAPH_ANISO_TITLE=0 ignores the title's own per-texture max anisotropy (A/B).
inline bool aniso_title_from_env() {
    const char* e = std::getenv("NGB_PGRAPH_ANISO_TITLE");
    return !(e && e[0] == '0');
}
// Anisotropic filtering (F2): the preset's level where the game asked for mipmapped linear minification (linear min
// filter, several levels to choose from); UI, single-level and point-sampled textures keep the game's sampler
// (SETTINGS_GFX_MATRIX §2.2). The title's own per-texture max (NvTexStage::max_aniso > 1, a linear min filter) is
// honoured as on the NV2A: at least that much, the preset may raise it. Capped by the device limit. `max_lod`: the
// highest mip level the sampler may use (0: one level). `device_ok`: the device supports anisotropy at all.
inline int anisotropy(const gfx::NvTexStage& st, int max_lod, int preset, bool title, bool device_ok, float device_max) {
    if (!device_ok || !st.min_linear) return 1;
    int a = preset > 1 && st.mip >= 1 && max_lod > 0 ? preset : 1;
    if (title && st.max_aniso > 1) a = std::max(a, static_cast<int>(st.max_aniso));
    return std::max(1, std::min(a, static_cast<int>(device_max)));
}

// Bytes level `l` must hold: 4x4 blocks of 8 (BC1) or 16 (BC2, BC3) bytes, else 4 per texel.
inline std::size_t level_bytes(const gfx::NvTexture& t, int l) {
    const std::size_t w = static_cast<std::size_t>(t.level_w(l)), h = static_cast<std::size_t>(t.level_h(l));
    if (!t.bc) return w * h * 4;
    return (w + 3) / 4 * ((h + 3) / 4) * (t.bc == 1 ? 8u : 16u);
}

}  // namespace ngb::pgraph::tex
