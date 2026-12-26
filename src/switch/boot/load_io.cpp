// SPDX-License-Identifier: GPL-3.0-or-later
#include "load_io.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ngb::loadio {

namespace {
struct Key {
    const char* name;
    double Counters::*field;
};
constexpr Key kKeys[] = {
    {"opens", &Counters::opens},           {"open_ms", &Counters::open_ms},
    {"max_open_ms", &Counters::max_open_ms}, {"open_resolve_ms", &Counters::resolve_ms},
    {"open_stat_ms", &Counters::stat_ms},  {"open_vfs_ms", &Counters::vfs_ms},
    {"open_lists", &Counters::lists},      {"open_list_ms", &Counters::list_ms},
    {"open_fails", &Counters::fails},      {"open_fail_ms", &Counters::fail_ms},
    {"open_wr", &Counters::writable},      {"open_wr_ms", &Counters::writable_ms},
    {"query_dirs", &Counters::query_dirs}, {"query_dir_ms", &Counters::query_dir_ms},
    {"query_infos", &Counters::query_infos}, {"query_info_ms", &Counters::query_info_ms},
    {"query_attrs", &Counters::query_attrs}, {"query_attr_ms", &Counters::query_attr_ms},
    {"reads", &Counters::reads},           {"bytes", &Counters::bytes},
    {"blocked_ms", &Counters::blocked_ms}, {"zp_reads", &Counters::zp_reads},
    {"zp_decode_ms", &Counters::zp_decode_ms}, {"zp_read_ms", &Counters::zp_read_ms},
    {"zp_hdr_reads", &Counters::zp_hdr_reads}, {"zp_hdr_ms", &Counters::zp_hdr_ms},
    {"zp_live_hits", &Counters::zp_live_hits}, {"scene_switches", &Counters::scene_switches},
};

double dv(double now, double before) { return now > before ? now - before : 0.0; }   // a counter that went back counts 0

void add_delta(Counters& sum, const Counters& now, const Counters& before) {
    for (const Key& k : kKeys) {
        if (std::strcmp(k.name, "max_open_ms") == 0) continue;
        sum.*(k.field) += dv(now.*(k.field), before.*(k.field));
    }
    if (now.max_open_ms > sum.max_open_ms) sum.max_open_ms = now.max_open_ms;
}
}  // namespace

Counters parse_io_summary(const std::string& io) {
    Counters c;
    std::size_t i = 0;
    while (i < io.size()) {
        while (i < io.size() && io[i] == ' ') ++i;
        std::size_t e = i;
        while (e < io.size() && io[e] != ' ') ++e;
        const std::string tok = io.substr(i, e - i);
        i = e;
        const std::size_t eq = tok.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = tok.substr(0, eq);
        for (const Key& k : kKeys)
            if (key == k.name) {
                c.*(k.field) = std::strtod(tok.c_str() + eq + 1, nullptr);
                break;
            }
    }
    return c;
}

bool enabled_from_env(const char* v) { return !(v && v[0] == '0' && v[1] == '\0'); }

std::string Scenes::format(const Scene& s, bool closed) {
    const Counters& d = s.d;
    const double other = d.open_ms - d.resolve_ms - d.stat_ms - d.vfs_ms;   // kshim: guest-visible overhead around the parts
    char b[1100];
    std::snprintf(b, sizeof b,
                  "LOAD_IO scene=%d stage=%s t_ms=%llu..%llu closed=%d opens=%.0f open_ms=%.1f max_open_ms=%s%.2f "
                  "resolve_ms=%.1f stat_ms=%.1f vfs_ms=%.1f kshim_ms=%.1f lists=%.0f list_ms=%.1f fails=%.0f fail_ms=%.1f "
                  "wr=%.0f wr_ms=%.1f qdir=%.0f/%.1f qinfo=%.0f/%.1f qattr=%.0f/%.1f reads=%.0f mb=%.1f blocked_ms=%.1f "
                  "zp_reads=%.0f zp_decode_ms=%.1f zp_read_ms=%.1f zp_hdr=%.0f/%.1f zp_live=%.0f zp_scene_switches=%.0f",
                  s.id, s.stage.c_str(), (unsigned long long)s.t_start_ms, (unsigned long long)s.t_end_ms, closed ? 1 : 0,
                  d.opens, d.open_ms, s.max_rose ? "" : "<=", d.max_open_ms, d.resolve_ms, d.stat_ms, d.vfs_ms,
                  other > 0 ? other : 0.0, d.lists, d.list_ms, d.fails, d.fail_ms, d.writable, d.writable_ms, d.query_dirs,
                  d.query_dir_ms, d.query_infos, d.query_info_ms, d.query_attrs, d.query_attr_ms, d.reads, d.bytes / 1048576.0,
                  d.blocked_ms, d.zp_reads, d.zp_decode_ms, d.zp_read_ms, d.zp_hdr_reads, d.zp_hdr_ms, d.zp_live_hits,
                  d.scene_switches);
    return b;
}

std::vector<std::string> Scenes::sample(const std::string& io_summary, const std::string& stage, uint64_t now_ms) {
    std::vector<std::string> out;
    if (!enabled_) return out;
    const Counters now = parse_io_summary(io_summary);
    if (scenes_.empty()) {
        Scene s;
        s.id = 0;
        s.stage = stage;
        s.t_start_ms = s.t_end_ms = now_ms;
        scenes_.push_back(s);
    }
    if (!have_prev_) {   // the first sample: what was counted before it belongs to scene 0
        prev_ = Counters{};
        have_prev_ = true;
    }
    Scene& cur = scenes_.back();
    add_delta(cur.d, now, prev_);
    const bool active = dv(now.opens, prev_.opens) + dv(now.reads, prev_.reads) + dv(now.query_dirs, prev_.query_dirs) +
                            dv(now.query_infos, prev_.query_infos) + dv(now.query_attrs, prev_.query_attrs) > 0;
    if (now.max_open_ms > prev_.max_open_ms) cur.max_rose = true;
    cur.t_end_ms = now_ms;
    // A boundary: the stage changed, or the zpack switched scenes since the previous sample. The interval just added is
    // the old scene's (it ended somewhere in it); the next interval starts the new one.
    const bool stage_changed = stage != cur.stage;
    const bool zp_switched = now.scene_switches > prev_.scene_switches;
    prev_ = now;
    const std::string line = format(scenes_.back(), stage_changed || zp_switched);
    if (stage_changed || zp_switched) {
        out.push_back(line);
        if (scenes_.size() < kMaxScenes) {
            Scene s;
            s.id = scenes_.back().id + 1;
            s.stage = stage;
            s.t_start_ms = s.t_end_ms = now_ms;
            scenes_.push_back(s);
        }   // beyond the cap the last scene keeps accumulating
    } else if (active) {
        out.push_back(line);   // a quiet block logs nothing
    }
    return out;
}

}  // namespace ngb::loadio
