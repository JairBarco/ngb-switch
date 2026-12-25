// SPDX-License-Identifier: GPL-3.0-or-later
// In-game deko3d test actions (dk_selftest.hpp): the ngb-dkreplay and ngb-dkprobe checks as functions.
#include "dk_selftest.hpp"

#include <switch.h>

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <vector>

#include "../../gfx/capture_check.hpp"
#include "../dkprobe/probe_checks.hpp"
#include "../gfx_dk/dk_renderer.hpp"

#ifndef NGB_VERSION_STR
#define NGB_VERSION_STR "unknown"
#endif
#ifndef NGB_GIT_HASH
#define NGB_GIT_HASH "unknown"
#endif

namespace ngb::sw::dktest {

namespace {

// Creates the folder of `path` (one level: the logs folder of an existing root).
void make_parent(const std::string& path) {
    const std::size_t slash = path.rfind('/');
    if (slash != std::string::npos && slash > 0) mkdir(path.substr(0, slash).c_str(), 0777);
}

std::vector<std::string> list_captures(const std::string& dir) {
    std::vector<std::string> out;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.size() > 7 && n.compare(n.size() - 7, 7, ".ngbcap") == 0) out.push_back(n);
        }
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// Writes each line to the log (flushed: a crash keeps what came before) and the caller's sink.
class Log {
public:
    Log(const std::string& path, const LineSink& sink) : sink_(sink) {
        make_parent(path);
        f_ = std::fopen(path.c_str(), "w");
    }
    ~Log() {
        if (f_) std::fclose(f_);
    }
    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;
    void say(const std::string& line) {
        if (f_) {
            std::fprintf(f_, "%s\n", line.c_str());
            std::fflush(f_);
        }
        if (sink_) sink_(line);
    }
    std::FILE* file() const { return f_; }

private:
    std::FILE* f_ = nullptr;
    LineSink sink_;
};

std::string open_line(const char* tag, bool opened, const DkNvRenderer& dk, const std::string& extra) {
    return std::string(tag) + " open=" + (opened ? "ok" : "fail") + " error=\"" + dk.error() + "\" version=" +
           NGB_VERSION_STR + " build=" + NGB_GIT_HASH + " in_game=1" + extra;
}

}  // namespace

ReplaySummary run_replay(const std::string& captures_dir, const std::string& log_path, const std::string& pack_path,
                         const LineSink& on_line) {
    ReplaySummary out;
    Log log(log_path, on_line);
    auto dk = std::make_unique<DkNvRenderer>();
    out.opened = dk->open();
    log.say(open_line("DKREPLAY", out.opened, *dk, " captures_dir=" + captures_dir));
    if (out.opened) {
        if (!pack_path.empty()) out.combiner_programs = dk->load_combiner_pack(pack_path.c_str());
        log.say("DKREPLAY combiner_programs=" + std::to_string(out.combiner_programs));
        for (const std::string& name : list_captures(captures_dir)) {
            if (dk->fatal()) break;
            const std::string path = captures_dir + "/" + name;
            std::vector<std::uint8_t> bytes;
            gfx::NvCapture c;
            std::string err;
            ++out.captures;
            if (!gfx::read_file_bytes(path, &bytes) || !gfx::nv_capture_read(bytes.data(), bytes.size(), &c, &err)) {
                log.say("DKREPLAY capture=" + name + " read=fail error=\"" + err + "\" result=FAIL");
                continue;
            }
            bytes.clear();
            bytes.shrink_to_fit();
            gfx::Image ref;
            std::vector<std::uint8_t> rb;
            const bool have_ref = (gfx::read_file_bytes(path + ".ref.pam", &rb) ||
                                   gfx::read_file_bytes(path.substr(0, path.size() - 7) + ".ref.pam", &rb)) &&
                                  gfx::decode_pam(rb, &ref);
            const gfx::CaptureCheck k = gfx::check_capture(c, *dk, have_ref ? &ref : nullptr, gfx::CaptureCheckLimits{},
                                                           gfx::Kelvin::shadow_policy_from_env());
            out.passed += k.pass ? 1 : 0;
            log.say(gfx::capture_check_line(name, k));
        }
    }
    out.fatal = dk->fatal();
    out.error = dk->error();
    out.pass = out.opened && out.captures > 0 && out.passed == out.captures && !out.fatal;
    log.say(std::string("DKREPLAY result=") + (out.pass ? "PASS" : "FAIL") + " captures=" + std::to_string(out.captures) +
            " passed=" + std::to_string(out.passed) + " fatal=" + (out.fatal ? "1" : "0"));
    return out;
}

ProbeSummary run_probe(const std::string& log_path, const LineSink& on_line) {
    ProbeSummary out;
    Log log(log_path, on_line);
    auto dk = std::make_unique<DkNvRenderer>();
    out.opened = dk->open();
    log.say(open_line("DKPROBE", out.opened, *dk, ""));
    if (out.opened) {
        ProbeClock clock;
        clock.now_ns = [] { return armTicksToNs(armGetSystemTick()); };
        clock.sleep_ns = [](std::uint64_t ns) { svcSleepThread(static_cast<std::int64_t>(ns)); };
        const ProbeChecks c = run_probe_checks(*dk, log.file(), clock);   // writes the DKPROBE check lines
        out.winding = c.winding;
        out.depth_tex = c.depth_tex;
        out.no_vb = c.no_vb;
        out.ts_unit = c.ts_unit;
    }
    out.fatal = dk->fatal();
    out.error = dk->error();
    out.pass = out.opened && out.winding && out.depth_tex && out.no_vb && out.ts_unit && !out.fatal;
    const int n = int(out.winding) + int(out.depth_tex) + int(out.no_vb) + int(out.ts_unit);
    log.say(std::string("DKPROBE result=") + (out.pass ? "PASS" : "FAIL") + " checks=" + std::to_string(n) + "/4 fatal=" +
            (out.fatal ? "1" : "0"));
    return out;
}

}  // namespace ngb::sw::dktest
