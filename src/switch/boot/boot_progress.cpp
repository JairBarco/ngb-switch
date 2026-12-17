// SPDX-License-Identifier: GPL-3.0-or-later
// Boot progress and stall watchdog (boot_progress.h).
#include "boot_progress.h"

#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace {

uint64_t steady_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

struct State {
    std::mutex mu;   // everything below, the file included
    uint64_t (*clock)() = &steady_ms;
    bool started = false;
    BootStage stage = BootStage::Start;
    uint64_t boot_start = 0, stage_start = 0, last_progress = 0;
    uint64_t last_tick_log = 0, ticks_unlogged = 0;
    uint64_t last_stall_log = 0;   // 0: no STALL logged since the last progress
    char detail[96] = {};
    FILE* f = nullptr;
    BootStallProbe probe = nullptr;

    std::mutex wd_mu;   // watchdog thread lifetime
    std::condition_variable wd_cv;
    std::thread wd;
    bool wd_stop = false;
};

State& st() {
    static State s;
    return s;
}

bool terminal(BootStage s) { return s == BootStage::Done || s == BootStage::Failed; }

void copy_detail(State& s, const char* d) { std::snprintf(s.detail, sizeof s.detail, "%s", d ? d : ""); }

// Caller holds mu.
void ensure_started(State& s, uint64_t now) {
    if (s.started) return;
    s.started = true;
    s.boot_start = s.stage_start = s.last_progress = now;
}

// Caller holds mu. One line to the file; sync = fsync after the flush (stages, stalls, milestones).
void write_line(State& s, const char* line, bool sync) {
    if (!s.f) return;
    std::fputs(line, s.f);
    const size_t n = std::strlen(line);
    if (!n || line[n - 1] != '\n') std::fputc('\n', s.f);
    std::fflush(s.f);
    if (sync) ::fsync(fileno(s.f));
}

// Caller holds mu: progress after a logged stall says how long it lasted.
void note_progress(State& s, uint64_t now, const char* what) {
    if (s.last_stall_log) {
        char b[192];
        std::snprintf(b, sizeof b, "RESUME %s after %llu s: %s", boot_stage_name(s.stage),
                      (unsigned long long)((now - s.last_progress) / 1000), what ? what : "");
        write_line(s, b, true);
        s.last_stall_log = 0;
    }
    s.last_progress = now;
}

}  // namespace

const char* boot_stage_name(BootStage s) {
    switch (s) {
        case BootStage::Start: return "Start";
        case BootStage::Files: return "Files";
        case BootStage::Kernel: return "Kernel";
        case BootStage::Graphics: return "Graphics";
        case BootStage::Audio: return "Audio";
        case BootStage::GuestStart: return "GuestStart";
        case BootStage::FirstDraw: return "FirstDraw";
        case BootStage::TitleFrame: return "TitleFrame";
        case BootStage::Done: return "Done";
        case BootStage::Failed: return "Failed";
    }
    return "?";
}

uint64_t boot_progress_now_ms() {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    return s.clock();
}

void boot_progress_set(BootStage stage, const char* detail) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    const uint64_t now = s.clock();
    ensure_started(s, now);
    note_progress(s, now, detail);
    s.stage = stage;
    s.stage_start = now;
    copy_detail(s, detail);
    char b[192];
    std::snprintf(b, sizeof b, "STAGE %s t=%llu %s", boot_stage_name(stage), (unsigned long long)(now - s.boot_start),
                  detail ? detail : "");
    write_line(s, b, true);
}

BootProgress boot_progress_get() {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    const uint64_t now = s.clock();
    ensure_started(s, now);
    BootProgress p;
    p.stage = s.stage;
    p.stage_start_ms = s.stage_start;
    p.boot_start_ms = s.boot_start;
    p.last_progress_ms = s.last_progress;
    std::memcpy(p.detail, s.detail, sizeof p.detail);
    p.stalled = !terminal(s.stage) && now - s.last_progress >= kBootStallMs;
    return p;
}

void boot_progress_tick(const char* what) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    const uint64_t now = s.clock();
    ensure_started(s, now);
    note_progress(s, now, what);
    copy_detail(s, what);
    if (s.last_tick_log && now - s.last_tick_log < 1000) {
        ++s.ticks_unlogged;
        return;
    }
    char b[192];
    if (s.ticks_unlogged)
        std::snprintf(b, sizeof b, "TICK t=%llu %s (+%llu)", (unsigned long long)(now - s.boot_start), what ? what : "",
                      (unsigned long long)s.ticks_unlogged);
    else
        std::snprintf(b, sizeof b, "TICK t=%llu %s", (unsigned long long)(now - s.boot_start), what ? what : "");
    s.last_tick_log = now;
    s.ticks_unlogged = 0;
    write_line(s, b, false);
}

void boot_progress_open_log(const char* path) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    if (s.f) std::fclose(s.f);
    s.f = nullptr;
    if (!path) return;
    struct stat sb;
    if (::stat(path, &sb) == 0 && sb.st_size > (512 << 10)) {
        const std::string old = std::string(path) + ".old";
        std::remove(old.c_str());
        std::rename(path, old.c_str());
    }
    s.f = std::fopen(path, "a");
    write_line(s, "----", true);
}

void boot_progress_log_line(const char* line) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    write_line(s, line ? line : "", true);
}

void boot_progress_set_stall_probe(BootStallProbe p) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    s.probe = p;
}

void boot_progress_watchdog_poll() {
    State& s = st();
    BootStallProbe probe;
    {
        std::lock_guard<std::mutex> g(s.mu);
        const uint64_t now = s.clock();
        if (!s.started || terminal(s.stage)) return;
        const uint64_t quiet = now - s.last_progress;
        if (quiet < kBootStallMs) return;
        if (s.last_stall_log && now - s.last_stall_log < kBootStallMs) return;
        s.last_stall_log = now;
        char b[192];
        std::snprintf(b, sizeof b, "STALL %s %llu s, last: %s", boot_stage_name(s.stage),
                      (unsigned long long)(quiet / 1000), s.detail);
        write_line(s, b, true);   // on the card before the probe runs (it reads racy guest state)
        probe = s.probe;
    }
    if (!probe) return;
    const std::string snap = probe();
    std::lock_guard<std::mutex> g(s.mu);
    if (!s.f) return;
    size_t a = 0;
    while (a < snap.size()) {
        size_t e = snap.find('\n', a);
        if (e == std::string::npos) e = snap.size();
        if (e > a) {
            std::fputs("  ", s.f);
            std::fwrite(snap.data() + a, 1, e - a, s.f);
            std::fputc('\n', s.f);
        }
        a = e + 1;
    }
    std::fflush(s.f);
    ::fsync(fileno(s.f));
}

void boot_progress_start_watchdog() {
    State& s = st();
    std::lock_guard<std::mutex> g(s.wd_mu);
    if (s.wd.joinable()) return;
    s.wd_stop = false;
    s.wd = std::thread([&s] {
        std::unique_lock<std::mutex> l(s.wd_mu);
        while (!s.wd_stop) {
            s.wd_cv.wait_for(l, std::chrono::seconds(1));
            if (s.wd_stop) break;
            l.unlock();
            boot_progress_watchdog_poll();
            l.lock();
        }
    });
}

void boot_progress_stop() {
    State& s = st();
    {
        std::lock_guard<std::mutex> g(s.wd_mu);
        s.wd_stop = true;
    }
    s.wd_cv.notify_all();
    if (s.wd.joinable()) s.wd.join();
    std::lock_guard<std::mutex> g(s.mu);
    if (s.f) std::fclose(s.f);
    s.f = nullptr;
}

void boot_progress_test_reset(uint64_t (*clock_ms)()) {
    boot_progress_stop();
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    s.clock = clock_ms ? clock_ms : &steady_ms;
    s.started = false;
    s.stage = BootStage::Start;
    s.boot_start = s.stage_start = s.last_progress = 0;
    s.last_tick_log = s.ticks_unlogged = s.last_stall_log = 0;
    s.detail[0] = 0;
    s.probe = nullptr;
}
