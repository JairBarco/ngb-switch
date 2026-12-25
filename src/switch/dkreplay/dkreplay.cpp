// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-dkreplay (make APP=ngb-dkreplay NGB_DKSH_DIR=<dir>): replays frame captures on the deko3d backend on the console
// (RC13 deko3d plan, Phase 0 P5; compile-only until a console visit). Every <root>/captures/*.ngbcap (frames the Vulkan
// reference mode captured on this console; they hold game data and never leave the SD card) is replayed through
// sw::DkNvRenderer and its first flip judged against <capture>.ngbcap.ref.pam (or <capture>.ref.pam) beside it when there is one, by the same rule as
// the Mac's ngb-dk-replay (src/gfx/capture_check.hpp). Numbers only go to <root>/logs/dkreplay.log:
//   DKREPLAY open=ok|fail error="..." version=... build=...
//   DKREPLAY capture=<file> flips=N draws=N ref=pam|none read=ok|fail max_delta=N over=N result=PASS|FAIL
//   DKREPLAY result=PASS|FAIL captures=N passed=N fatal=0|1
// <root> is the folder of this NRO when it holds captures/, else sdmc:/switch/ngb-switch. Plus exits after the run.
#include <switch.h>

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "../../gfx/capture_check.hpp"
#include "../gfx_dk/dk_renderer.hpp"

namespace {

using namespace ngb;

bool is_dir(const std::string& p) {
    struct stat sb;
    return stat(p.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode);
}

std::string pick_root(int argc, char** argv) {
    if (argc > 0 && argv[0]) {
        std::string a = argv[0];
        const std::size_t slash = a.rfind('/');
        if (slash != std::string::npos && is_dir(a.substr(0, slash) + "/captures")) return a.substr(0, slash);
    }
    return "sdmc:/switch/ngb-switch";
}

std::vector<std::string> captures(const std::string& dir) {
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

}  // namespace

int main(int argc, char** argv) {
    consoleInit(nullptr);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    const std::string root = pick_root(argc, argv);
    mkdir((root + "/logs").c_str(), 0777);
    std::FILE* log = std::fopen((root + "/logs/dkreplay.log").c_str(), "w");
    auto say = [&](const std::string& line) {
        std::printf("%s\n", line.c_str());
        consoleUpdate(nullptr);
        if (log) {
            std::fprintf(log, "%s\n", line.c_str());
            std::fflush(log);
        }
    };
    auto dk = std::make_unique<sw::DkNvRenderer>();
    const bool opened = dk->open();
    say(std::string("DKREPLAY open=") + (opened ? "ok" : "fail") + " error=\"" + dk->error() + "\" version=" + NGB_VERSION_STR +
        " build=" + NGB_GIT_HASH + " root=" + root);
    std::size_t total = 0, passed = 0;
    if (opened) {
        const std::size_t pack = dk->load_combiner_pack((root + "/ngb/combiner-pack-dk.bin").c_str());
        say("DKREPLAY combiner_programs=" + std::to_string(pack));
        for (const std::string& name : captures(root + "/captures")) {
            if (dk->fatal()) break;
            const std::string path = root + "/captures/" + name;
            std::vector<std::uint8_t> bytes;
            gfx::NvCapture c;
            std::string err;
            ++total;
            if (!gfx::read_file_bytes(path, &bytes) || !gfx::nv_capture_read(bytes.data(), bytes.size(), &c, &err)) {
                say("DKREPLAY capture=" + name + " read=fail error=\"" + err + "\" result=FAIL");
                continue;
            }
            bytes.clear();
            bytes.shrink_to_fit();
            gfx::Image ref;
            std::vector<std::uint8_t> rb;
            // The harness writes <capture>.ngbcap.ref.pam (NGB_PGRAPH_CAPTURE_OUT + ".ref.pam"); <capture>.ref.pam also works.
            const bool have_ref = (gfx::read_file_bytes(path + ".ref.pam", &rb) || gfx::read_file_bytes(path.substr(0, path.size() - 7) + ".ref.pam", &rb)) &&
                                  gfx::decode_pam(rb, &ref);
            const gfx::CaptureCheck k = gfx::check_capture(c, *dk, have_ref ? &ref : nullptr, gfx::CaptureCheckLimits{},
                                                           gfx::Kelvin::shadow_policy_from_env());
            passed += k.pass ? 1 : 0;
            say(gfx::capture_check_line(name, k));
        }
    }
    say(std::string("DKREPLAY result=") + (opened && total > 0 && passed == total && !dk->fatal() ? "PASS" : "FAIL") + " captures=" +
        std::to_string(total) + " passed=" + std::to_string(passed) + " fatal=" + (dk->fatal() ? "1" : "0"));
    say("Press + to exit.");
    dk.reset();
    if (log) std::fclose(log);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(nullptr);
    }
    consoleExit(nullptr);
    return 0;
}
