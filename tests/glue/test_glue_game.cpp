// SPDX-License-Identifier: GPL-3.0-or-later
// A synthetic "typical game" on the kernel shim + real scheduler, written as C++ state machines standing in for
// recompiled guest threads (no game code, no game data):
//   main    (base 8)  game logic at 60 Hz, level loads with a loading screen that keeps rendering, sound triggers
//                     under the audio critical section, suspends audio while paused, boosts the loader while
//                     streaming, save at the end, quits, joins every thread and closes every handle;
//   render  (base 10) waits "frame ready" + the vblank event (60 Hz device interrupt via a DPC), submits, signals
//                     "frame done";
//   audio   (prio 15) a periodic synchronization KTIMER (5 ms) with a guest KDPC, mixes under a critical section;
//   loader  (base 7)  file I/O through the path mapper and the in-memory VFS (NtCreateFile/NtReadFile with an
//                     I/O event), producer side of a two-slot ring (semaphores);
//   decoder (base 9)  consumer side, checksums every chunk, signals "level loaded";
//   saver   (base 8)  short-lived, writes the save file, exits with PsTerminateSystemThread.
// Asserts: frame pacing locked to vblank, audio cadence, checksums of what was streamed, timeouts seen by the
// loading screen, identical traces on repeat and across the two fiber backends, and leak-free handle, object,
// pool, guest-stack and glue tables.
#include <algorithm>
#include <cstring>

#include "glue_test.hpp"
#include "trace.hpp"

using namespace gt;

namespace {

constexpr uint32_t kChunk = 0x1000;
constexpr uint32_t kSlots = 2;
constexpr int kPlayFrames = 60;
constexpr int64_t kVblankNs = 16'666'667;  // 60 Hz

std::string level_bytes(int level, uint32_t size) {
    std::string s(size, '\0');
    uint32_t x = 0x9E3779B9u * static_cast<uint32_t>(level);
    for (uint32_t i = 0; i < size; ++i) {
        x = x * 1664525u + 1013904223u;
        s[i] = static_cast<char>(x >> 24);
    }
    return s;
}

uint32_t fnv(const uint8_t* p, size_t n, uint32_t h = 2166136261u) {
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

struct Game {
    Env& e;
    Kernel& k;
    explicit Game(Env& env) : e(env), k(env.k) {}

    // Guest objects (handles unless noted).
    uint32_t ev_vblank = 0, ev_frame_ready = 0, ev_frame_done = 0, ev_quit = 0, ev_load_req = 0, ev_load_done = 0;
    uint32_t ev_decode_req = 0;
    uint32_t ev_io = 0, sem_free = 0, sem_filled = 0, mtx_assets = 0;
    uint32_t audio_cs = 0, audio_timer = 0, audio_dpc = 0;  // guest structures (VAs)
    uint32_t ring = 0, req_level = 0, req_size = 0, audio_ticks_va = 0;
    uint32_t h_render = 0, h_audio = 0, h_loader = 0, h_decoder = 0;
    uint32_t device_timer = 0;  // scheduler timer of the synthetic GPU (vblank interrupt)

    // Results.
    std::vector<uint64_t> frame_times;  // render submissions, interrupt time
    std::vector<uint32_t> checksums;
    int load_timeouts = 0, audio_mixes = 0, sound_triggers = 0, render_timeouts = 0;
    uint64_t audio_first = 0, audio_last = 0;
    int audio_dpcs = 0;
    bool paused_audio_ran = false;
    std::string save;

    // ---- the device side: vblank "interrupt" every 16.666667 ms, delivered as a DPC that sets the guest event ----
    static void vblank_isr(void* p) {
        Game* g = static_cast<Game*>(p);
        g->k.NtSetEvent(g->ev_vblank, 0);
    }

    uint32_t wait_any2(uint32_t a, uint32_t b, const int64_t* timeout = nullptr) {
        const uint32_t hv = e.buf(8);
        k.mem.wr32(hv, a);
        k.mem.wr32(hv + 4, b);
        return k.NtWaitForMultipleObjectsEx(2, hv, 1, 0, 0, timeout ? e.i64(*timeout) : 0);
    }

    // ---- render thread ----
    uint32_t render() {
        enum { WaitWork, WaitVblank, Submit, Done } s = WaitWork;
        for (;;) {
            switch (s) {
                case WaitWork:
                    s = wait_any2(ev_quit, ev_frame_ready) == st::WAIT_0 ? Done : WaitVblank;
                    break;
                case WaitVblank: {
                    const NTSTATUS w = k.NtWaitForSingleObject(ev_vblank, 0, e.i64(-ms100(100)));
                    if (w == st::TIMEOUT) ++render_timeouts;
                    s = Submit;
                    break;
                }
                case Submit:
                    e.s.consume(3'000'000);  // build and submit the push buffer
                    frame_times.push_back(e.a.interrupt_time());
                    k.NtSetEvent(ev_frame_done, 0);
                    s = WaitWork;
                    break;
                case Done:
                    return 0;
            }
        }
    }

    // ---- audio thread ----
    uint32_t audio() {
        k.KeSetPriorityThread(k.KeGetCurrentThread(), 15);  // time critical
        k.KeInitializeTimerEx(audio_timer, 1);
        k.KeSetTimerEx(audio_timer, -ms100(5), 5, audio_dpc);
        const uint32_t objs = e.buf(8);
        k.mem.wr32(objs, e.body(ev_quit));
        k.mem.wr32(objs + 4, audio_timer);
        for (;;) {
            const NTSTATUS w = k.KeWaitForMultipleObjects(2, objs, 1, 0, 0, 0, 0, 0);
            if (w == st::WAIT_0) break;
            if (!audio_first) audio_first = e.a.interrupt_time();
            audio_last = e.a.interrupt_time();
            k.RtlEnterCriticalSection(audio_cs);
            e.s.consume(300'000);  // mix 5 ms of audio
            ++audio_mixes;
            k.RtlLeaveCriticalSection(audio_cs);
            if (paused_flag) paused_audio_ran = true;
        }
        k.KeCancelTimer(audio_timer);
        return 0;
    }
    bool paused_flag = false;

    // ---- loader thread (producer) ----
    uint32_t loader() {
        const uint32_t ph = e.buf(4), iosb = e.buf(8), off = e.buf(8);
        for (;;) {
            if (wait_any2(ev_quit, ev_load_req) == st::WAIT_0) return 0;
            const uint32_t level = k.mem.rd32(req_level);
            CHECK(k.NtWaitForSingleObject(mtx_assets, 0, 0) == st::WAIT_0);  // asset table lock
            const std::string path = "\\Device\\CdRom0\\Media\\LEVEL" + std::to_string(level) + ".PAK";
            NTSTATUS s = k.NtCreateFile(ph, fa::GENERIC_READ | fa::SYNCHRONIZE, e.oa(path), iosb, 0, 0, 0, fa::OPEN,
                                        fa::NON_DIRECTORY_FILE);
            CHECK(s == st::SUCCESS);
            const uint32_t h = k.mem.rd32(ph);
            const uint32_t info = e.buf(24);
            CHECK(k.NtQueryInformationFile(h, iosb, info, 24, 5 /* FileStandardInformation */) == st::SUCCESS);
            const uint32_t size = k.mem.rd32(info + 8);  // EndOfFile.LowPart
            k.mem.wr32(req_size, size);
            k.NtReleaseMutant(mtx_assets, 0);
            for (uint32_t pos = 0, slot = 0; pos < size; pos += kChunk, slot = (slot + 1) % kSlots) {
                CHECK(k.NtWaitForSingleObject(sem_free, 0, 0) == st::WAIT_0);
                k.mem.wr64(off, pos);
                const uint32_t len = std::min(kChunk, size - pos);
                // The handle is not FILE_SYNCHRONOUS_IO_*: an overlapped read, completed from the I/O worker at a
                // guest-time point (ADR 0030 (m)); the event wait below is the completion, and the trace must still
                // be identical on repeat and across backends.
                const NTSTATUS rs = k.NtReadFile(h, ev_io, 0, 0, iosb, ring + slot * kChunk, len, off);
                CHECK(rs == st::SUCCESS || rs == st::PENDING);
                CHECK(k.NtWaitForSingleObject(ev_io, 0, 0) == st::WAIT_0);  // completion event
                CHECK(k.mem.rd32(iosb) == st::SUCCESS && k.mem.rd32(iosb + 4) == len);
                k.KeDelayExecutionThread(0, 0, e.i64(-ms100(2)));         // 2 ms of DVD latency per chunk
                k.KeStallExecutionProcessor(20);                           // a short busy wait, as drivers do
                CHECK(k.NtReleaseSemaphore(sem_filled, 1, 0) == st::SUCCESS);
            }
            CHECK(k.NtClose(h) == st::SUCCESS);
        }
    }

    // ---- decoder thread (consumer) ----
    uint32_t decoder() {
        std::vector<uint8_t> chunk(kChunk);
        for (;;) {
            if (wait_any2(ev_quit, ev_decode_req) == st::WAIT_0) return 0;
            uint32_t h = 2166136261u, got = 0, slot = 0;
            for (;;) {
                const int64_t poll = -ms100(1);
                const NTSTATUS w = wait_any2(ev_quit, sem_filled, &poll);
                if (w == st::WAIT_0) return 0;
                if (w == st::TIMEOUT) {
                    if (k.mem.rd32(req_size) && got >= k.mem.rd32(req_size)) break;
                    continue;
                }
                const uint32_t size = k.mem.rd32(req_size);
                const uint32_t len = std::min(kChunk, size - got);
                k.mem.read(ring + slot * kChunk, chunk.data(), len);
                h = fnv(chunk.data(), len, h);
                got += len;
                slot = (slot + 1) % kSlots;
                e.s.consume(200'000);  // decompress
                CHECK(k.NtReleaseSemaphore(sem_free, 1, 0) == st::SUCCESS);
                if (got >= size) break;
            }
            checksums.push_back(h);
            k.NtSetEvent(ev_load_done, 0);
        }
    }

    // ---- saver thread ----
    uint32_t saver() {
        const uint32_t ph = e.buf(4), iosb = e.buf(8), off = e.buf(8), data = e.buf(16);
        k.mem.write(data, "NGB-SAVE-0001", 13);
        const std::string tdata = "\\Device\\Harddisk0\\Partition1\\TDATA", dir = tdata + "\\4E470001";
        for (const std::string& d : {tdata, dir}) {
            CHECK(k.NtCreateFile(ph, fa::GENERIC_READ | fa::SYNCHRONIZE, e.oa(d), iosb, 0, 0, 0, fa::OPEN_IF,
                                 fa::DIRECTORY_FILE) == st::SUCCESS);
            k.NtClose(k.mem.rd32(ph));
        }
        CHECK(k.NtCreateFile(ph, fa::GENERIC_READ | fa::GENERIC_WRITE | fa::SYNCHRONIZE, e.oa(dir + "\\save.dat"), iosb,
                             0, 0, 0, fa::OVERWRITE_IF, fa::NON_DIRECTORY_FILE) == st::SUCCESS);
        k.mem.wr64(off, 0);
        CHECK(k.NtWriteFile(k.mem.rd32(ph), 0, 0, 0, iosb, data, 13, off) == st::SUCCESS);
        k.NtClose(k.mem.rd32(ph));
        k.PsTerminateSystemThread(0x5A5E);
        return 0;  // not reached
    }

    // ---- main thread: the game's state machine ----
    uint32_t main_thread(uint32_t fn_render, uint32_t fn_audio, uint32_t fn_loader, uint32_t fn_decoder,
                         uint32_t fn_saver, uint32_t fn_audio_dpc) {
        enum { Boot, StartLoad, Loading, Play, Pause, Quit } s = Boot;
        int level = 0, play_frames = 0, pause_frames = 0;
        for (;;) {
            switch (s) {
                case Boot: {
                    ev_vblank = e.event(1, 0);
                    ev_frame_ready = e.event(1, 0);
                    ev_frame_done = e.event(1, 0);
                    ev_quit = e.event(0, 0);
                    ev_load_req = e.event(1, 0);  // synchronization: one request, one load
                    ev_decode_req = e.event(1, 0);
                    ev_load_done = e.event(0, 0);
                    ev_io = e.event(1, 0);
                    sem_free = e.semaphore(kSlots, kSlots);
                    sem_filled = e.semaphore(0, kSlots);
                    mtx_assets = e.mutant(false);
                    audio_cs = e.buf(0x1C);
                    k.RtlInitializeCriticalSection(audio_cs);
                    audio_timer = e.buf(0x28);
                    audio_dpc = e.buf(0x1C);
                    k.KeInitializeDpc(audio_dpc, fn_audio_dpc, 0);
                    ring = e.buf(kSlots * kChunk);
                    req_level = e.buf(4);
                    req_size = e.buf(4);
                    audio_ticks_va = e.buf(4);
                    h_render = e.thread(fn_render, 0, true);
                    k.KeSetBasePriorityThread(e.body(h_render), 2);
                    h_audio = e.thread(fn_audio);
                    h_loader = e.thread(fn_loader, 0, true);
                    k.KeSetBasePriorityThread(e.body(h_loader), -1);
                    h_decoder = e.thread(fn_decoder, 0, true);
                    k.KeSetBasePriorityThread(e.body(h_decoder), 1);
                    const uint32_t prev = e.buf(4);
                    for (uint32_t h : {h_render, h_loader, h_decoder}) k.NtResumeThread(h, prev);
                    level = 1;
                    s = StartLoad;
                    break;
                }
                case StartLoad:
                    k.mem.wr32(req_level, static_cast<uint32_t>(level));
                    k.mem.wr32(req_size, 0);
                    k.NtClearEvent(ev_load_done);
                    if (level == 2) k.KeSetBasePriorityThread(e.body(h_loader), 4);  // stream faster in game
                    k.NtSetEvent(ev_decode_req, 0);
                    k.NtSetEvent(ev_load_req, 0);
                    s = Loading;
                    break;
                case Loading:
                case Play:
                case Pause: {
                    // One frame: logic, hand to render, wait for it (bounded), sound trigger now and then.
                    e.s.consume(4'000'000);
                    k.NtSetEvent(ev_frame_ready, 0);
                    if (k.NtWaitForSingleObject(ev_frame_done, 0, e.i64(-ms100(50))) == st::TIMEOUT) ++render_timeouts;
                    if (++sound_triggers % 7 == 0) {
                        k.RtlEnterCriticalSection(audio_cs);
                        e.s.consume(100'000);
                        k.RtlLeaveCriticalSection(audio_cs);
                    }
                    if (s == Loading) {
                        if (k.NtWaitForSingleObject(ev_load_done, 0, e.i64(0)) == st::TIMEOUT) {
                            ++load_timeouts;
                        } else {
                            if (level == 2) k.KeSetBasePriorityThread(e.body(h_loader), -1);
                            play_frames = 0;
                            s = Play;
                        }
                    } else if (s == Play) {
                        if (++play_frames == kPlayFrames) {
                            if (level == 1) {
                                s = Pause;  // the pause menu: audio suspended for 10 frames
                                uint32_t prev = 0;
                                const uint32_t pv = e.buf(4);
                                CHECK(k.NtSuspendThread(h_audio, pv) == st::SUCCESS);
                                prev = k.mem.rd32(pv);
                                CHECK(prev == 0);
                                paused_flag = true;
                                pause_frames = 0;
                            } else {
                                s = Quit;
                            }
                        }
                    } else if (++pause_frames == 10) {
                        paused_flag = false;
                        const uint32_t pv = e.buf(4);
                        CHECK(k.NtResumeThread(h_audio, pv) == st::SUCCESS && k.mem.rd32(pv) == 1);
                        level = 2;
                        s = StartLoad;
                    }
                    break;
                }
                case Quit: {
                    const uint32_t hs = e.thread(fn_saver);
                    CHECK(k.NtWaitForSingleObject(hs, 0, 0) == st::WAIT_0);
                    k.NtClose(hs);
                    k.NtSetEvent(ev_quit, 0);
                    const uint32_t hv = e.buf(16);
                    const uint32_t threads[4] = {h_render, h_audio, h_loader, h_decoder};
                    for (int i = 0; i < 4; ++i) k.mem.wr32(hv + 4 * i, threads[i]);
                    CHECK(k.NtWaitForMultipleObjectsEx(4, hv, 0 /* WaitAll */, 0, 0, e.i64(-ms100(1000))) == st::WAIT_0);
                    for (uint32_t h : {h_render, h_audio, h_loader, h_decoder, ev_vblank, ev_frame_ready, ev_frame_done,
                                       ev_quit, ev_load_req, ev_decode_req, ev_load_done, ev_io, sem_free, sem_filled, mtx_assets})
                        CHECK(k.NtClose(h) == st::SUCCESS);
                    return 0;
                }
            }
        }
    }
};

struct RunOut {
    bool ok = false;
    std::string csv, log;
    uint64_t hash = 0;
    size_t frames = 0;
};

RunOut run_game(BackendKind b) {
    RunOut out;
    Env e(b, nullptr);
    e.vfs.put_file("sd/game/default.xbe", "XBEH-synthetic");
    const std::string l1 = level_bytes(1, 5 * kChunk + 123), l2 = level_bytes(2, 40 * kChunk);
    e.vfs.put_file("sd/game/Media/level1.pak", l1);  // lower case on the host: the mapper resolves the case
    e.vfs.put_file("sd/game/Media/Level2.PAK", l2);
    e.vfs.read_only_prefixes.push_back("sd/game");
    const Env::Tables before = e.tables();

    Game g(e);
    const uint32_t fr = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) { return g.render(); });
    const uint32_t fa_ = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) { return g.audio(); });
    const uint32_t fl = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) { return g.loader(); });
    const uint32_t fd = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) { return g.decoder(); });
    const uint32_t fs = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) { return g.saver(); });
    const uint32_t fdpc = e.g.add([&](ngb_guest_ctx& c, const uint32_t*, uint32_t) {
        CHECK(c.kind == 1);
        ++g.audio_dpcs;
        e.k.mem.wr32(g.audio_ticks_va, e.k.mem.rd32(g.audio_ticks_va) + 1);
        return 0u;
    });
    // The GPU's vblank: a host device timer (not a guest object), as device emulation will raise it.
    CHECK(e.s.create_timer(false, &g.device_timer) == NGB_STATUS_SUCCESS);
    CHECK(e.s.set_timer_ns(g.device_timer, kVblankNs, kVblankNs, &Game::vblank_isr, &g) == NGB_STATUS_SUCCESS);

    const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
        return g.main_thread(fr, fa_, fl, fd, fs, fdpc);
    });
    e.s.close(g.device_timer);
    CHECK(r == RunResult::AllExited);

    // Frame pacing: each frame is submitted 3 ms (+ at most 1 ms of audio preemption) after a vblank, and
    // consecutive frames use consecutive vblanks (no frame missed across loads, pause, streaming and saving).
    CHECK(g.frame_times.size() >= static_cast<size_t>(2 * kPlayFrames + 10));
    int off_beat = 0;
    int64_t prev_vbl = -1;
    for (size_t i = 0; i < g.frame_times.size(); ++i) {
        const int64_t t_ns = static_cast<int64_t>(g.frame_times[i]) * 100 - 3'000'000 + 100;  // +100: 100 ns clock
        const int64_t vbl = t_ns / kVblankNs, late = t_ns - vbl * kVblankNs;
        if ((prev_vbl >= 0 && vbl != prev_vbl + 1) || late > 1'000'000) {
            if (++off_beat < 5) std::printf("  frame %zu: vblank %lld (previous %lld), %lld ns late\n", i,
                                            static_cast<long long>(vbl), static_cast<long long>(prev_vbl),
                                            static_cast<long long>(late));
        }
        prev_vbl = vbl;
    }
    CHECK(off_beat == 0);
    CHECK(g.render_timeouts == 0);
    // Loads: what the decoder saw is what the VFS holds; the loading screen kept polling (zero-timeout waits).
    CHECK(g.checksums.size() == 2);
    if (g.checksums.size() == 2) {
        CHECK(g.checksums[0] == fnv(reinterpret_cast<const uint8_t*>(l1.data()), l1.size()));
        CHECK(g.checksums[1] == fnv(reinterpret_cast<const uint8_t*>(l2.data()), l2.size()));
    }
    CHECK(g.load_timeouts > 0);
    // Audio: a 5 ms periodic timer with a DPC; no mixing while suspended in the pause menu.
    CHECK(g.audio_mixes > 100);
    CHECK(g.audio_dpcs >= g.audio_mixes);
    CHECK(!g.paused_audio_ran);
    CHECK(g.sound_triggers > 0);
    // Save written through the path mapper.
    std::string saved;
    CHECK(e.vfs.get_file("sd/saves/TDATA/4E470001/save.dat", saved) && saved == "NGB-SAVE-0001");
    CHECK(e.vfs.open_count() == 0);
    // Leak-free: every table back to its pre-boot state.
    const Env::Tables after = e.tables();
    if (!same_tables(before, after)) { print_tables("before", before); print_tables("after", after); }
    CHECK(same_tables(before, after));
    CHECK(e.g.bad_calls == 0 && e.g.ctx_mismatch == 0);
    CHECK(e.fatals.empty());
    for (const auto& m : e.errors) std::printf("  error: %s\n", m.c_str());
    CHECK(e.errors.empty());

    out.ok = r == RunResult::AllExited;
    out.csv = ngb::sched::to_csv(e.s.trace());
    out.hash = ngb::sched::trace_hash(e.s.trace().records());
    char line[160];
    std::snprintf(line, sizeof line, "frames %zu loads %zu/%08x/%08x load_polls %d mixes %d dpcs %d triggers %d",
                  g.frame_times.size(), g.checksums.size(), g.checksums.empty() ? 0 : g.checksums[0],
                  g.checksums.size() < 2 ? 0 : g.checksums[1], g.load_timeouts, g.audio_mixes, g.audio_dpcs,
                  g.sound_triggers);
    out.log = line;
    for (uint64_t t : g.frame_times) out.log += " " + std::to_string(t);
    out.frames = g.frame_times.size();
    return out;
}

}  // namespace

TEST(synthetic_game_runs_paced_and_leak_free) {
    FOR_EACH_BACKEND(b) {
        const RunOut r = run_game(b);
        CHECK(r.ok);
        std::printf("  %s: %s...\n", ngb::sched::to_string(b), r.log.substr(0, 90).c_str());
    }
}

TEST(synthetic_game_trace_is_identical_on_repeat_and_across_backends) {
    std::string ref_csv, ref_log;
    for (int rep = 0; rep < 2; ++rep) {
        FOR_EACH_BACKEND(b) {
            const RunOut r = run_game(b);
            CHECK(!r.csv.empty());
            if (ref_csv.empty()) {
                ref_csv = r.csv;
                ref_log = r.log;
                continue;
            }
            if (r.csv != ref_csv) {
                std::vector<ngb::sched::TraceRecord> a, c;
                ngb::sched::parse_csv(ref_csv, &a, nullptr);
                ngb::sched::parse_csv(r.csv, &c, nullptr);
                const auto cmp = ngb::sched::compare_traces(a, c, ngb::sched::CompareMode::Exact);
                std::printf("  %s rep %d: %s\n    a: %s\n    b: %s\n", ngb::sched::to_string(b), rep,
                            cmp.summary.c_str(), cmp.a_line.c_str(), cmp.b_line.c_str());
            }
            CHECK(r.csv == ref_csv);
            CHECK(r.log == ref_log);
        }
    }
}
