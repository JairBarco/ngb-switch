// SPDX-License-Identifier: GPL-3.0-or-later
// Texture decisions every GPU backend makes the same way (VkNvRenderer, sw::DkNvRenderer): whether DXT textures may
// stay compressed (BC1-3, MEM-7 / ADR 0030 item j) and which bytes a texture level uploads. No graphics API type here;
// whether the device can sample BC formats at all is each backend's own question.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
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

// Texture cache eviction (MEM-7, rc9/rc11 texture pressure), one policy for every backend. An entry used in this or the
// previous frame never goes. Over the budget (`need` more bytes must fit under it), entries go dead first (Kelvin
// replaced their decoded texture: the guest wrote new texels at that address, so these bytes come back only if the old
// texels do), then least recently used, hash order breaking ties. At a flip (`need` 0) also any entry idle for
// kEvictIdleFrames, and a dead one idle for kEvictDeadIdleFrames, under the budget too (so the cache holds about the
// live set, not the budget's worth of overwritten texels: rc9 fight). Which entries stay never changes a frame: an
// evicted texture drawn again is uploaded again from the same texels. NGB_PGRAPH_TEX_EVICT=lru: plain LRU (A/B).
constexpr std::uint64_t kEvictIdleFrames = 1800, kEvictDeadIdleFrames = 30;
inline bool evict_lru_only_from_env() {
    const char* e = std::getenv("NGB_PGRAPH_TEX_EVICT");
    return e && !std::strcmp(e, "lru");
}
struct EvictParams {
    std::uint64_t now = 0;      // frames presented (the backend's flip count)
    std::uint64_t budget = 0;   // bytes
    std::uint64_t need = 0;     // bytes a new texture needs; 0 at a flip
    bool lru_only = false;
};
struct EvictUse {   // what the policy reads of an entry
    std::uint64_t last_use = 0;   // flip count when last drawn
    std::uint64_t bytes = 0;      // its device bytes
    bool dead = false;            // its decoded texture is gone
};
// Evicts from `m` (keyed by NvTexture::hash) with `bytes` the cache's total, lowered by each evicted entry. `use(v)`
// gives an entry's EvictUse; `drop(it, dead)` retires and erases the entry at `it` (it must not touch other entries).
template <class Map, class Use, class Drop>
void evict(Map& m, std::uint64_t& bytes, const EvictParams& p, Use use, Drop drop) {
    const std::uint64_t limit = p.need >= p.budget ? 0 : p.budget - p.need;
    struct Cand {
        bool live;   // sort key: dead entries first (always true for lru_only)
        std::uint64_t last_use, hash;
        bool dead;
        bool operator<(const Cand& o) const {
            return live != o.live ? !live : last_use != o.last_use ? last_use < o.last_use : hash < o.hash;
        }
    };
    // At a flip: idle long enough to go even under the budget.
    auto idle = [&](std::uint64_t last_use, bool dead) {
        return p.need == 0 &&
               (last_use + kEvictIdleFrames <= p.now || (dead && !p.lru_only && last_use + kEvictDeadIdleFrames <= p.now));
    };
    std::vector<Cand> tc;
    for (const auto& t : m) {
        const EvictUse u = use(t.second);
        if (u.last_use + 2 > p.now) continue;
        if (bytes <= limit && !idle(u.last_use, u.dead)) continue;
        tc.push_back(Cand{p.lru_only || !u.dead, u.last_use, t.first, u.dead});
    }
    if (tc.empty()) return;
    std::sort(tc.begin(), tc.end());
    for (const auto& c : tc) {
        auto it = m.find(c.hash);
        if (it == m.end()) continue;
        const EvictUse u = use(it->second);
        if (bytes <= limit && !idle(u.last_use, c.dead)) {
            if (p.need != 0) break;
            continue;
        }
        bytes -= std::min(bytes, u.bytes);
        drop(it, c.dead);
    }
}

}  // namespace ngb::pgraph::tex
