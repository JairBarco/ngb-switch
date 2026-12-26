// SPDX-License-Identifier: GPL-3.0-or-later
// Host boot harness entry point (tools/host-boot/Makefile, ADR 0023). Boots the lifted title through
// ngb::boot::run() and prints the shareable report (counts and our export names) on stdout; the detailed log, which
// can hold guest addresses and the title's own debug strings, goes to --log (keep it under ~/ngb-local).
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <iterator>

#include "ngb_rt.h"
#include "kernel.hpp"
#include "rt_boot.hpp"
#include "ngb_mv.hpp"      // ADR 0037: movie kernel counters (NGB_MV_STATS, NGB_MV_DIFF)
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
#include <dirent.h>
#include <fcntl.h>
#include "vblank.hpp"  // ADR 0040: --realtime
#include "io_model_vfs.hpp"  // --io-model / NGB_HOST_IO_MODEL, NGB_HOST_IO_TRACE
#ifdef NGB_HOST_PGRAPH
#include "host_frames.hpp"  // src/pgraph (ADR 0025): --frames
#ifdef NGB_HOST_DKSHIM
#include "dk_shim_backend.hpp"  // --renderer dk-shim (docs/research/DEKO3D-SHIM.md)
#endif
#include "pgraph_tap.hpp"   // --load render/gpu, --flip-log
#include <atomic>
#include <algorithm>
#include <functional>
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
#include <atomic>
#include <algorithm>
#include <functional>
#include <new>
#include <sys/mman.h>
#include "audio_pacer.hpp"
#include "mem_budget.hpp"  // ADR 0030 item n: per-subsystem peaks (--mem-sample-ms)
#include "prof_sampler.hpp"  // --profile: the self-profiler of the console build (docs/perf/PROFILER.md)
#include "stall_watch.hpp"   // --event-trace: RC12 event trace and stall watchdog (docs/perf/EVENT_TRACE.md)
#ifdef __APPLE__
#include <malloc/malloc.h>
#include <mach/mach.h>
#endif

extern "C" ptrdiff_t g_xbox_mem_offset;
#if defined(NGB_PGO_TRAIN) && NGB_PGO_TRAIN
// PGO training build (ADR 0042, GCC -fprofile-generate): libgcov writes the .gcda files at exit(), which the
// _Exit at the end of main skips, so they are written explicitly first.
extern "C" void __gcov_dump(void);
#endif

// Allocation churn (ADR 0030 item n, local only): every operator new in the process, counted. Cheap (one relaxed
// atomic add), always on in the harness; reported with --mem-sample-ms.
static std::atomic<uint64_t> g_news{0};
void* operator new(std::size_t n) {
    g_news.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

int main(int argc, char** argv);

namespace {
// NGB_APU_SRC (apu_ab.hpp, default sinc): the pacer's drift resampler kernel, as on the console.
ngb::platform::PacerConfig pacer_config_from_env() {
    ngb::platform::PacerConfig c;
    ngb::dev::ApuAbFlags::from_env().apply_pacer(c);  // NGB_APU_SRC, NGB_APU_CONCEAL, NGB_APU_DRIFT
    return c;
}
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
// --prefill-z N (NGB_HOST_PREFILL_Z): seed <root>/cache/Z with N decoy files named zz_prefill_NN.afs, sparse and sized like
// every k-th game/*.afs, so a writable open scans a console-like Z: (about 70 files after some play, RC12). Decoys, not
// copies: the game never reads them, so behaviour does not change; only the directory the shim lists and stats grows.
// Local only: the root is a per-run folder under ~/ngb-local (refused inside a git checkout).
bool prefill_z(const std::string& root, unsigned n, std::string& msg) {
    std::string r = root;
    while (r.size() > 1 && r.back() == '/') r.pop_back();
    if (inside_git_checkout(r + "/x")) { msg = "refused: root inside a git checkout"; return false; }
    std::vector<std::pair<std::string, off_t>> afs;
    if (DIR* d = opendir((r + "/game").c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string name = e->d_name;
            struct stat st;
            if (name.size() > 4 && name.compare(name.size() - 4, 4, ".afs") == 0 &&
                ::stat((r + "/game/" + name).c_str(), &st) == 0 && S_ISREG(st.st_mode))
                afs.emplace_back(name, st.st_size);
        }
        closedir(d);
    }
    if (afs.empty()) { msg = "no game/*.afs to take sizes from"; return false; }
    std::sort(afs.begin(), afs.end());
    ::mkdir((r + "/cache").c_str(), 0755);
    ::mkdir((r + "/cache/Z").c_str(), 0755);
    for (unsigned i = 0; i < n; ++i) {
        char nm[64];
        std::snprintf(nm, sizeof nm, "/cache/Z/zz_prefill_%02u.afs", i);
        const int fd = ::open((r + nm).c_str(), O_WRONLY | O_CREAT, 0644);
        if (fd < 0) { msg = "cannot create Z: decoys"; return false; }
        const bool ok = ::ftruncate(fd, afs[(size_t(i) * afs.size()) / n].second) == 0;
        ::close(fd);
        if (!ok) { msg = "ftruncate failed"; return false; }
    }
    msg = std::to_string(n) + " decoys in " + r + "/cache/Z";
    return true;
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
    std::unique_ptr<ngb::platform::AudioPacer> pacer;
    std::unique_ptr<ngb::platform::RingSink> ring_sink;
    std::unique_ptr<ngb::platform::TeeSink> tee;
    std::unique_ptr<ngb::dev::ApuAudio> engine;
#ifdef NGB_HOST_COREAUDIO
    ngb::hostaudio::CoreAudioOut out;
#endif
    std::string timeline_path;
    // --audio-device-wav (ADR 0043): a simulated device that drains the pacer at 48 kHz of wall time in 512-frame
    // buffers (audout's size) once real time is on, and records what it hands out: what the console's speaker plays.
    ngb::platform::WavSink dev_wav;
    std::thread dev;
    std::atomic<bool> dev_run{false};
    // With --audio-timeline and a device model: <timeline>.dev.csv has one row per second of device time (steady-clock ns, the
    // clock --flip-log uses, so a scene-change stall lines up with the underruns and stall pauses around it).
    struct DevRow { int64_t ns; uint64_t underruns; double concealed_ms, dropped_ms; uint64_t stall_pauses, stall_frames, vp_iters, late_us, lock_us, chunk_us; };
    std::vector<DevRow> dev_rows;
    uint64_t dev_reads = 0;
    ngb::platform::AudioPacer::Stats dev_base{};
    void start_device() {
        if (!pacer || dev_run.exchange(true)) return;
        dev_base = pacer->stats();
        dev = std::thread([this] {
            int16_t buf[512 * 2];
            auto next = std::chrono::steady_clock::now();
            while (dev_run.load(std::memory_order_relaxed)) {
                next += std::chrono::microseconds(10667);
                std::this_thread::sleep_until(next);
                pacer->read(buf, 512);
                if (dev_wav.ok()) dev_wav.write(buf, 512);
                if (!timeline_path.empty() && ++dev_reads % 94 == 0) {   // about once a second of device time
                    auto p = pacer->stats();
                    uint64_t f[ngb::boot::kApuFeedCounters], vd[4];
                    ngb::boot::apu_feed_counters(f);
                    ngb::boot::apu_vp_diag(vd);
                    dev_rows.push_back({std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now().time_since_epoch()).count(),
                                        p.underruns - dev_base.underruns, (p.concealed_frames - dev_base.concealed_frames) / 48.0,
                                        (p.dropped_frames - dev_base.dropped_frames) / 48.0, f[7], f[8], vd[0], vd[1] / 1000, vd[2] / 1000, vd[3] / 1000});
                }
            }
        });
    }
    void finish() {
        if (!engine) return;
        if (dev_run.exchange(false) && dev.joinable()) dev.join();
        dev_wav.close();
        if (!timeline_path.empty() && !dev_rows.empty()) {
            if (std::FILE* f = std::fopen((timeline_path + ".dev.csv").c_str(), "w")) {
                std::fprintf(f, "steady_ns,underruns,concealed_ms,dropped_ms,stall_pauses,stall_frames,vp_iters,vp_late_max_us,vp_lock_wait_max_us,vp_chunk_max_us\n");
                for (const DevRow& r : dev_rows)
                    std::fprintf(f, "%lld,%llu,%.1f,%.1f,%llu,%llu,%llu,%llu,%llu,%llu\n", (long long)r.ns, (unsigned long long)r.underruns,
                                 r.concealed_ms, r.dropped_ms, (unsigned long long)r.stall_pauses, (unsigned long long)r.stall_frames,
                                 (unsigned long long)r.vp_iters, (unsigned long long)r.late_us, (unsigned long long)r.lock_us,
                                 (unsigned long long)r.chunk_us);
                std::fclose(f);
            }
        }
        {
            uint64_t f[ngb::boot::kApuFeedCounters];
            ngb::boot::apu_feed_counters(f);
            std::printf("apu_feed: ssl_flips=%llu ssl_stale=%llu ring_voices=%llu ring_stale=%llu held_frames=%llu holds=%llu "
                        "hold_timeouts=%llu stall_pauses=%llu stall_frames=%llu\n", (unsigned long long)f[0],
                        (unsigned long long)f[1], (unsigned long long)f[2], (unsigned long long)f[3], (unsigned long long)f[4],
                        (unsigned long long)f[5], (unsigned long long)f[6], (unsigned long long)f[7], (unsigned long long)f[8]);
            // rc11 lane C: VP-thread time lost by the front end's mode (a 32-sample frame is 2/3 ms), and idle-voice traps.
            std::printf("apu_lost: trapped_ms=%.1f halted_ms=%.1f other_ms=%.1f traps=%llu\n", double(f[9]) * 2 / 3,
                        double(f[10]) * 2 / 3, double(f[11]) * 2 / 3, (unsigned long long)f[12]);
            const auto st = engine->stats();
            std::printf("apu_mix: clipped=%llu clipped_blocks=%llu adpcm_rewrites=%llu gain_steps=%llu hard_starts=%llu "
                        "hard_stops=%llu declicks=%llu\n",
                        (unsigned long long)st.clipped_samples, (unsigned long long)st.clipped_blocks,
                        (unsigned long long)st.adpcm_rewrites, (unsigned long long)st.gain_steps,
                        (unsigned long long)st.hard_starts, (unsigned long long)st.hard_stops, (unsigned long long)st.declicks);
        }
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
        {  // ADR 0047: the title's I3DL2 listener calls (per-scene reverb parameters), one line per change
            std::vector<std::string> ll;
            engine->listener_lines(&ll);
            for (const std::string& l : ll) std::printf("%s\n", l.c_str());
            const auto ls = engine->listener_stats();
            std::printf("apu_i3dl2: calls=%llu changes=%llu applied=%llu reverb=%d\n", (unsigned long long)ls.calls,
                        (unsigned long long)ls.changes, (unsigned long long)ls.applied, engine->mixer().reverb() ? 1 : 0);
        }
        if (pacer) {  // ADR 0039: the device side (--audio-out, --audio-device-wav: since real time came on)
            auto p = pacer->stats();
            p.played_frames -= dev_base.played_frames; p.underruns -= dev_base.underruns;
            p.concealed_frames -= dev_base.concealed_frames; p.dropped_frames -= dev_base.dropped_frames;
            p.starts -= dev_base.starts;
            p.replayed_frames -= dev_base.replayed_frames; p.synthesized_frames -= dev_base.synthesized_frames;
            p.silence_frames -= dev_base.silence_frames;
            const double secs = p.played_frames / 48000.0;
            std::printf("audio_out: secs=%.1f underruns=%llu underruns_per_s=%.2f fill_avg_ms=%.1f fill_min_ms=%.1f "
                        "drift_ppm=%lld concealed_ms=%.1f dropped_ms=%.1f starts=%llu replayed_ms=%.1f synth_ms=%.1f silence_ms=%.1f\n", secs,
                        (unsigned long long)p.underruns, secs > 0 ? p.underruns / secs : 0.0,
                        p.fill_reads ? p.fill_sum / 48.0 / p.fill_reads : 0.0, p.fill_min / 48.0, (long long)p.ratio_ppm,
                        p.concealed_frames / 48.0, p.dropped_frames / 48.0, (unsigned long long)p.starts,
                        p.replayed_frames / 48.0, p.synthesized_frames / 48.0, p.silence_frames / 48.0);
        }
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

// Memory sampler (--mem-sample-ms N, ADR 0030 item n, docs/perf/MEMORY_BUDGET.md): every N host ms, the process
// footprint, the malloc heap in use, the resident pages of the guest window and the renderer's rings, targets and
// textures go to the peaks; the allocation count is snapshotted at the perf window's start. Counters only; local runs.
struct MemSampler {
    unsigned every_ms = 0;
    uint32_t window = 128u << 20;
    int64_t window_start_ms = -1;
    std::atomic<bool> stop{false};
    uint64_t footprint_peak = 0, malloc_peak = 0, resident_peak = 0;
    int64_t news_at_start = -1, guest_ms_at_start = 0;
    std::function<std::string()> renderer;  // frames->summary(), when the renderer runs
    std::thread th;
    static uint64_t footprint() {
#ifdef __APPLE__
        task_vm_info_data_t vi;
        mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vi), &n) == KERN_SUCCESS)
            return vi.phys_footprint;
#endif
        return 0;
    }
    static uint64_t malloc_in_use() {
#ifdef __APPLE__
        malloc_statistics_t st;
        malloc_zone_statistics(nullptr, &st);
        return st.size_in_use;
#else
        return 0;
#endif
    }
    uint64_t resident() const {
        if (!g_xbox_mem_offset) return 0;
        const long page = sysconf(_SC_PAGESIZE);
        uint8_t* lo = reinterpret_cast<uint8_t*>(g_xbox_mem_offset) + 0x10000;
        const size_t len = window - 0x10000;
#ifdef __APPLE__
        std::vector<char> v((len + page - 1) / page);   // macOS: char *vec
#else
        std::vector<unsigned char> v((len + page - 1) / page);   // Linux: unsigned char *vec
#endif
        if (mincore(reinterpret_cast<caddr_t>(lo), len, v.data()) != 0) return 0;
        uint64_t n = 0;
        for (auto c : v) n += (c & 1) ? 1 : 0;
        return n * static_cast<uint64_t>(page);
    }
    static double field(const std::string& s, const char* key) {
        const size_t p = s.find(key);
        return p == std::string::npos ? -1 : std::atof(s.c_str() + p + std::strlen(key));
    }
    void sample() {
        footprint_peak = std::max(footprint_peak, footprint());
        const uint64_t m = malloc_in_use();
        malloc_peak = std::max(malloc_peak, m);
        ngb::mem::ledger().set(ngb::mem::Sub::Heap, m);
        resident_peak = std::max(resident_peak, resident());
        if (renderer) {
            const std::string r = renderer();
            const double rings = field(r, "rings_mb="), tgt = field(r, "targets_mb=");
            if (rings >= 0) ngb::mem::ledger().set(ngb::mem::Sub::Rings, static_cast<uint64_t>(rings * 1048576.0));
            if (tgt >= 0) ngb::mem::ledger().set(ngb::mem::Sub::Targets, static_cast<uint64_t>(tgt * 1048576.0));
            const double tex = field(r, " tex_mb=");   // leading space: not vertex_mb=
            if (tex >= 0) ngb::mem::ledger().set(ngb::mem::Sub::Textures, static_cast<uint64_t>(tex * 1048576.0));
        }
        if (news_at_start < 0 && window_start_ms >= 0 && ngb::boot::guest_ms() >= window_start_ms) {
            news_at_start = static_cast<int64_t>(g_news.load(std::memory_order_relaxed));
            guest_ms_at_start = ngb::boot::guest_ms();
        }
    }
    void start() {
        th = std::thread([this] {
            while (!stop.load()) {
                sample();
                std::this_thread::sleep_for(std::chrono::milliseconds(every_ms));
            }
        });
    }
    void finish() {
        if (!every_ms) return;
        stop = true;
        if (th.joinable()) th.join();
        sample();
        const uint64_t news = g_news.load(std::memory_order_relaxed);
        const int64_t gms = ngb::boot::guest_ms();
        const double frames = news_at_start >= 0 ? (gms - guest_ms_at_start) / (1000.0 / 60.0) : 0;
        std::printf("%s\nmem_host: footprint_peak_mib=%.1f malloc_peak_mib=%.1f window_resident_peak_mib=%.1f "
                    "news_total=%llu news_per_frame_window=%.1f window_frames=%.0f\n",
                    ngb::mem::ledger().report().c_str(), footprint_peak / 1048576.0, malloc_peak / 1048576.0,
                    resident_peak / 1048576.0, (unsigned long long)news,
                    frames > 0 ? (news - static_cast<uint64_t>(news_at_start)) / frames : 0.0, frames);
    }
};
MemSampler g_mem;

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

// Load models (local pacing A/B, docs/perf/FRAME_PACING.md "async pusher pacing"): stand-ins for the console's longer
// frames, switched on with the real-time vblank and the Auto game speed at --realtime-from-ms (guest time), so a scene
// far into the script runs at console-like speed without playing the minutes before it in real time.
//   vblank-fixed:N      sleep N ms in the vblank service for every guest flip counted (the #214 throttle; the flip
//                       count is the NV2A model's, which the async pusher thread advances)
//   vblank-jitter:A:B   the same with a uniform random A..B ms per flip
//   guest-jitter:A:B    A..B ms per guest frame, paid in small sleeps at the lifted-code entry checkpoints spread
//                       over the next frame's own work (a slower CPU), not at the vblank
//   guest-stall:P:L     the guest thread stops for L ms (a sleep in the vblank service) once every P ms of real time:
//                       the console's long hitches (rc9, 773 s: 227 frames of 100 ms or more, up to 916 ms; ADR 0046)
//   render:A:B          the render thread takes A..B ms more per frame (sleep after decoding the flip's batch)
//   gpu:A:B             a GPU timeline of A..B ms per frame; the render thread waits for frame N-2 (N-2 fences, #209);
//                       the frame is shown when its GPU work is done
//   gpu-scale:F:M       the same timeline, each frame taking F times the GPU time the host measured for a recent flip
//                       (timestamp queries), at least M ms: a console GPU that follows the renderer's quality, so a
//                       closed-loop mode (NGB_STABLE30=1) sees its own steps
// --flip-log <csv>: one row per frame the render thread finished: wall ns it is shown at (GPU done for the gpu model),
// wall ns the render thread finished, the game-speed frames and ticks at that time.
namespace load {
struct Model {
    enum Kind { VblankFixed, VblankJitter, GuestJitter, GuestStall, Render, Gpu, GpuScale } kind;
    double a = 0, b = 0;
};
std::vector<Model> g_models;
int64_t g_from_ms = -1;
int g_apu_resume = -1;            // --apu-feed-resume-ms: frames written ahead before a held stream resumes
int g_apu_pace = 0;               // --apu-pace: 0 guest clock, 1 wall clock, 2 wall clock with feed holds (ADR 0043)
void (*g_on_realtime)() = nullptr;
std::atomic<bool> g_on{false};
std::FILE* g_flip_log = nullptr;
uint64_t g_rng = 0x9E3779B97F4A7C15ull;
double uni(uint64_t& r, double a, double b) {
    r ^= r << 13; r ^= r >> 7; r ^= r << 17;
    return a + (b - a) * static_cast<double>(r >> 11) * (1.0 / 9007199254740992.0);
}
int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void sleep_until(int64_t t) {
    const int64_t d = t - now_ns();
    if (d > 0) std::this_thread::sleep_for(std::chrono::nanoseconds(d));
}
bool parse(const std::string& v) {
    Model m{};
    const size_t c = v.find(':');
    const std::string k = v.substr(0, c);
    std::string rest = c == std::string::npos ? "" : v.substr(c + 1);
    const size_t c2 = rest.find(':');
    m.a = std::atof(rest.substr(0, c2).c_str());
    m.b = c2 == std::string::npos ? m.a : std::atof(rest.substr(c2 + 1).c_str());
    if (k == "vblank-fixed") m.kind = Model::VblankFixed;
    else if (k == "vblank-jitter") m.kind = Model::VblankJitter;
    else if (k == "guest-jitter") m.kind = Model::GuestJitter;
    else if (k == "guest-stall") m.kind = Model::GuestStall;
    else if (k == "render") m.kind = Model::Render;
    else if (k == "gpu") m.kind = Model::Gpu;
    else if (k == "gpu-scale") {
        m.kind = Model::GpuScale;
        if (c2 == std::string::npos) m.b = 0;   // no floor given
    }
    else return false;
    g_models.push_back(m);
    return true;
}
const Model* find(Model::Kind k) {
    for (const Model& m : g_models) if (m.kind == k) return &m;
    return nullptr;
}
// Guest thread state (vblank service and entry checkpoints run on it).
uint64_t g_last_flips = 0;
double g_owed_ns = 0, g_rate_ns = 0, g_acc_ns = 0;
uint64_t g_ckpts = 0, g_ckpts_frame = 1;
void on_entry() {
    if (!g_on.load(std::memory_order_relaxed)) return;
    ++g_ckpts;
    if (g_owed_ns <= 0) return;
    const double pay = g_rate_ns < g_owed_ns ? g_rate_ns : g_owed_ns;
    g_owed_ns -= pay;
    g_acc_ns += pay;
    if (g_acc_ns >= 500000) {  // sleeps of 0.5 ms or more (the sleep's own cost stays small)
        const int64_t t0 = now_ns();
        std::this_thread::sleep_for(std::chrono::nanoseconds(static_cast<int64_t>(g_acc_ns)));
        g_acc_ns -= static_cast<double>(now_ns() - t0);  // oversleep is credited
        if (g_acc_ns < -2e6) g_acc_ns = -2e6;
    }
}
// Vblank service (guest thread), after the probe's frame-log row.
void on_vblank(int64_t guest_ns) {
    if (!g_on.load(std::memory_order_relaxed)) {
        if (g_from_ms < 0 || guest_ns / 1000000 < g_from_ms) return;
        ngb::glue::VblankHooks h;
        h.realtime = true;
        ngb::glue::set_vblank_hooks(h);
        ngb::boot::set_game_speed_mode(ngb::rt::GameSpeedMode::Auto);
        g_last_flips = ngb::boot::live_counters().nv2a_flips;
        if (g_apu_pace) ngb::boot::apu_pace_wall_now(g_apu_pace == 2, g_apu_resume);
        g_on.store(true, std::memory_order_relaxed);
        if (g_on_realtime) g_on_realtime();
        return;
    }
    const uint64_t f = ngb::boot::live_counters().nv2a_flips;
    if (f <= g_last_flips) return;
    const uint64_t df = f - g_last_flips;
    g_last_flips = f;
    if (const Model* m = find(Model::VblankFixed)) std::this_thread::sleep_for(std::chrono::nanoseconds(int64_t(m->a * 1e6) * int64_t(df)));
    if (const Model* m = find(Model::VblankJitter))
        for (uint64_t i = 0; i < df; ++i) std::this_thread::sleep_for(std::chrono::nanoseconds(int64_t(uni(g_rng, m->a, m->b) * 1e6)));
    if (const Model* m = find(Model::GuestStall)) {
        static int64_t next = 0;
        const int64_t t = now_ns();
        if (!next) next = t + int64_t(m->a * 1e6);
        if (t >= next) {
            std::this_thread::sleep_for(std::chrono::nanoseconds(int64_t(m->b * 1e6)));
            next = now_ns() + int64_t(m->a * 1e6);
        }
    }
    if (const Model* m = find(Model::GuestJitter)) {
        for (uint64_t i = 0; i < df; ++i) g_owed_ns += uni(g_rng, m->a, m->b) * 1e6;
        if (g_owed_ns > 4 * m->b * 1e6) g_owed_ns = 4 * m->b * 1e6;  // a stall is not paid back for seconds
        g_ckpts_frame = g_ckpts > 0 ? g_ckpts : 1;  // checkpoints the last frame ran: spread over as many
        g_ckpts = 0;
        g_rate_ns = g_owed_ns / static_cast<double>(g_ckpts_frame) * 1.25;  // paid by ~80 % of the next frame
    }
}
// Render thread, after a flip's batch.
uint64_t g_rrng = 0xD1B54A32D192ED03ull;
int64_t g_gpu_done[4] = {0, 0, 0, 0};
uint64_t g_gpu_n = 0;
void on_flip() {
    const int64_t done = now_ns();
    int64_t shown = done;
    if (g_on.load(std::memory_order_relaxed)) {
        if (const Model* m = find(Model::Render)) {
            sleep_until(done + int64_t(uni(g_rrng, m->a, m->b) * 1e6));
            shown = now_ns();
        }
        if (const Model* m = find(Model::Gpu)) {
            const int64_t sub = now_ns(), prev = g_gpu_done[(g_gpu_n + 3) & 3];
            const int64_t fin = (sub > prev ? sub : prev) + int64_t(uni(g_rrng, m->a, m->b) * 1e6);
            g_gpu_done[g_gpu_n & 3] = fin;
            if (g_gpu_n >= 2) sleep_until(g_gpu_done[(g_gpu_n + 2) & 3]);  // frame N-2's fence
            ++g_gpu_n;
            shown = fin;
        }
        double gpu_model_ms = 0;
        if (const Model* m = find(Model::GpuScale)) {
            gpu_model_ms = std::max(m->b, m->a * ngb::pgraph::host_flip_gpu_ms());
            const int64_t sub = now_ns(), prev = g_gpu_done[(g_gpu_n + 3) & 3];
            const int64_t fin = (sub > prev ? sub : prev) + int64_t(gpu_model_ms * 1e6);
            g_gpu_done[g_gpu_n & 3] = fin;
            if (g_gpu_n >= 2) sleep_until(g_gpu_done[(g_gpu_n + 2) & 3]);  // frame N-2's fence
            ++g_gpu_n;
            shown = fin;
        }
        // Stable 30 on the harness: one sample per shown frame, on the display's 60 Hz grid as the console's vsync-locked
        // presenter shows it (a frame is on screen from the first vblank after it is done).
        static const bool s30 = [] { const char* e = std::getenv("NGB_STABLE30"); return e && e[0] == '1'; }();
        if (s30) {
            static int64_t prev_vbl = 0;
            constexpr int64_t kVbl = 16666667;
            const int64_t vbl = (shown + kVbl - 1) / kVbl;
            if (prev_vbl && vbl > prev_vbl) ngb::pgraph::stable30_host_frame((vbl - prev_vbl) * (kVbl / 1e6), 0, gpu_model_ms);
            if (vbl > prev_vbl) prev_vbl = vbl;
        }
    }
    if (g_flip_log && g_on.load(std::memory_order_relaxed)) {
        uint64_t f = 0, t = 0;
        uint32_t n = 0;
        ngb::boot::game_speed_counters(&f, &t, &n);
        std::fprintf(g_flip_log, "%lld,%lld,%llu,%llu,%u\n", (long long)shown, (long long)now_ns(), (unsigned long long)f,
                     (unsigned long long)t, n);
        static unsigned rows = 0;
        if (++rows % 60 == 0) std::fflush(g_flip_log);
    }
}
}  // namespace load

int main(int argc, char** argv) {
    constexpr int kMaxRelaunch = 3;
    const int relaunches = std::getenv("NGB_RELAUNCH") ? std::atoi(std::getenv("NGB_RELAUNCH")) : 0;
    const auto open_mode = relaunches ? std::ios::app : std::ios::trunc;
    ngb::boot::BootOptions o;
    bool crash_handler = std::getenv("NGB_CRASH_HANDLER") && std::strcmp(std::getenv("NGB_CRASH_HANDLER"), "0") != 0;
    std::string log_path;
    std::string audio_wav;      // --audio-wav <file>: the mixed output as a WAV (local only, ADR 0027)
    bool audio_out = false;     // --audio-out: play through CoreAudio (macOS)
    std::string audio_dev_wav;  // --audio-device-wav <file>: a simulated real-time device, recorded (local only)
    unsigned frames_every = 0;  // --frames N: render through PGRAPH and write every Nth presented frame (local only)
    // --frames-from-ms T: start that renderer only at guest time T (the run before it is several times faster; state
    // set before T is not seen, so the first frames after it can be incomplete). Local triage.
    int64_t frames_from_ms = 0;
    std::string prewarm_from;  // --prewarm-from <recipes file>: pipeline recipes merged into the startup prewarm (local, game-derived)
    bool boot_times = false;  // --boot-times: stderr "[bt]" lines with the host epoch ms of the first vblank, flip and every 100th flip
    // --deterministic-capture: the frame and audio captures become a function of the guest alone (equality A/Bs of
    // codegen changes, e.g. the intro movie): the audio is mixed on the guest thread at each APU frame (it otherwise
    // reads guest RAM from the audio thread whenever that runs) and a flip waits for the render thread without the
    // 50 ms bound (it otherwise lets the guest overwrite texture memory the render thread has not read yet).
    bool det_capture = false;
    std::string renderer = "vulkan";   // --renderer vulkan|dk-shim (dk-shim: harness builds with NGB_HOST_DKSHIM)
    // --frame-log <csv> (ADR 0038, local): one row per vblank from --frame-log-from-ms: guest ms, CPU ns of the guest
    // thread since the previous row, CPU ns of the whole process since the previous row (the difference is the render,
    // audio and pusher threads). The stability suite turns these into estimated frame times; no game data in the file.
    std::string frame_log_path;
    unsigned prefill_z_n = std::getenv("NGB_HOST_PREFILL_Z") ? static_cast<unsigned>(std::atoi(std::getenv("NGB_HOST_PREFILL_Z"))) : 0;
    std::string io_model_text = std::getenv("NGB_HOST_IO_MODEL") ? std::getenv("NGB_HOST_IO_MODEL") : "";  // --io-model overrides
    int64_t frame_log_from_ms = 0;
    unsigned overlay_chord_frame = 0;  // --overlay-chord-frame K: hold Minus+R from presented frame K (overlay check)
    unsigned prof_hz = 0;   // --profile
    std::string prof_out;   // --profile-out <file>: default stderr
    bool event_trace = false;   // --event-trace: event rings + stall watchdog on the profiler's sampler (STALL_* lines)
    std::string event_out;      // --event-trace-out <file>: default with the PROF output
    std::string prof_raw;   // --profile-raw <file>
    unsigned cpu_slow = 0;  // --cpu-slow N
    std::string frames_dir = std::string(std::getenv("HOME") ? std::getenv("HOME") : "") + "/ngb-local/host-boot/frames";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (a == "--xbe" && v) o.xbe_path = argv[++i];
        else if (a == "--root" && v) o.root = argv[++i];
        else if (a == "--time-limit-ms" && v) o.time_limit_ns = std::atoll(argv[++i]) * 1000000ll;
        else if (a == "--log" && v) log_path = argv[++i];
        else if (a == "--xbox-language" && v) o.xbox_language = static_cast<uint32_t>(std::atoi(argv[++i]));  // 1..9 (XC_LANGUAGE)
        else if (a == "--xbox-video-flags" && v) o.xbox_video_flags = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));  // XC_VIDEO, 0x10000 = widescreen
        else if (a == "--no-fault-handler") o.fault_handler = false;
        // The console's memory layout (Horizon): no reserved 4 GiB guest space and no fault handler, kshim's window only.
        else if (a == "--console-memory") o.guest_space = o.fault_handler = false;
        else if (a == "--input-script" && v) setenv("NGB_INPUT_SCRIPT", argv[++i], 1);
        else if (a == "--pusher" && v) {  // ADR 0033: where the NV2A push-buffer parse runs; overrides NGB_PUSHER
            const std::string m = argv[++i];
            if (m != "sync" && m != "async") {
                std::fprintf(stderr, "--pusher: expected sync or async, got %s\n", m.c_str());
                return 2;
            }
            o.pusher.mode = ngb::dev::parse_pusher_mode(m.c_str());
            o.pusher_set = true;
        }
        else if (a == "--game-speed" && v) {  // ADR 0040: off | measure | auto | lock30
            const std::string m = argv[++i];
            o.game_speed.mode = m == "measure" ? ngb::rt::GameSpeedMode::Measure : m == "auto" ? ngb::rt::GameSpeedMode::Auto
                              : m == "lock30" ? ngb::rt::GameSpeedMode::Lock30 : ngb::rt::GameSpeedMode::Off;
        }
        else if (a == "--realtime") {  // ADR 0031/0040: the game NRO's real-time vblank (wall clock) instead of free-running
            ngb::glue::VblankHooks h;
            h.realtime = true;
            ngb::glue::set_vblank_hooks(h);
        }
        else if (a == "--game-speed-interval-one") o.game_speed.up_frames = 1 << 30;  // ADR 0040 A/B: never ask for interval two
        else if (a == "--throttle-flip-ms" && v) o.throttle_flip_ns = std::atoll(argv[++i]) * 1000000ll;  // ADR 0040 A/B
        else if (a == "--realtime-from-ms" && v) load::g_from_ms = std::atoll(argv[++i]);
        else if (a == "--load" && v) {
            if (!load::parse(argv[++i])) {
                std::fprintf(stderr, "--load: unknown model %s\n", argv[i]);
                return 2;
            }
        }
        else if (a == "--flip-log" && v) {
            load::g_flip_log = std::fopen(argv[++i], "w");
            if (!load::g_flip_log) return 2;
            std::fputs("shown_ns,done_ns,gs_frames,gs_ticks,ticks_now\n", load::g_flip_log);
        }
        else if (a == "--frames" && v) frames_every = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (a == "--frames-from-ms" && v) frames_from_ms = std::atoll(argv[++i]);
        else if (a == "--overlay-chord-frame" && v) overlay_chord_frame = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (a == "--boot-times") boot_times = true;
        else if (a == "--deterministic-capture") det_capture = true;
        else if (a == "--renderer" && v) renderer = argv[++i];
        else if (a == "--frame-log" && v) frame_log_path = argv[++i];
        else if (a == "--io-model" && v) io_model_text = argv[++i];
        else if (a == "--prefill-z" && v) prefill_z_n = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (a == "--frame-log-from-ms" && v) frame_log_from_ms = std::atoll(argv[++i]);
        else if (a == "--prewarm-from" && v) prewarm_from = argv[++i];
        else if (a == "--frames-dir" && v) frames_dir = argv[++i];
        else if (a == "--no-entry-checkpoints") o.entry_checkpoints = false;
        else if (a == "--perf-window-ms" && v) o.perf_window_ns = std::atoll(argv[++i]) * 1000000ll;
        else if (a == "--crash-handler") crash_handler = true;
        else if (a == "--audio-wav" && v) audio_wav = argv[++i];
        else if (a == "--audio-out") audio_out = true;
        else if (a == "--audio-device-wav" && v) audio_dev_wav = argv[++i];
        else if (a == "--apu-feed-resume-ms" && v) load::g_apu_resume = std::atoi(argv[++i]) * 48;
        else if (a == "--apu-pace" && v) {  // at --realtime-from-ms: guest | wall | wall-hold (ADR 0039 / 0043)
            const std::string m = argv[++i];
            load::g_apu_pace = m == "wall" ? 1 : m == "wall-hold" ? 2 : 0;
        }
        else if (a == "--mem-sample-ms" && v) g_mem.every_ms = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (a == "--audio-timeline" && v) g_audio.timeline_path = argv[++i];
        else if (a == "--profile") {
            // Self-profiler, same PROF/HOT/WORST output as the console (docs/perf/PROFILER.md). Optional rate in Hz.
            prof_hz = (v && std::atoi(v) > 0) ? static_cast<unsigned>(std::atoi(argv[++i])) : 500;
        }
        else if (a == "--profile-out" && v) prof_out = argv[++i];
        else if (a == "--event-trace") event_trace = true;
        else if (a == "--event-trace-out" && v) { event_trace = true; event_out = argv[++i]; }
        // rc11 stall trace (docs/perf/STALL_TRACE.md), with --profile: every sample as a line (scripts/stall-trace reads
        // it), and a CPU-speed model that runs the guest, decoding and record threads at 1/N speed.
        else if (a == "--profile-raw" && v) prof_raw = argv[++i];
        else if (a == "--cpu-slow" && v) cpu_slow = static_cast<unsigned>(std::atoi(argv[++i]));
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
                                 "[--log <file>] [--no-fault-handler] [--console-memory] [--crash-handler] [--dump va,...] "
                                 "[--frames N [--frames-dir <dir>] [--frames-from-ms T] [--overlay-chord-frame K] [--renderer vulkan|dk-shim]] [--sample-ms N] "
                                 "[--input-script <file>] [--timeline <file>] [--audio-wav <file>] [--audio-out] "
                                 "[--audio-timeline <csv>] [--perf-window-ms N] [--pusher sync|async] [--prewarm-from <recipes file>] "
                                 "[--io-model <spec>] [--prefill-z N] [--deterministic-capture] [--frame-log <csv> [--frame-log-from-ms N]] [--realtime] [--game-speed off|measure|auto|lock30] [--throttle-flip-ms N] "
                                 "[--realtime-from-ms T --load vblank-fixed:N|vblank-jitter:A:B|guest-jitter:A:B|guest-stall:P:L|render:A:B|gpu:A:B ...] [--flip-log <csv>]\n", argv[0]);
            return 2;
        }
    }
    if (o.xbe_path.empty() || o.root.empty()) {
        std::fprintf(stderr, "--xbe and --root are required\n");
        return 2;
    }
    // The non-blocking I/O completion point (NGB_IO_NONBLOCK, file_io.cpp) completes reads at a guest time that
    // depends on host timing: never in a capture that must be a function of the guest alone.
    // ...and the scheduler's wait for a busy async pusher gives up on progress alone, never on the wall clock (a host
    // under load starved the pusher past the 2 s budget once and moved guest time at the chapter card: rc12 lane T).
    o.deterministic_device = det_capture;
    if (det_capture && std::getenv("NGB_IO_NONBLOCK")) {
        std::fprintf(stderr, "--deterministic-capture: NGB_IO_NONBLOCK ignored (completion timing would depend on the host)\n");
        setenv("NGB_IO_NONBLOCK", "0", 1);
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
    if (prefill_z_n) {
        std::string m;
        if (!prefill_z(o.root, prefill_z_n, m)) {
            std::fprintf(stderr, "--prefill-z: %s\n", m.c_str());
            return 2;
        }
        std::fprintf(stderr, "prefill-z: %s\n", m.c_str());
    }
    // Slow-storage model and open-sequence recorder (io_model_vfs.hpp): both local, both off by default; with neither
    // set no decorator is installed and the run is identical to one without this code.
    {
        ngb::hostboot::IoModelSpec io_spec;
        std::string err;
        if (!ngb::hostboot::parse_io_model(io_model_text, io_spec, err)) {
            std::fprintf(stderr, "--io-model: %s\n", err.c_str());
            return 2;
        }
        const char* tp = std::getenv("NGB_HOST_IO_TRACE");
        std::string io_trace = tp ? relaunch_suffixed(tp, relaunches) : "";
        if (!io_trace.empty() && inside_git_checkout(io_trace)) {
            std::fprintf(stderr, "NGB_HOST_IO_TRACE: refused inside a git checkout (the trace names game files); keep it under ~/ngb-local\n");
            return 2;
        }
        if (io_spec.on || !io_trace.empty()) {
            std::fprintf(stderr, "io-model: %s, trace %s\n", io_spec.on ? io_model_text.c_str() : "off", io_trace.empty() ? "off" : "on");
            std::string game_prefix = o.root;
            while (!game_prefix.empty() && game_prefix.back() == '/') game_prefix.pop_back();
            game_prefix += "/game";
            o.vfs_wrap = [io_spec, io_trace, relaunches, game_prefix](ngb::kshim::IVfs& inner, const ngb::boot::VfsHooks& h) {
                std::FILE* tf = nullptr;
                if (!io_trace.empty() && !(tf = std::fopen(io_trace.c_str(), relaunches ? "a" : "w")))
                    std::fprintf(stderr, "NGB_HOST_IO_TRACE: cannot write %s\n", io_trace.c_str());
                ngb::hostboot::IoHooks hk;
                hk.on_guest_thread = h.on_guest_thread;
                hk.guest_ns = h.guest_ns;
                hk.charge_guest = h.charge_guest;
                return std::unique_ptr<ngb::kshim::IVfs>(new ngb::hostboot::IoModelVfs(inner, io_spec, std::move(hk), tf, game_prefix));
            };
        }
    }
    if (!frame_log_path.empty()) {
        static std::FILE* fl = std::fopen(frame_log_path.c_str(), "w");
        if (!fl) {
            std::fprintf(stderr, "--frame-log: cannot open %s\n", frame_log_path.c_str());
            return 2;
        }
        std::fputs("guest_ms,guest_cpu_ns,process_cpu_ns,wall_ns,gs_frames,gs_ticks,flips,vblanks\n", fl);
        static int64_t from_ms = frame_log_from_ms;
        o.vblank_probe = [](int64_t guest_ns) {
            static uint64_t last_g = 0, last_p = 0, rows = 0;
            if (guest_ns / 1000000 < from_ms) return;
            auto cpu = [](clockid_t c) {
                timespec ts{};
                clock_gettime(c, &ts);
                return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
            };
            const uint64_t g = cpu(CLOCK_THREAD_CPUTIME_ID), p = cpu(CLOCK_PROCESS_CPUTIME_ID);
            uint64_t gsf = 0, gst = 0;
            uint32_t gsn = 0;
            ngb::boot::game_speed_counters(&gsf, &gst, &gsn);
            const ngb::boot::LiveCounters lc = ngb::boot::live_counters();
            if (rows++) std::fprintf(fl, "%lld,%llu,%llu,%lld,%llu,%llu,%llu,%llu\n", (long long)(guest_ns / 1000000),
                                     (unsigned long long)(g - last_g), (unsigned long long)(p - last_p),
                                     (long long)load::now_ns(), (unsigned long long)gsf, (unsigned long long)gst,
                                     (unsigned long long)lc.nv2a_flips, (unsigned long long)lc.vblanks);
            last_g = g;
            last_p = p;
            if (rows % 120 == 0) std::fflush(fl);
        };
    }
    if (load::g_from_ms >= 0) {
        // Load models (above): after the frame-log row, on the guest thread at every vblank.
        std::function<void(int64_t)> prev = o.vblank_probe;
        o.vblank_probe = [prev](int64_t guest_ns) {
            if (prev) prev(guest_ns);
            load::on_vblank(guest_ns);
        };
        if (load::find(load::Model::GuestJitter)) o.entry_probe = &load::on_entry;
#ifdef NGB_HOST_PGRAPH
        ngb::pgraph::set_flip_probe(&load::on_flip);
#endif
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
        fo.flip_wait_ms = det_capture ? 600000 : 50;
        fo.overlay_chord_frame = overlay_chord_frame;
        fo.prewarm_from = prewarm_from;
        if (renderer == "dk-shim") {
#ifdef NGB_HOST_DKSHIM
            fo.open_native = ngb::hostboot::open_dk_shim;
#else
            std::fprintf(stderr, "--renderer dk-shim: this harness was built without the deko3d stand-in (NGB_HOST_DKSHIM=0)\n");
            return 2;
#endif
        } else if (renderer != "vulkan") {
            std::fprintf(stderr, "--renderer: vulkan or dk-shim\n");
            return 2;
        }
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
    if (!audio_wav.empty() || audio_out || !audio_dev_wav.empty() || !g_audio.timeline_path.empty()) {
        audio_wav = relaunch_suffixed(audio_wav, relaunches);
        g_audio.timeline_path = relaunch_suffixed(g_audio.timeline_path, relaunches);
        for (const std::string* p : {&audio_wav, &g_audio.timeline_path, &audio_dev_wav}) {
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
            g_audio.ring.reset(new ngb::platform::AudioRing(9600));
            g_audio.pacer.reset(new ngb::platform::AudioPacer(*g_audio.ring, pacer_config_from_env()));
            g_audio.ring_sink.reset(new ngb::platform::RingSink(*g_audio.ring));
            std::string err;
            if (!g_audio.out.start(g_audio.pacer.get(), &err)) {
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
        if (!audio_dev_wav.empty() && !audio_out) {
            if (!g_audio.dev_wav.open(audio_dev_wav)) {
                std::fprintf(stderr, "audio: cannot write %s\n", audio_dev_wav.c_str());
                return 2;
            }
            g_audio.ring.reset(new ngb::platform::AudioRing(9600));
            g_audio.pacer.reset(new ngb::platform::AudioPacer(*g_audio.ring, pacer_config_from_env()));
            g_audio.ring_sink.reset(new ngb::platform::RingSink(*g_audio.ring, 0));
            g_audio.tee.reset(new ngb::platform::TeeSink(sink, g_audio.ring_sink.get()));
            sink = g_audio.tee.get();
            load::g_on_realtime = [] { g_audio.start_device(); };
        }
        static ngb::platform::NullSink null_sink;
        ngb::dev::ApuAudio::Options ao;
        ao.apply(ngb::dev::ApuAbFlags::from_env());  // NGB_APU_SCALAR / NGB_APU_BINS / NGB_APU_SRC, default off
        ao.synchronous = det_capture && !audio_out;
        g_audio.engine.reset(new ngb::dev::ApuAudio(sink ? sink : &null_sink, ao));
        ngb::dev::set_apu_voice_tap(g_audio.engine.get());
        g_audio.engine->start();
    }
    if (g_mem.every_ms) {
        g_mem.window = o.window;
        g_mem.window_start_ms = o.perf_window_ns >= 0 ? o.perf_window_ns / 1000000 : -1;
#ifdef NGB_HOST_PGRAPH
        if (frames_every) g_mem.renderer = []() { return frames_ready && frames ? frames->summary() : std::string(); };
#endif
        g_mem.start();
    }
    if (boot_times) {
        // Wall-clock stamps (host epoch ms, steady) for docs/perf/BOOT_TIME.md; a wrapper subtracts its own start time.
        std::thread([]() {
            auto epoch_ms = []() {
                return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count() / 1000.0;
            };
            std::fprintf(stderr, "[bt] main epoch_ms=%.3f\n", epoch_ms());
            uint64_t next_flip = 1, vb_seen = 0;
            for (;;) {
                uint64_t f = 0, v = 0;
                ngb::boot::nv2a_progress(&f, &v);
                if (!vb_seen && v) { vb_seen = v; std::fprintf(stderr, "[bt] first_vblank epoch_ms=%.3f guest_ms=%lld\n", epoch_ms(), (long long)ngb::boot::guest_ms()); }
                if (f >= next_flip) {
                    std::fprintf(stderr, "[bt] flip %llu epoch_ms=%.3f guest_ms=%lld\n", (unsigned long long)f, epoch_ms(), (long long)ngb::boot::guest_ms());
                    next_flip = next_flip == 1 ? 10 : f + 90;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
        }).detach();
    }
    ngb::boot::BootReport r;
    std::unique_ptr<ngb::prof::Profiler> profiler;
    std::unique_ptr<ngb::prof::Sampler> sampler;
    std::FILE* rf = nullptr;   // --profile-raw
    std::unique_ptr<ngb::etrace::Watchdog> watch;
    if (event_trace && !prof_hz) prof_hz = 500;   // the watchdog runs on the profiler's sampling thread
#if !defined(__APPLE__)
    if (prof_hz) {   // the host pc source (prof_sampler.cpp) is macOS only
        std::fprintf(stderr, "--profile: the host pc sampler is macOS only; ignored\n");
        prof_hz = 0;
    }
#endif
    if (prof_hz) {
        // The guest runs on this thread (fibers), so its pc is this thread's pc.
        ngb::prof::Config pc;
        pc.hz = prof_hz;
        pc.source = "pc";
        profiler.reset(new ngb::prof::Profiler(pc));
#if defined(__APPLE__)
        sampler.reset(new ngb::prof::Sampler(*profiler, ngb::prof::make_host_pc_source(pthread_self())));
        if (!prof_raw.empty()) {
            rf = std::fopen(prof_raw.c_str(), "w");
            if (!rf) {
                std::fprintf(stderr, "--profile-raw: cannot open %s\n", prof_raw.c_str());
                return 2;
            }
            std::fputs("# t_us guest render record io_worker prefetch compile compile_urgent guest_flips presents pc\n", rf);
            sampler->set_raw(rf);
        }
        if (cpu_slow > 1) {
            // With --realtime-from-ms the CPU model starts with the real-time window, like the load models: the minutes
            // before it run at host speed.
            auto hold = ngb::prof::make_host_hold(pthread_self());
            if (load::g_from_ms >= 0 && hold)
                sampler->set_cpu_model(cpu_slow, [hold](unsigned mask, std::int64_t ns) {
                    if (load::g_on.load(std::memory_order_relaxed)) hold(mask, ns);
                });
            else
                sampler->set_cpu_model(cpu_slow, hold);
        }
        if (event_trace && ngb::etrace::enable()) {
            // The guest runs on this thread: its CPU time (Mach, microseconds) tells on-CPU from off-CPU in a stall.
            static thread_act_t guest_port = pthread_mach_thread_np(pthread_self());
            ngb::etrace::g_guest_cpu_ns.store(+[]() -> std::int64_t {
                thread_basic_info_data_t bi;
                mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
                if (thread_info(guest_port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&bi), &n) != KERN_SUCCESS) return -1;
                return (static_cast<std::int64_t>(bi.user_time.seconds + bi.system_time.seconds) * 1000000 +
                        bi.user_time.microseconds + bi.system_time.microseconds) * 1000;
            });
            watch.reset(new ngb::etrace::Watchdog());
            ngb::etrace::Watchdog* w = watch.get();
            sampler->set_tick_hook([w](std::int64_t t, std::uint32_t pc) { w->feed(ngb::etrace::sample_now(t, pc)); });
        }
        sampler->start();
#endif
    }
    const int rc = ngb::boot::run(o, r);
    if (sampler) {
        sampler->stop();
        if (watch) {
            watch->finish(ngb::etrace::now_ns());
            ngb::etrace::disable();
            const std::string st = watch->take_output();
            if (event_out.empty()) std::fputs(st.c_str(), stderr);
            else if (FILE* ef = std::fopen(event_out.c_str(), "w")) { std::fputs(st.c_str(), ef); std::fclose(ef); }
        }
        if (rf) std::fclose(rf);
        profiler->finish(sampler->now_ms());
        const std::string txt = profiler->take_output() + sampler->cost_line();
        if (prof_out.empty()) std::fputs(txt.c_str(), stderr);
        else if (FILE* pf = std::fopen(prof_out.c_str(), "w")) { std::fputs(txt.c_str(), pf); std::fclose(pf); }
    }
    g_mem.finish();
    g_audio.finish();
    std::printf("%s\n", ngb::boot::format_report(r).c_str());
    // Pusher and pacing counters, as the console's PUSHER and pacing diag lines (ADR 0041 A/Bs): device-lock contention,
    // the real-time anchor's re-anchors and waits, the game-speed ticks.
    {
        const ngb::glue::VblankClock vc = ngb::glue::vblank_clock();
        uint64_t gs_frames = 0, gs_ticks = 0;
        uint32_t gs_now = 0;
        ngb::boot::game_speed_counters(&gs_frames, &gs_ticks, &gs_now);
        std::printf("pusher: %s\npacing: vblanks=%llu reanchors=%llu vblank_waited_ms=%.1f game_speed_frames=%llu game_speed_ticks=%llu\n",
                    ngb::boot::pusher_live_summary().c_str(), (unsigned long long)vc.count, (unsigned long long)vc.reanchors,
                    vc.waited_ns / 1e6, (unsigned long long)gs_frames, (unsigned long long)gs_ticks);
    }
#ifdef NGB_HOST_PGRAPH
    if (frames_ready && frames) {
        frames->finish();   // _Exit below skips destructors: stop the render thread and save the pipeline cache
        std::printf("%s\n", frames->summary().c_str());
#ifdef NGB_HOST_DKSHIM
        if (renderer == "dk-shim") std::printf("%s\n", ngb::hostboot::dk_shim_summary().c_str());
#endif
        // UNDER30 per scene class (docs/perf/UNDER30.md): the console diag's lines, from the same tap counters.
        // A fight input route (its file name contains "fight") reports its gameplay frames as cls=fight: the console has
        // no fight signal, the harness knows its route.
        const char* route = std::getenv("NGB_INPUT_SCRIPT");
        const char* base = route ? std::strrchr(route, '/') : nullptr;
        const bool fight_route = route && std::strstr(base ? base + 1 : route, "fight") != nullptr;
        std::fputs(frames->under30_lines("under30: ", fight_route).c_str(), stdout);
    }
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
    ngb::mv::report();
    // Final diagnostics (threads and their waits, device accesses, recent faults) to stderr: local only.
    std::fprintf(stderr, "final summary\n%s", ngb::boot::live_summary().c_str());
    std::fflush(stdout);
#if defined(NGB_PGO_TRAIN) && NGB_PGO_TRAIN
    __gcov_dump();
#endif
    std::_Exit(rc);  // guest fibers may be parked mid-call: skip destructors
}
