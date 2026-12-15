// SPDX-License-Identifier: GPL-3.0-or-later
// Host boot harness entry point (tools/host-boot/Makefile, ADR 0023). Boots the lifted title through
// ngb::boot::run() and prints the shareable report (counts and our export names) on stdout; the detailed log, which
// can hold guest addresses and the title's own debug strings, goes to --log (keep it under ~/ngb-local).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

#include "rt_boot.hpp"

int main(int argc, char** argv) {
    ngb::boot::BootOptions o;
    std::string log_path;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (a == "--xbe" && v) o.xbe_path = argv[++i];
        else if (a == "--root" && v) o.root = argv[++i];
        else if (a == "--time-limit-ms" && v) o.time_limit_ns = std::atoll(argv[++i]) * 1000000ll;
        else if (a == "--log" && v) log_path = argv[++i];
        else if (a == "--no-fault-handler") o.fault_handler = false;
        else {
            std::fprintf(stderr, "usage: %s --xbe <default.xbe> --root <dir with game/> [--time-limit-ms N] "
                                 "[--log <file>] [--no-fault-handler]\n", argv[0]);
            return 2;
        }
    }
    if (o.xbe_path.empty() || o.root.empty()) {
        std::fprintf(stderr, "--xbe and --root are required\n");
        return 2;
    }
    static std::ofstream logf;
    if (!log_path.empty()) {
        logf.open(log_path);
        o.log = [](const std::string& m) {
            logf << m << '\n';
            logf.flush();
        };
    }
    ngb::boot::BootReport r;
    const int rc = ngb::boot::run(o, r);
    std::printf("%s\n", ngb::boot::format_report(r).c_str());
    std::fflush(stdout);
    std::_Exit(rc);  // guest fibers may be parked mid-call: skip destructors
}
