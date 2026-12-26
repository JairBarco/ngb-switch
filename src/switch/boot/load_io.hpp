// SPDX-License-Identifier: GPL-3.0-or-later
// LOAD_IO (RC13): where the load time of each scene went, from the console's cumulative IO summary line (the "IO ..." diag
// line: Kernel::io_summary, with the open-cost split and the zpack counters). Log only: this reads the summary string and
// keeps per-scene deltas; it adds no timer to the file path. A scene is a boot stage, or a zpack scene switch (the
// title's level loads have no stage). Boundaries are seen when sample() runs (the diag block cadence), so a change is
// attributed to the block it was noticed in. No libnx types: the host test builds this file.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::loadio {

// The cumulative counters LOAD_IO uses (ms as printed; counts as printed). Keys missing from a summary read 0, so older
// summaries without the open-cost split still parse.
struct Counters {
    double opens = 0, open_ms = 0, max_open_ms = 0, resolve_ms = 0, stat_ms = 0, vfs_ms = 0;
    double lists = 0, list_ms = 0, fails = 0, fail_ms = 0, writable = 0, writable_ms = 0;
    double query_dirs = 0, query_dir_ms = 0, query_infos = 0, query_info_ms = 0, query_attrs = 0, query_attr_ms = 0;
    double reads = 0, bytes = 0, blocked_ms = 0;
    double zp_reads = 0, zp_decode_ms = 0, zp_read_ms = 0, zp_hdr_reads = 0, zp_hdr_ms = 0, zp_live_hits = 0;
    double scene_switches = 0;
};

Counters parse_io_summary(const std::string& io);   // key=value tokens of the IO line

// What one scene cost: sums of the deltas between the samples taken while it was current.
struct Scene {
    int id = 0;
    std::string stage;               // BootStage name when the scene began
    uint64_t t_start_ms = 0, t_end_ms = 0;
    Counters d;                      // deltas summed (max_open_ms: the largest cumulative max seen while current)
    bool max_rose = false;           // the cumulative max open rose during this scene (else max_open_ms is a bound)
};

class Scenes {
public:
    // One sample: the IO summary now, the boot stage name and clock. Returns the lines to log (a closed scene gets
    // one final line, the current scene one running line). Empty when NGB_LOAD_IO=0 (enabled == false) or nothing changed.
    std::vector<std::string> sample(const std::string& io_summary, const std::string& stage, uint64_t now_ms);
    void set_enabled(bool on) { enabled_ = on; }
    bool enabled() const { return enabled_; }
    const std::vector<Scene>& scenes() const { return scenes_; }   // closed scenes plus the current one last

    static std::string format(const Scene& s, bool closed);

private:
    bool enabled_ = true;
    bool have_prev_ = false;
    Counters prev_;
    std::vector<Scene> scenes_;
    static constexpr std::size_t kMaxScenes = 64;
};

// NGB_LOAD_IO: unset or anything but "0" is on.
bool enabled_from_env(const char* v);

}  // namespace ngb::loadio
