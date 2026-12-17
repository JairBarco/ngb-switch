// SPDX-License-Identifier: GPL-3.0-or-later
// Boot progress and stall watchdog (boot_progress.h).
#include "boot_progress.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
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
    std::mutex mu;   // everything below, the files included
    uint64_t (*clock)() = &steady_ms;
    bool started = false;
    BootStage stage = BootStage::Start;
    uint64_t boot_start = 0, stage_start = 0, last_progress = 0;
    uint64_t last_tick_log = 0, ticks_unlogged = 0;
    char tick_pending[192] = {};   // a TICK line waiting for the watchdog ("" = none)
    uint64_t last_stall_log = 0;   // 0: no STALL logged since the last progress
    char detail[96] = {};
    char last[3][96] = {};         // newest log lines, oldest first
    std::string path, stage_path, status = "not opened";
    bool log_ok = false;
    bool sync_log = false, sync_stage = false;   // lines written but not yet fsynced (the watchdog does it, off the boot path)
    uint64_t appends = 0, syncs = 0;             // counters for tests and the boot-time table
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

// Appends `text` (one or more lines) to `path`: open, write, flush, [fsync], close. Returns errno, 0 on success.
// The close commits the data and the size to the file system (the rc2 lesson: a handle held open lost the log), so a
// crash or a killed process keeps the line without the fsync. The fsync, which on an SD card costs milliseconds per
// call, is only for the lines that matter before a freeze (urgent) and is otherwise done in a batch by the watchdog
// thread at most a second later (boot_progress_watchdog_poll), so a hard power-off loses at most that second.
int append_durable(const std::string& path, const std::string& text, const char* mode = "ab", bool sync = true) {
    std::FILE* f = std::fopen(path.c_str(), mode);
    if (!f) return errno ? errno : EIO;
    const bool w = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    const int e = w ? 0 : (errno ? errno : EIO);
    std::fflush(f);
    if (sync) ::fsync(fileno(f));
    std::fclose(f);
    return e;
}

// Lines to fsync at once: failures, stalls, the end of a run and the relaunch (the card may lose power or the console
// freeze right after them). Everything else waits for the watchdog's batch.
bool urgent_line(const std::string& l) {
    for (const char* k : {"FAIL", "Failed", "STALL", "RESUME", "BOOT_DONE", "RELAUNCH", "EXIT", "SHUTDOWN", "GUEST_STOPPED", "CRASH"})
        if (l.find(k) != std::string::npos) return true;
    return false;
}

// Caller holds mu. One line to boot-ui.log (durable) and to the screen's last-lines ring.
void write_line(State& s, const char* line) {
    std::string l = line ? line : "";
    while (!l.empty() && l.back() == '\n') l.pop_back();
    std::memmove(s.last[0], s.last[1], sizeof s.last[0] * 2);
    std::snprintf(s.last[2], sizeof s.last[2], "%s", l.c_str());
    if (!s.log_ok) return;
    const bool urgent = urgent_line(l);
    append_durable(s.path, l + "\n", "ab", urgent);
    ++s.appends;
    if (urgent) ++s.syncs;
    s.sync_log = !urgent;   // an urgent fsync covers the earlier lines of the same file
}

// Caller holds mu: progress after a logged stall says how long it lasted.
void note_progress(State& s, uint64_t now, const char* what) {
    if (s.last_stall_log) {
        char b[192];
        std::snprintf(b, sizeof b, "RESUME %s after %llu s: %s", boot_stage_name(s.stage),
                      (unsigned long long)((now - s.last_progress) / 1000), what ? what : "");
        write_line(s, b);
        s.last_stall_log = 0;
    }
    s.last_progress = now;
}

// Caller holds mu.
void flush_tick(State& s) {
    if (!s.tick_pending[0]) return;
    write_line(s, s.tick_pending);
    s.tick_pending[0] = 0;
}

// Takes what is waiting for an fsync (under the lock) and does it without the lock, so the boot's own calls never wait
// on the card. fsync of a second descriptor covers the data the earlier appends wrote.
void sync_pending_files(State& s) {
    std::string a, b;
    {
        std::lock_guard<std::mutex> g(s.mu);
        if (s.sync_log) a = s.path;
        if (s.sync_stage) b = s.stage_path;
        s.sync_log = s.sync_stage = false;
        s.syncs += (a.empty() ? 0 : 1) + (b.empty() ? 0 : 1);
    }
    if (!a.empty()) append_durable(a, std::string(), "ab", true);
    if (!b.empty()) append_durable(b, std::string(), "ab", true);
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

namespace {
void set_locked(State& s, BootStage stage, const char* detail) {
    const uint64_t now = s.clock();
    ensure_started(s, now);
    flush_tick(s);   // keep the order: the sub-progress of the stage before comes first
    note_progress(s, now, detail);
    s.stage = stage;
    s.stage_start = now;
    copy_detail(s, detail);
    char b[192];
    std::snprintf(b, sizeof b, "STAGE %s t=%llu %s", boot_stage_name(stage), (unsigned long long)(now - s.boot_start),
                  detail ? detail : "");
    write_line(s, b);
    if (s.log_ok && !s.stage_path.empty()) {
        const bool urgent = stage == BootStage::Failed || stage == BootStage::Done;
        append_durable(s.stage_path, std::string(b + 6) + "\n", "wb", urgent);
        ++s.appends;
        if (urgent) ++s.syncs;
        s.sync_stage = !urgent;
    }
}
}  // namespace

void boot_progress_set(BootStage stage, const char* detail) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    set_locked(s, stage, detail);
}

void boot_progress_set_background(BootStage stage, const char* detail) {
    {
        State& s = st();
        std::lock_guard<std::mutex> g(s.mu);
        const BootStage cur = s.stage;
        if (cur == BootStage::Start || cur == BootStage::Files || cur == BootStage::Graphics || cur == BootStage::Audio) {
            set_locked(s, stage, detail);
            return;
        }
    }
    boot_progress_tick(detail);   // the guest is further on: a stage never goes back, the news is a tick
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
    std::memcpy(p.last_lines, s.last, sizeof p.last_lines);
    return p;
}

void boot_progress_tick(const char* what) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    const uint64_t now = s.clock();
    ensure_started(s, now);
    note_progress(s, now, what);
    copy_detail(s, what);
    if (s.tick_pending[0] || (s.last_tick_log && now - s.last_tick_log < 1000)) {
        ++s.ticks_unlogged;
        return;
    }
    std::snprintf(s.tick_pending, sizeof s.tick_pending, "TICK t=%llu %s", (unsigned long long)(now - s.boot_start),
                  what ? what : "");
    if (s.ticks_unlogged) {
        const size_t n = std::strlen(s.tick_pending);
        std::snprintf(s.tick_pending + n, sizeof s.tick_pending - n, " (+%llu)", (unsigned long long)s.ticks_unlogged);
    }
    s.last_tick_log = now;
    s.ticks_unlogged = 0;
}

void boot_progress_flush_ticks() {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    flush_tick(s);
}

bool boot_progress_open_log(const char* path, const char* fallback) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    s.log_ok = false;
    s.status = "not opened";
    for (const char* p : {path, fallback}) {
        if (!p || !*p) continue;
        struct stat sb;
        if (::stat(p, &sb) == 0 && sb.st_size > (512 << 10)) {
            const std::string old = std::string(p) + ".old";
            std::remove(old.c_str());
            std::rename(p, old.c_str());
        }
        const int e = append_durable(p, std::string("----\nLOG OK path=") + p + "\n");
        if (e) {
            char b[256];
            std::snprintf(b, sizeof b, "%sfailed path=%s errno=%d (%s)", s.status == "not opened" ? "" : (s.status + "; ").c_str(),
                          p, e, std::strerror(e));
            s.status = b;
            continue;
        }
        s.path = p;
        const size_t slash = s.path.find_last_of('/');
        s.stage_path = slash == std::string::npos ? std::string("boot-stage.txt") : s.path.substr(0, slash + 1) + "boot-stage.txt";
        s.log_ok = true;
        s.status = (s.status == "not opened" ? std::string() : s.status + "; ") + "ok path=" + s.path;
        std::memmove(s.last[0], s.last[1], sizeof s.last[0] * 2);
        std::snprintf(s.last[2], sizeof s.last[2], "LOG OK path=%s", p);
        return true;
    }
    return false;
}

std::string boot_progress_log_status() {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    return s.status;
}

void boot_progress_log_line(const char* line) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    flush_tick(s);
    write_line(s, line ? line : "");
}

void boot_progress_set_stall_probe(BootStallProbe p) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    s.probe = p;
}

void boot_progress_sync_stats(uint64_t* appends, uint64_t* syncs) {
    State& s = st();
    std::lock_guard<std::mutex> g(s.mu);
    if (appends) *appends = s.appends;
    if (syncs) *syncs = s.syncs;
}

void boot_progress_watchdog_poll() {
    State& s = st();
    BootStallProbe probe;
    {
        std::lock_guard<std::mutex> g(s.mu);
        flush_tick(s);
    }
    sync_pending_files(s);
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
        write_line(s, b);   // on the card before the probe runs (it reads racy guest state)
        probe = s.probe;
    }
    if (!probe) return;
    const std::string snap = probe();
    std::string out;
    size_t a = 0;
    while (a < snap.size()) {
        size_t e = snap.find('\n', a);
        if (e == std::string::npos) e = snap.size();
        if (e > a) out += "  " + snap.substr(a, e - a) + "\n";
        a = e + 1;
    }
    std::lock_guard<std::mutex> g(s.mu);
    if (s.log_ok && !out.empty()) append_durable(s.path, out);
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
    {
        std::lock_guard<std::mutex> g(s.mu);
        flush_tick(s);
    }
    sync_pending_files(s);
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
    s.tick_pending[0] = 0;
    s.detail[0] = 0;
    std::memset(s.last, 0, sizeof s.last);
    s.path.clear();
    s.stage_path.clear();
    s.status = "not opened";
    s.log_ok = false;
    s.sync_log = s.sync_stage = false;
    s.appends = s.syncs = 0;
    s.probe = nullptr;
}
