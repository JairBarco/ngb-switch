// SPDX-License-Identifier: GPL-3.0-or-later
// Host boot harness entry point (tools/host-boot/Makefile, ADR 0023). Boots the lifted title through
// ngb::boot::run() and prints the shareable report (counts and our export names) on stdout; the detailed log, which
// can hold guest addresses and the title's own debug strings, goes to --log (keep it under ~/ngb-local).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <iterator>

#include "ngb_rt.h"
#include "rt_boot.hpp"
#include "input_script.hpp"
#include "xbox_pad_bridge.hpp"
#ifdef NGB_HOST_PGRAPH
#include "host_frames.hpp"  // src/pgraph (ADR 0025): --frames
#include <memory>
#endif

#include <csignal>
#include <execinfo.h>
#include <cstddef>
#include <vector>
#include <chrono>
#include <thread>

extern "C" ptrdiff_t g_xbox_mem_offset;

int main(int argc, char** argv);

namespace {
// --dump va,va,...: on a fatal SIGBUS/SIGSEGV, print the guest register block's first ten words (eax ecx edx esp
// ebx esi edi ebp fs_base seh_ebp) and the dwords at the given guest VAs to stderr (local debugging only).
std::vector<uint32_t> g_dump;
void on_crash(int sig) {
    uint32_t r[256] = {};
    if (ngb_rt_regs_size() <= sizeof r) ngb_rt_regs_save(r);
    std::fprintf(stderr, "crash signal %d (main at %p) regs:", sig, reinterpret_cast<void*>(&main));
    for (int i = 0; i < 10; ++i) std::fprintf(stderr, " %08x", r[i]);
    std::fprintf(stderr, "\n");
    for (uint32_t va : g_dump) {
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(g_xbox_mem_offset + va), 4);
        std::fprintf(stderr, "  [%08x] = %08x\n", va, v);
    }
    // The ADR 0018 handler chains here for a fault it could not serve; the fault log's newest records show which
    // guest address and why (not async-signal-safe, but the process is dying anyway; local triage only).
    std::fprintf(stderr, "%s", ngb::boot::live_summary().c_str());
    // Host backtrace of the faulting thread (lifted functions are named sub_<VA>): local triage.
    void* frames[48];
    const int nf = backtrace(frames, 48);
    backtrace_symbols_fd(frames, nf, 2);
    std::fflush(stderr);
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}
// Scripted gamepad input (--input-script, or NGB_INPUT_SCRIPT): the presses in the file, on the guest clock.
class ScriptedPads final : public ngb::platform::IXboxPadSource {
public:
    ngb::platform::InputScript script;
    uint64_t rumbles = 0;
    ngb::platform::XboxPadSnapshot read(int port) const override {
        ngb::platform::XboxPadSnapshot s;
        if (port < 0 || port >= kPorts || !script.connected(static_cast<unsigned>(port))) return s;
        s.connected = true;
        s.pad = script.state(static_cast<unsigned>(port), ngb::boot::guest_ms());
        return s;
    }
    void rumble(int, std::uint16_t, std::uint16_t) override { ++rumbles; }
};
ScriptedPads g_pads;

}  // namespace

int main(int argc, char** argv) {
    // Installed before the boot installs the MMIO fault handler, so that handler chains to it for unserved faults.
    std::signal(SIGBUS, on_crash);
    std::signal(SIGSEGV, on_crash);
    ngb::boot::BootOptions o;
    std::string log_path;
    unsigned frames_every = 0;  // --frames N: render through PGRAPH and write every Nth presented frame (local only)
    std::string frames_dir = std::string(std::getenv("HOME") ? std::getenv("HOME") : "") + "/ngb-local/host-boot/frames";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (a == "--xbe" && v) o.xbe_path = argv[++i];
        else if (a == "--root" && v) o.root = argv[++i];
        else if (a == "--time-limit-ms" && v) o.time_limit_ns = std::atoll(argv[++i]) * 1000000ll;
        else if (a == "--log" && v) log_path = argv[++i];
        else if (a == "--no-fault-handler") o.fault_handler = false;
        else if (a == "--input-script" && v) setenv("NGB_INPUT_SCRIPT", argv[++i], 1);
        else if (a == "--frames" && v) frames_every = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (a == "--frames-dir" && v) frames_dir = argv[++i];
        else if (a == "--no-entry-checkpoints") o.entry_checkpoints = false;
        else if (a == "--wall-limit-s" && v) {
            // Watchdog: after N host seconds, log the live summary (recent MMIO faults) and exit (local triage).
            const int secs = std::atoi(argv[++i]);
            std::thread([secs]() {
                std::this_thread::sleep_for(std::chrono::seconds(secs));
                std::fprintf(stderr, "wall limit reached\n%s", ngb::boot::live_summary().c_str());
                std::fflush(stderr);
                std::_Exit(4);
            }).detach();
        }
        else if (a == "--dump" && v) {
            std::string l = argv[++i];
            for (size_t p = 0; p < l.size();) {
                const size_t c = l.find(',', p);
                g_dump.push_back(static_cast<uint32_t>(std::strtoul(l.substr(p, c - p).c_str(), nullptr, 16)));
                p = c == std::string::npos ? l.size() : c + 1;
            }
        }
        else {
            std::fprintf(stderr, "usage: %s --xbe <default.xbe> --root <dir with game/> [--time-limit-ms N] "
                                 "[--log <file>] [--no-fault-handler] [--frames N [--frames-dir <dir>]]\n", argv[0]);
            return 2;
        }
    }
    if (o.xbe_path.empty() || o.root.empty()) {
        std::fprintf(stderr, "--xbe and --root are required\n");
        return 2;
    }
    if (const char* path = std::getenv("NGB_INPUT_SCRIPT")) {
        std::ifstream f(path);
        std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()), err;
        if (!f || !g_pads.script.parse(text, err)) {
            std::fprintf(stderr, "input script %s: %s\n", path, f ? err.c_str() : "cannot read");
            return 2;
        }
        o.pads = &g_pads;
    }
    static std::ofstream logf;
    if (!log_path.empty()) {
        logf.open(log_path);
        o.log = [](const std::string& m) {
            logf << m << '\n';
            logf.flush();
        };
    }
#ifdef NGB_HOST_PGRAPH
    static std::unique_ptr<ngb::pgraph::HostFrames> frames;
    if (frames_every) {
        std::string err;
        frames = ngb::pgraph::HostFrames::start({frames_dir, frames_every, 50}, &err);
        if (!frames) {
            std::fprintf(stderr, "--frames: %s\n", err.c_str());
            return 2;
        }
    }
#else
    if (frames_every) {
        std::fprintf(stderr, "--frames: built without the renderer (needs Vulkan headers and glslangValidator)\n");
        return 2;
    }
#endif
    ngb::boot::BootReport r;
    const int rc = ngb::boot::run(o, r);
    std::printf("%s\n", ngb::boot::format_report(r).c_str());
#ifdef NGB_HOST_PGRAPH
    if (frames) std::printf("%s\n", frames->summary().c_str());
#endif
    // Final diagnostics (threads and their waits, device accesses, recent faults) to stderr: local only.
    std::fprintf(stderr, "final summary\n%s", ngb::boot::live_summary().c_str());
    std::fflush(stdout);
    std::_Exit(rc);  // guest fibers may be parked mid-call: skip destructors
}
