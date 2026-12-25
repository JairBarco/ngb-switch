// SPDX-License-Identifier: GPL-3.0-or-later
#include "selftest.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace ngb::platform::selftest {

std::vector<ModeSpec> default_modes() {
    // Every mode runs the title's own tick per frame (game speed "measure": counted, never changed; no auto catch-up
    // and no backoff) on the sync pusher, so a checkpoint flip is the same guest frame from run to run and mode to mode.
    const std::vector<std::pair<std::string, std::string>> det = {{"NGB_GAME_SPEED", "measure"}, {"NGB_PUSHER", "sync"}};
    auto with = [&det](std::vector<std::pair<std::string, std::string>> extra) {
        std::vector<std::pair<std::string, std::string>> env = det;
        env.insert(env.end(), extra.begin(), extra.end());
        return env;
    };
    return {
        {"M0", "deko3d", with({{"NGB_GFX_DEKO3D_FAIL", "1"}})},   // forced fail: the Vulkan fallback must take over
        {"M1", "vulkan", with({})},                              // the reference route
        {"M2", "deko3d", with({{"NGB_PGRAPH_GPU_VP", "0"}})},     // CPU transform (slices S1, S2)
        {"M3", "deko3d", with({})},                              // GPU vertex programs and fixed function, BC, pack (S3)
        {"M4", "deko3d", with({{"NGB_PGRAPH_SHADOWS", "map"}, {"NGB_PGRAPH_BUMPMAP", "1"}})},   // shadows, bump (S4)
        {"M5", "deko3d", with({{"NGB_SELFTEST_PERF", "1"}})},     // perf mode (S5)
    };
}

namespace {

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else if (c != ' ') {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

bool to_i64(const char* s, std::int64_t* out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    const long long v = std::strtoll(s, &end, 10);
    if (*end || v < 0) return false;
    *out = v;
    return true;
}

}  // namespace

Config config_from(const std::function<const char*(const char*)>& get) {
    Config c;
    const char* on = get("NGB_SELFTEST");
    c.enabled = on && std::strcmp(on, "1") == 0;
    if (!c.enabled) return c;
    if (const char* m = get("NGB_SELFTEST_MODES")) c.modes = split(m, ',');
    if (c.modes.empty()) c.modes = {"M0", "M1", "M2", "M3"};   // M4 (shadows, bump) and M5 (perf) wait for their slices
    if (const char* f = get("NGB_SELFTEST_FLIPS")) {
        for (const std::string& t : split(f, ',')) {
            std::int64_t v = 0;
            if (!to_i64(t.c_str(), &v) || v == 0 || (!c.checkpoints.empty() && std::uint64_t(v) <= c.checkpoints.back())) {
                c.error = "NGB_SELFTEST_FLIPS: ascending positive flip counts expected";
                c.checkpoints.clear();
                break;
            }
            c.checkpoints.push_back(std::uint64_t(v));
        }
    }
    std::int64_t v = 0;
    if (const char* w = get("NGB_SELFTEST_WATCHDOG_MS")) {
        if (to_i64(w, &v) && v >= 1000) c.watchdog_ms = v;
        else c.error = "NGB_SELFTEST_WATCHDOG_MS: at least 1000 expected";
    }
    if (const char* w = get("NGB_SELFTEST_MODE_MS")) {
        if (to_i64(w, &v) && v >= 1000) c.mode_ms = v;
        else c.error = "NGB_SELFTEST_MODE_MS: at least 1000 expected";
    }
    return c;
}

std::string ChainState::serialize() const {
    std::string s = "ngb-selftest 1\nnext=" + std::to_string(next) + "\n";
    for (const auto& r : results) s += r.first + "=" + r.second + "\n";
    return s;
}

bool ChainState::parse(const std::string& text, ChainState* out) {
    std::istringstream in(text);
    std::string line;
    if (!std::getline(in, line) || line != "ngb-selftest 1") return false;
    ChainState st;
    bool have_next = false;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) return false;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "next") {
            std::int64_t n = 0;
            if (!to_i64(v.c_str(), &n)) return false;
            st.next = static_cast<std::size_t>(n);
            have_next = true;
        } else {
            st.results.emplace_back(k, v);
        }
    }
    if (!have_next) return false;
    *out = st;
    return true;
}

int next_mode(const Config& cfg, const std::vector<ModeSpec>& modes, const SelfTestHost& host, ChainState* state) {
    if (!cfg.enabled) return -1;
    while (state->next < cfg.modes.size()) {
        const std::string& id = cfg.modes[state->next];
        auto it = std::find_if(modes.begin(), modes.end(), [&](const ModeSpec& m) { return m.id == id; });
        if (it == modes.end()) {
            state->results.emplace_back(id, "skipped:unknown");
        } else if (!host.mode_available(*it)) {
            state->results.emplace_back(id, "skipped:not-built");
        } else {
            return static_cast<int>(it - modes.begin());
        }
        ++state->next;
    }
    return -1;
}

bool Checkpoints::due(std::uint64_t flip) {
    if (at_ >= flips_.size() || flip < flips_[at_]) return false;
    while (at_ < flips_.size() && flips_[at_] <= flip) ++at_;   // flips skipped past several: one report
    return true;
}

TileStats tile_stats(const std::uint8_t* rgba, int w, int h, int tile) {
    TileStats s;
    if (!rgba || w <= 0 || h <= 0 || tile <= 0) return s;
    s.w = w, s.h = h, s.tile = tile;
    s.tiles_x = (w + tile - 1) / tile, s.tiles_y = (h + tile - 1) / tile;
    const std::size_t nt = static_cast<std::size_t>(s.tiles_x) * s.tiles_y;
    std::vector<std::uint64_t> sum(nt, 0), sq(nt, 0), cnt(nt, 0);
    std::uint64_t thumb[64] = {}, thumb_n[64] = {};
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = rgba + (static_cast<std::size_t>(y) * w + x) * 4;
            const std::uint32_t l = (77u * p[0] + 150u * p[1] + 29u * p[2]) >> 8;   // BT.601 luma, integer
            const std::size_t t = static_cast<std::size_t>(y / tile) * s.tiles_x + x / tile;
            sum[t] += l, sq[t] += l * l, ++cnt[t];
            const int k = (y * 8 / h) * 8 + x * 8 / w;
            thumb[k] += l, ++thumb_n[k];
        }
    s.mean.resize(nt);
    s.var.resize(nt);
    for (std::size_t t = 0; t < nt; ++t) {
        const double m = double(sum[t]) / double(cnt[t]);
        s.mean[t] = static_cast<std::uint8_t>(m + 0.5);
        s.var[t] = static_cast<std::uint16_t>(std::min(65535.0, double(sq[t]) / double(cnt[t]) - m * m + 0.5));
    }
    std::uint64_t total = 0;
    for (int k = 0; k < 64; ++k) {
        if (thumb_n[k]) thumb[k] /= thumb_n[k];
        total += thumb[k];
    }
    const std::uint64_t avg = total / 64;
    for (int k = 0; k < 64; ++k)
        if (thumb[k] > avg) s.ahash |= 1ull << k;
    return s;
}

std::string selftest_line(const std::string& mode, std::uint64_t flip, const TileStats& s) {
    std::uint64_t h = 0xcbf29ce484222325ull;   // FNV-1a over the means
    for (std::uint8_t m : s.mean) h = (h ^ m) * 0x100000001b3ull;
    char t[256];
    std::snprintf(t, sizeof t, "SELFTEST mode=%s flip=%llu size=%dx%d tiles=%dx%d ahash=%016llx means=%016llx", mode.c_str(),
                  static_cast<unsigned long long>(flip), s.w, s.h, s.tiles_x, s.tiles_y, static_cast<unsigned long long>(s.ahash),
                  static_cast<unsigned long long>(h));
    return t;
}

std::string tiles_line(const std::string& mode, std::uint64_t flip, const TileStats& s) {
    std::string out = "SELFTEST_TILES mode=" + mode + " flip=" + std::to_string(flip) + " tile=" + std::to_string(s.tile) +
                      " tiles=" + std::to_string(s.tiles_x) + "x" + std::to_string(s.tiles_y) + " means=";
    out.reserve(out.size() + 4 * s.mean.size());
    for (std::size_t i = 0; i < s.mean.size(); ++i) {
        if (i) out += ',';
        out += std::to_string(s.mean[i]);
    }
    return out;
}

TileCompare compare_tiles(const TileStats& a, const TileStats& b, int mean_tol) {
    TileCompare c;
    if (a.w != b.w || a.h != b.h || a.tile != b.tile || a.mean.size() != b.mean.size() || a.mean.empty()) return c;
    c.size_mismatch = false;
    std::size_t over = 0;
    for (std::size_t i = 0; i < a.mean.size(); ++i)
        if (std::abs(int(a.mean[i]) - int(b.mean[i])) > mean_tol) ++over;
    c.tiles_over = double(over) / double(a.mean.size());
    c.hash_distance = __builtin_popcountll(a.ahash ^ b.ahash);
    return c;
}

}  // namespace ngb::platform::selftest
