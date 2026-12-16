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
#include "kernel.hpp"
#include "rt_boot.hpp"
#include "input_script.hpp"
#include "xbox_pad_bridge.hpp"
#include "apu_audio.hpp"   // ADR 0027: --audio-wav / --audio-out / --audio-timeline
#include "audio_sink.hpp"
#ifdef NGB_HOST_COREAUDIO
#include "coreaudio_sink.hpp"
#endif
#include <memory>
#include <climits>
#include <sys/stat.h>
#ifdef NGB_HOST_PGRAPH
#include "host_frames.hpp"  // src/pgraph (ADR 0025): --frames
#include <atomic>
#include <memory>
#endif

#include <csignal>
#include <execinfo.h>
#include <unistd.h>
#include <pthread.h>
#include <cstddef>
#include <vector>
#include <chrono>
#include <thread>

extern "C" ptrdiff_t g_xbox_mem_offset;

int main(int argc, char** argv);

namespace {
// Crash report (opt-in: --crash-handler or NGB_CRASH_HANDLER=1; off by default, so a crash reaches the debugger or
// the system crash reporter untouched). On a fatal SIGBUS/SIGSEGV it prints the guest register block's first ten
// words (eax ecx edx esp ebx esi edi ebp fs_base seh_ebp), the dwords at the --dump guest VAs and the host backtrace
// (lifted functions are named sub_<VA>) to stderr, then re-raises. No allocation and no stdio in the handler: fixed
// buffers, write(2) and backtrace_symbols_fd. Local triage only.
std::vector<uint32_t> g_dump;  // filled before the handler is installed, never resized after
alignas(16) uint32_t g_crash_regs[256];

void put(const char* s, size_t n) {
    while (n) {
        const ssize_t w = write(2, s, n);
        if (w <= 0) return;
        s += w;
        n -= static_cast<size_t>(w);
    }
}
void put(const char* s) { put(s, std::strlen(s)); }
void put_hex(uint64_t v, int digits) {
    char b[17];
    for (int i = digits - 1; i >= 0; --i, v >>= 4) b[i] = "0123456789abcdef"[v & 15];
    put(b, static_cast<size_t>(digits));
}

void on_crash(int sig) {
    put("crash signal 0x");
    put_hex(static_cast<uint64_t>(sig), 2);
    put(" (main at 0x");
    put_hex(reinterpret_cast<uintptr_t>(&main), 16);
    put(") regs:");
    if (ngb_rt_regs_size() <= sizeof g_crash_regs) ngb_rt_regs_save(g_crash_regs);
    for (int i = 0; i < 10; ++i) {
        put(" ");
        put_hex(g_crash_regs[i], 8);
    }
    put("\n");
    for (uint32_t va : g_dump) {
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(g_xbox_mem_offset + va), 4);
        put("  [");
        put_hex(va, 8);
        put("] = ");
        put_hex(v, 8);
        put("\n");
    }
    void* frames[48];
    const int nf = backtrace(frames, 48);
    backtrace_symbols_fd(frames, nf, 2);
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


// Stack sampler (--sample-ms N, local triage): every N host milliseconds a watcher thread signals the boot thread, whose
// handler prints the guest register block's first eight words and the host backtrace (lifted functions are named
// sub_<VA>, so this is the running guest thread's call chain) to stderr. Same signal-safety rules as on_crash.
pthread_t g_boot_thread;
void on_sample(int) {
    put("sample guest_ms 0x");
    put_hex(static_cast<uint64_t>(ngb::boot::guest_ms()), 8);
    put(" regs:");
    if (ngb_rt_regs_size() <= sizeof g_crash_regs) ngb_rt_regs_save(g_crash_regs);
    for (int i = 0; i < 8; ++i) {
        put(" ");
        put_hex(g_crash_regs[i], 8);
    }
    put("\n");
    void* frames[64];
    const int nf = backtrace(frames, 64);
    backtrace_symbols_fd(frames, nf, 2);
    put("end sample\n");
}

// Audio (ADR 0027). Game audio is game-derived: the WAV and the timeline stay under ~/ngb-local, never in a checkout.
bool inside_git_checkout(const std::string& path) {
    const size_t slash = path.rfind('/');
    const std::string dir = slash == std::string::npos ? std::string(".") : path.substr(0, slash ? slash : 1);
    char real[PATH_MAX];
    if (!realpath(dir.c_str(), real)) return true;  // the folder must exist
    std::string p = real;
    for (;;) {
        struct stat st;
        if (::stat((p == "/" ? std::string("/.git") : p + "/.git").c_str(), &st) == 0) return true;
        if (p == "/") return false;
        const size_t s2 = p.rfind('/');
        p = s2 ? p.substr(0, s2) : "/";
    }
}
std::string relaunch_suffixed(const std::string& path, int relaunches) {
    if (!relaunches || path.empty()) return path;
    const size_t dot = path.rfind('.');
    const std::string tag = ".r" + std::to_string(relaunches);
    return dot == std::string::npos || dot < path.rfind('/') + 1 ? path + tag : path.substr(0, dot) + tag + path.substr(dot);
}
struct HostAudio {
    ngb::platform::WavSink wav;
    std::unique_ptr<ngb::platform::AudioRing> ring;
    std::unique_ptr<ngb::platform::RingSink> ring_sink;
    std::unique_ptr<ngb::platform::TeeSink> tee;
    std::unique_ptr<ngb::dev::ApuAudio> engine;
#ifdef NGB_HOST_COREAUDIO
    ngb::hostaudio::CoreAudioOut out;
#endif
    std::string timeline_path;
    void finish() {
        if (!engine) return;
        engine->stop();
        ngb::dev::set_apu_voice_tap(nullptr);
#ifdef NGB_HOST_COREAUDIO
        out.stop();
#endif
        wav.close();
        const auto st = engine->stats();
        std::printf("audio: vp_frames=%llu dropped=%llu voice_records=%llu max_voices=%llu out_frames=%llu "
                    "nonsilent_frames=%llu mix_ms_per_5ms_block=%.4f max_block_ms=%.4f blocks=%llu unsupported=%llu\n",
                    (unsigned long long)st.frames_in, (unsigned long long)st.frames_dropped,
                    (unsigned long long)st.voice_records, (unsigned long long)st.max_voices,
                    (unsigned long long)st.out_frames, (unsigned long long)st.nonsilent_frames,
                    st.blocks ? st.mix_ns / 1e6 / st.blocks : 0.0, st.max_block_ns / 1e6,
                    (unsigned long long)st.blocks, (unsigned long long)engine->mixer().unsupported());
        if (!timeline_path.empty()) {
            if (std::FILE* f = std::fopen(timeline_path.c_str(), "w")) {
                std::fprintf(f, "guest_s,frames,nonsilent\n");
                const auto& t = engine->timeline();
                for (size_t i = 0; i < t.size(); ++i) std::fprintf(f, "%zu,%u,%u\n", i, t[i].frames, t[i].nonsilent);
                std::fclose(f);
            }
        }
        engine.reset();
    }
};
HostAudio g_audio;

void install_crash_handler() {
    void* warm[1];
    (void)backtrace(warm, 1);  // the first call may load the unwinder (and allocate): do it outside the handler
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_crash;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGSEGV, &sa, nullptr);
}
}  // namespace

int main(int argc, char** argv) {
    constexpr int kMaxRelaunch = 3;
    const int relaunches = std::getenv("NGB_RELAUNCH") ? std::atoi(std::getenv("NGB_RELAUNCH")) : 0;
    const auto open_mode = relaunches ? std::ios::app : std::ios::trunc;
    ngb::boot::BootOptions o;
    bool crash_handler = std::getenv("NGB_CRASH_HANDLER") && std::strcmp(std::getenv("NGB_CRASH_HANDLER"), "0") != 0;
    std::string log_path;
    std::string audio_wav;      // --audio-wav <file>: the mixed output as a WAV (local only, ADR 0027)
    bool audio_out = false;     // --audio-out: play through CoreAudio (macOS)
    unsigned frames_every = 0;  // --frames N: render through PGRAPH and write every Nth presented frame (local only)
    // --frames-from-ms T: start that renderer only at guest time T (the run before it is several times faster; state
    // set before T is not seen, so the first frames after it can be incomplete). Local triage.
    int64_t frames_from_ms = 0;
    unsigned overlay_chord_frame = 0;  // --overlay-chord-frame K: hold Minus+R from presented frame K (overlay check)
    std::string frames_dir = std::string(std::getenv("HOME") ? std::getenv("HOME") : "") + "/ngb-local/host-boot/frames";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (a == "--xbe" && v) o.xbe_path = argv[++i];
        else if (a == "--root" && v) o.root = argv[++i];
        else if (a == "--time-limit-ms" && v) o.time_limit_ns = std::atoll(argv[++i]) * 1000000ll;
        else if (a == "--log" && v) log_path = argv[++i];
        else if (a == "--xbox-language" && v) o.xbox_language = static_cast<uint32_t>(std::atoi(argv[++i]));  // 1..9 (XC_LANGUAGE)
        else if (a == "--no-fault-handler") o.fault_handler = false;
        else if (a == "--input-script" && v) setenv("NGB_INPUT_SCRIPT", argv[++i], 1);
        else if (a == "--frames" && v) frames_every = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (a == "--frames-from-ms" && v) frames_from_ms = std::atoll(argv[++i]);
        else if (a == "--overlay-chord-frame" && v) overlay_chord_frame = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (a == "--frames-dir" && v) frames_dir = argv[++i];
        else if (a == "--no-entry-checkpoints") o.entry_checkpoints = false;
        else if (a == "--perf-window-ms" && v) o.perf_window_ns = std::atoll(argv[++i]) * 1000000ll;
        else if (a == "--crash-handler") crash_handler = true;
        else if (a == "--audio-wav" && v) audio_wav = argv[++i];
        else if (a == "--audio-out") audio_out = true;
        else if (a == "--audio-timeline" && v) g_audio.timeline_path = argv[++i];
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
        else if (a == "--sample-ms" && v) {
            const int secs = std::atoi(argv[++i]);
            g_boot_thread = pthread_self();
            void* warm[1];
            (void)backtrace(warm, 1);
            struct sigaction sa;
            std::memset(&sa, 0, sizeof sa);
            sa.sa_handler = on_sample;
            sigemptyset(&sa.sa_mask);
            sa.sa_flags = SA_RESTART | SA_NODEFER;
            sigaction(SIGUSR2, &sa, nullptr);
            std::thread([secs]() {
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(secs > 0 ? secs : 1));
                    pthread_kill(g_boot_thread, SIGUSR2);
                }
            }).detach();
        }
        else if (a == "--timeline" && v) {
            // Every 100 host ms, one line "<host epoch ms> <guest ms>" to the file: maps a dumped frame's mtime to guest
            // time when writing input scripts (local triage; the file stays under ~/ngb-local).
            static std::ofstream tl;
            tl.open(argv[++i], open_mode);
            if (!tl) {
                std::fprintf(stderr, "--timeline: cannot open %s\n", argv[i]);
                return 2;
            }
            std::thread([]() {
                for (;;) {
                    const auto now = std::chrono::system_clock::now().time_since_epoch();
                    tl << std::chrono::duration_cast<std::chrono::milliseconds>(now).count() << ' '
                       << ngb::boot::guest_ms() << '\n';
                    tl.flush();
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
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
                                 "[--log <file>] [--no-fault-handler] [--crash-handler] [--dump va,...] "
                                 "[--frames N [--frames-dir <dir>] [--frames-from-ms T] [--overlay-chord-frame K]] [--sample-ms N] "
                                 "[--input-script <file>] [--timeline <file>] [--audio-wav <file>] [--audio-out] "
                                 "[--audio-timeline <csv>] [--perf-window-ms N]\n", argv[0]);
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
    // Installed before the boot installs the MMIO fault handler, so that handler chains to it for unserved faults.
    if (crash_handler) install_crash_handler();
    static std::ofstream logf;
    if (!log_path.empty()) {
        logf.open(log_path, open_mode);
        o.log = [](const std::string& m) {
            logf << m << '\n';
            logf.flush();
        };
    }
#ifdef NGB_HOST_PGRAPH
    static std::unique_ptr<ngb::pgraph::HostFrames> frames;
    static std::atomic<bool> frames_ready{false};
    if (frames_every && frames_from_ms <= 0) {
        std::string err;
        ngb::pgraph::HostFrames::Options fo;
        fo.dir = frames_dir;
        fo.every = frames_every;
        fo.flip_wait_ms = 50;
        fo.overlay_chord_frame = overlay_chord_frame;
        frames = ngb::pgraph::HostFrames::start(fo, &err);
        if (!frames) {
            std::fprintf(stderr, "--frames: %s\n", err.c_str());
            return 2;
        }
        frames_ready = true;
    } else if (frames_every) {
        std::thread([frames_dir, frames_every, frames_from_ms]() {
            while (ngb::boot::guest_ms() < frames_from_ms) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            std::string err;
            frames = ngb::pgraph::HostFrames::start({frames_dir, frames_every, 50}, &err);
            if (!frames) std::fprintf(stderr, "--frames: %s\n", err.c_str());
            else frames_ready = true;
        }).detach();
    }
    // --perf-window-ms: the renderer's counters (once it runs) join the window snapshots, as pg_<key>=<value> tokens.
    if (frames_every) o.window_probe = []() {
        std::string out;
        if (!frames_ready || !frames) return out;
        const std::string in = frames->summary();
        for (size_t p = 0; p < in.size();) {
            size_t e = in.find_first_of(" \n", p);
            if (e == std::string::npos) e = in.size();
            const std::string t = in.substr(p, e - p);
            const size_t eq = t.find('=');
            if (eq != std::string::npos && eq > 0 && t.find(',') == std::string::npos && t.find('/') == std::string::npos)
                out += (out.empty() ? "pg_" : " pg_") + t;
            p = e + 1;
        }
        return out;
    };
#else
    if (frames_every) {
        std::fprintf(stderr, "--frames: built without the renderer (needs Vulkan headers and glslangValidator)\n");
        return 2;
    }
#endif
    // Audio (ADR 0027): the APU voice tap and the audio thread, before the boot attaches guest RAM.
    if (!audio_wav.empty() || audio_out || !g_audio.timeline_path.empty()) {
        audio_wav = relaunch_suffixed(audio_wav, relaunches);
        g_audio.timeline_path = relaunch_suffixed(g_audio.timeline_path, relaunches);
        for (const std::string* p : {&audio_wav, &g_audio.timeline_path}) {
            if (!p->empty() && inside_git_checkout(*p)) {
                std::fprintf(stderr, "audio: refusing %s (inside a git checkout or a missing folder; game audio stays "
                                     "under ~/ngb-local)\n", p->c_str());
                return 2;
            }
        }
        ngb::platform::AudioSink* sink = nullptr;
        if (!audio_wav.empty()) {
            if (!g_audio.wav.open(audio_wav)) {
                std::fprintf(stderr, "audio: cannot write %s\n", audio_wav.c_str());
                return 2;
            }
            sink = &g_audio.wav;
        }
        if (audio_out) {
#ifdef NGB_HOST_COREAUDIO
            g_audio.ring.reset(new ngb::platform::AudioRing(4800));
            g_audio.ring_sink.reset(new ngb::platform::RingSink(*g_audio.ring));
            std::string err;
            if (!g_audio.out.start(g_audio.ring.get(), &err)) {
                std::fprintf(stderr, "--audio-out: %s\n", err.c_str());
                return 2;
            }
            g_audio.tee.reset(new ngb::platform::TeeSink(sink, g_audio.ring_sink.get()));
            sink = g_audio.tee.get();
#else
            std::fprintf(stderr, "--audio-out: built without CoreAudio\n");
            return 2;
#endif
        }
        static ngb::platform::NullSink null_sink;
        g_audio.engine.reset(new ngb::dev::ApuAudio(sink ? sink : &null_sink));
        ngb::dev::set_apu_voice_tap(g_audio.engine.get());
        g_audio.engine->start();
    }
    ngb::boot::BootReport r;
    const int rc = ngb::boot::run(o, r);
    g_audio.finish();
    std::printf("%s\n", ngb::boot::format_report(r).c_str());
#ifdef NGB_HOST_PGRAPH
    if (frames_ready && frames) std::printf("%s\n", frames->summary().c_str());
#endif
    // A quick reboot into the same title (an empty launch path: XAPI rebooting itself after it set up a fresh cache
    // partition on first boot) starts this harness again with the same arguments, at most kMaxRelaunch times. The
    // launch data page is not carried over yet (the relaunched boot sees a cold boot). The log and the timeline append.
    if (r.end == "relaunch" && r.relaunch_path.empty() && relaunches < kMaxRelaunch) {
        std::fprintf(stderr, "relaunch %d: starting the harness again\n", relaunches + 1);
        std::fflush(stdout);
        std::fflush(stderr);
        const std::string n = std::to_string(relaunches + 1);
        setenv("NGB_RELAUNCH", n.c_str(), 1);
        execv(argv[0], argv);
        std::fprintf(stderr, "relaunch: execv failed\n");
    }
    // File I/O counters (ADR 0030 (m)); also closes an NGB_IO_TRACE trace, which _Exit would leave unflushed.
    const std::string io = ngb::kshim::io_finish();
    if (!io.empty()) std::printf("io: %s\n", io.c_str());
    // Final diagnostics (threads and their waits, device accesses, recent faults) to stderr: local only.
    std::fprintf(stderr, "final summary\n%s", ngb::boot::live_summary().c_str());
    std::fflush(stdout);
    std::_Exit(rc);  // guest fibers may be parked mid-call: skip destructors
}
