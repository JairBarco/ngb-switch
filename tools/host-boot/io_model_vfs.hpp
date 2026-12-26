// SPDX-License-Identifier: GPL-3.0-or-later
// Host harness only (tools/host-boot, local): an IVfs decorator that (1) models slow storage and (2) records the
// open/read/stat/dir sequence. It sits between the kernel's file layer and the PosixVfs/ArchiveVfs backend, so the
// kernel's own open_ms / blocked_ms counters include the modelled latency, like on the console.
//
// Slow-storage model (--io-model <spec> or NGB_HOST_IO_MODEL=<spec>; off unless given). The Mac's SSD hides what the
// console's SD card shows (RC12: average open 38 ms, max 829 ms, ~4-5 opens/s, a level load of 50 s). The IO lead's
// finding: most of that is the game's own Z: cache copies on the sdmc FAT volume. Each writable open costs about N+8
// FS stat/readdir ops (N = files already in Z:, up to ~70), each 3-4 FS IPCs, plus ~386 MB of NtWriteFile copies. So
// the model charges per backend operation, in two classes: game files (under the game folder) and FAT (every other
// path: the writable drives, Z: cache, saves).
//   spec   := "off" | "on" | "flat" | item {"," item}
//   "on"   = the console profile below. "flat" = every open costs 38 ms, nothing else but reads (the first-cut model,
//            kept for comparison). Items after a preset override it.
//   item   := open|read|stat|dir|dirent|write=<ms>  bw|wbw=<MB/s>  (game class)
//             fopen|fread|fstat|fdir|fdirent|fwrite=<ms>  fbw|fwbw=<MB/s>  (FAT class)
//             mode=wall|guest|both
//   dirent = per directory entry returned by a list; write = per write call; bw/wbw = read/write bandwidth (0 = off).
//   console profile ("on"), PLACEHOLDERS to be calibrated against console logs:
//     game: open=3 read=0.3 bw=40 stat=0 dir=0 dirent=0
//     FAT : fopen=10 fstat=10 fdir=10 fdirent=1 fread=1 fbw=20 fwrite=1 fwbw=20
//   Calibration target (IO lead): a Z: open with Z: holding ~70 files = N+8 ~ 78 stat/readdir ops reaches ~800 ms
//   (RC12 max 829 ms): 78 x ~10 ms. Average ~38 ms then follows from how many Z: files exist at each open.
// Time semantics (this is the part that matters for determinism):
//   wall   (default) the delay is a host sleep on the calling thread. Guest time is NOT touched, so a
//          --deterministic-capture run is bit-identical with the model on or off; only wall time and the kernel's
//          wall-clock IO counters (open_ms, blocked_ms) change. Use it to measure load wall time.
//   guest  the delay is charged to guest time (the scheduler's clock, ISched::stall_us) on the guest thread and
//          nothing sleeps there. Deterministic (a fixed charge per call), but the guest now sees slow storage, so
//          guest-time results differ from a run with the model off. Calls on other threads (the I/O worker) still
//          sleep in wall time: the worker is not guest-visible.
//   both   guest charge and wall sleep.
// A delay is the model time minus the time the real call already took (an SSD read is not double counted).
// With the model off and no trace, the decorator is not installed: routes are byte-identical to a run without it.
//
// Open-sequence recorder (NGB_HOST_IO_TRACE=<file>, independent of the model; local only, it names game files).
// One line per call, space separated, path last:
//   <guest_ns> <wall_ms> <op> <tid> <dur_us> <offset> <len> <got> <err> <path>
// op is open|read|write|stat|dir (closes and size queries are not recorded).
// tid is a small number in order of first appearance (t0 is the first thread seen). offset and len are 0 for
// open/stat/dir; got is the bytes read or written, the file size for open and stat, the entry count for dir. err is the
// VfsError name (lower case, spaces as '_'). guest_ns is the guest clock when the call started (on a non-guest thread: the last value the guest
// thread published). wall_ms is host time since the decorator was built (the boot). dur_us includes the modelled delay.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "vfs.hpp"

namespace ngb::hostboot {

enum class IoMode { Wall, Guest, Both };

struct IoCosts {  // one storage class
    double open_ms = 0, read_ms = 0, stat_ms = 0, dir_ms = 0, dirent_ms = 0, write_ms = 0;
    double bw_mbs = 0, wbw_mbs = 0;  // 0 = unlimited
};
struct IoModelSpec {
    bool on = false;
    IoCosts game;  // paths under the game folder
    IoCosts fat;   // everything else (sdmc FAT: writable drives, Z: cache, saves)
    IoMode mode = IoMode::Wall;
};

inline IoModelSpec io_preset_console() {
    IoModelSpec s;
    s.on = true;
    s.game = {3, 0.3, 0, 0, 0, 0, 40, 0};
    s.fat = {10, 1, 10, 10, 1, 1, 20, 20};
    return s;
}
inline IoModelSpec io_preset_flat() {
    IoModelSpec s;
    s.on = true;
    s.game = {38, 0.3, 0, 0, 0, 0, 40, 0};
    s.fat = s.game;
    return s;
}

// Parses a spec; false with err set on a malformed one. "" and "off" give on=false.
inline bool parse_io_model(const std::string& text, IoModelSpec& out, std::string& err) {
    IoModelSpec s;
    if (text.empty() || text == "off" || text == "0") {
        out = s;
        return true;
    }
    s = io_preset_console();
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t comma = text.find(',', pos);
        if (comma == std::string::npos) comma = text.size();
        const std::string item = text.substr(pos, comma - pos);
        pos = comma + 1;
        if (item.empty()) continue;
        if (item == "on" || item == "1" || item == "default") { s = io_preset_console(); continue; }
        if (item == "flat") { s = io_preset_flat(); continue; }
        const size_t eq = item.find('=');
        if (eq == std::string::npos) {
            err = "unknown item '" + item + "'";
            return false;
        }
        const std::string k = item.substr(0, eq), v = item.substr(eq + 1);
        if (k == "mode") {
            if (v == "wall") s.mode = IoMode::Wall;
            else if (v == "guest") s.mode = IoMode::Guest;
            else if (v == "both") s.mode = IoMode::Both;
            else {
                err = "mode must be wall, guest or both";
                return false;
            }
            continue;
        }
        char* end = nullptr;
        const double d = std::strtod(v.c_str(), &end);
        if (v.empty() || *end || d < 0 || d > 1e6) {
            err = "bad number in '" + item + "'";
            return false;
        }
        IoCosts* c = &s.game;
        std::string key = k;
        if (key.size() > 1 && key[0] == 'f') {
            c = &s.fat;
            key = key.substr(1);
        }
        if (key == "open") c->open_ms = d;
        else if (key == "read") c->read_ms = d;
        else if (key == "stat") c->stat_ms = d;
        else if (key == "dir") c->dir_ms = d;
        else if (key == "dirent") c->dirent_ms = d;
        else if (key == "write") c->write_ms = d;
        else if (key == "bw") c->bw_mbs = d;
        else if (key == "wbw") c->wbw_mbs = d;
        else {
            err = "unknown key '" + k + "'";
            return false;
        }
    }
    out = s;
    return true;
}

// What the boot gives the decorator about the guest (all optional; unset = wall-only, guest_ns 0).
struct IoHooks {
    std::function<bool()> on_guest_thread;       // true on the thread that runs guest code
    std::function<int64_t()> guest_ns;           // guest clock; only called on the guest thread
    std::function<void(uint64_t ns)> charge_guest;  // advance the guest clock; only called on the guest thread
    // Test seams: replace the host sleep and the steady clock.
    std::function<void(uint64_t ns)> sleeper;
    std::function<uint64_t()> now_ns;
};

class IoModelVfs final : public kshim::IVfs {
public:
    using Fd = kshim::IVfs::Fd;
    using VfsError = kshim::VfsError;
    using VfsStat = kshim::VfsStat;
    using VfsEntry = kshim::VfsEntry;

    // `trace` (may be null) is owned: closed on destruction.
    IoModelVfs(kshim::IVfs& inner, const IoModelSpec& spec, IoHooks hooks, std::FILE* trace,
               std::string game_prefix = std::string())
        : in_(inner), spec_(spec), hooks_(std::move(hooks)), trace_(trace), game_prefix_(std::move(game_prefix)) {
        if (!hooks_.now_ns)
            hooks_.now_ns = [] {
                return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch()).count());
            };
        t_start_ = hooks_.now_ns();
        if (!hooks_.sleeper) hooks_.sleeper = [](uint64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); };
        if (trace_)
            std::fputs("# ngb host io trace v1 (local only: names game files). "
                       "<guest_ns> <wall_ms> <op> <tid> <dur_us> <offset> <len> <got> <err> <path>\n", trace_);
    }
    ~IoModelVfs() override {
        if (trace_) std::fclose(trace_);
    }

    struct Counters {
        uint64_t opens = 0, reads = 0, writes = 0, stats = 0, dirs = 0;
        uint64_t wall_delay_ns = 0;   // slept
        uint64_t guest_delay_ns = 0;  // charged to guest time
    };
    Counters counters() const {
        std::lock_guard<std::mutex> g(mu_);
        return c_;
    }

    VfsError stat(const std::string& path, VfsStat& out) override {
        Call c = begin();
        const VfsError e = in_.stat(path, out);
        end(c, 's', "stat", 0, 0, 0, e == VfsError::Ok ? out.size : 0, e, path);
        return e;
    }
    // Priced as what the POSIX backend does underneath: open() stats the path, then opens it (open + stat);
    // open_known() (RC15 NGB_IO_OPEN_HINT) skips that stat (open only).
    VfsError open(const std::string& path, bool write, bool create, bool truncate, Fd& fd) override {
        Call c = begin();
        const VfsError e = in_.open(path, write, create, truncate, fd);
        end(c, 'o', "open", 0, 0, 0, opened(e, fd, path), e, path);
        return e;
    }
    VfsError open_known(const std::string& path, bool write, bool create, bool truncate, const VfsStat& known,
                        Fd& fd) override {
        Call c = begin();
        const VfsError e = in_.open_known(path, write, create, truncate, known, fd);
        end(c, 'k', "open", 0, 0, 0, opened(e, fd, path), e, path);
        return e;
    }
    VfsError close(Fd fd) override {
        const VfsError e = in_.close(fd);
        std::lock_guard<std::mutex> g(mu_);
        paths_.erase(fd);
        return e;
    }
    VfsError read(Fd fd, uint64_t off, void* dst, uint32_t len, uint32_t& got) override {
        Call c = begin();
        const VfsError e = in_.read(fd, off, dst, len, got);
        std::string p;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto it = paths_.find(fd);
            if (it != paths_.end()) p = it->second;
        }
        end(c, 'r', "read", e == VfsError::Ok ? got : 0, off, len, got, e, p);
        return e;
    }
    VfsError write(Fd fd, uint64_t off, const void* src, uint32_t len, uint32_t& put) override {
        Call c = begin();
        const VfsError e = in_.write(fd, off, src, len, put);
        std::string p;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto it = paths_.find(fd);
            if (it != paths_.end()) p = it->second;
        }
        end(c, 'w', "write", e == VfsError::Ok ? put : 0, off, len, put, e, p);
        return e;
    }
    VfsError size(Fd fd, uint64_t& out) override { return in_.size(fd, out); }
    VfsError truncate(Fd fd, uint64_t n) override { return in_.truncate(fd, n); }
    VfsError flush(Fd fd) override { return in_.flush(fd); }
    VfsError mkdir(const std::string& p) override { return in_.mkdir(p); }
    VfsError remove(const std::string& p) override { return in_.remove(p); }
    VfsError rename(const std::string& a, const std::string& b) override { return in_.rename(a, b); }
    // list_dir: the POSIX backend stats every entry (dir + N x (dirent + stat)); list_names (RC14 NGB_IO_FAST_LIST)
    // reads names only (dir + N x dirent).
    VfsError list_dir(const std::string& path, std::vector<VfsEntry>& out) override {
        Call c = begin();
        const VfsError e = in_.list_dir(path, out);
        end(c, 'd', "dir", 0, 0, 0, e == VfsError::Ok ? out.size() : 0, e, path);
        return e;
    }
    VfsError list_names(const std::string& path, std::vector<std::string>& out) override {
        Call c = begin();
        const VfsError e = in_.list_names(path, out);
        end(c, 'n', "dir", 0, 0, 0, e == VfsError::Ok ? out.size() : 0, e, path);
        return e;
    }
    uint64_t free_bytes(const std::string& p) override { return in_.free_bytes(p); }
    uint64_t total_bytes(const std::string& p) override { return in_.total_bytes(p); }

private:
    struct Call {
        uint64_t t0;
        bool guest;
        int64_t guest_ns;
    };
    uint64_t opened(VfsError e, Fd fd, const std::string& path) {
        uint64_t sz = 0;
        if (e == VfsError::Ok) {
            in_.size(fd, sz);
            std::lock_guard<std::mutex> g(mu_);
            paths_[fd] = path;
        }
        return sz;
    }
    bool is_game(const std::string& p) const {
        return game_prefix_.empty() || (p.compare(0, game_prefix_.size(), game_prefix_) == 0 &&
                                        (p.size() == game_prefix_.size() || p[game_prefix_.size()] == '/'));
    }
    Call begin() {
        Call c;
        c.guest = hooks_.on_guest_thread && hooks_.on_guest_thread();
        if (c.guest && hooks_.guest_ns) last_guest_ns_.store(hooks_.guest_ns(), std::memory_order_relaxed);
        c.guest_ns = last_guest_ns_.load(std::memory_order_relaxed);
        c.t0 = hooks_.now_ns();
        return c;
    }
    // `moved` = bytes moved (bandwidth term); offset/len/got/size are the trace columns.
    void end(const Call& c, char kind, const char* op, uint64_t moved, uint64_t off, uint64_t len,
             uint64_t got, VfsError e, const std::string& path) {
        uint64_t model_ns = 0;
        if (spec_.on) {
            const IoCosts& k = is_game(path) ? spec_.game : spec_.fat;
            double ms = 0;
            switch (kind) {
                case 'o': ms = k.open_ms + k.stat_ms; break;  // the backend's own stat, then the open
                case 'k': ms = k.open_ms; break;
                case 's': ms = k.stat_ms; break;
                case 'r': ms = k.read_ms + (k.bw_mbs > 0 ? double(moved) / (k.bw_mbs * 1e6) * 1e3 : 0); break;
                case 'w': ms = k.write_ms + (k.wbw_mbs > 0 ? double(moved) / (k.wbw_mbs * 1e6) * 1e3 : 0); break;
                case 'n': ms = k.dir_ms + k.dirent_ms * double(got); break;  // got = entries returned
                default: ms = k.dir_ms + (k.dirent_ms + k.stat_ms) * double(got); break;  // 'd': a stat per entry
            }
            model_ns = uint64_t(ms * 1e6);
        }
        const uint64_t real_ns = hooks_.now_ns() - c.t0;
        uint64_t sleep_ns = 0, charge_ns = 0;
        if (model_ns) {
            const bool charge = c.guest && spec_.mode != IoMode::Wall && hooks_.charge_guest;
            const bool sleep = !c.guest || spec_.mode != IoMode::Guest || !hooks_.charge_guest;
            if (charge) charge_ns = model_ns;
            if (sleep && model_ns > real_ns) sleep_ns = model_ns - real_ns;
        }
        if (sleep_ns) hooks_.sleeper(sleep_ns);
        if (charge_ns) hooks_.charge_guest(charge_ns);
        const uint64_t dur_ns = hooks_.now_ns() - c.t0;
        std::string err = kshim::to_string(e);  // one word: spaces become '_' ("not_found")
        for (char& ch : err) if (ch == ' ') ch = '_';
        std::lock_guard<std::mutex> g(mu_);
        c_.wall_delay_ns += sleep_ns;
        c_.guest_delay_ns += charge_ns;
        switch (kind) {
            case 'o': case 'k': ++c_.opens; break;
            case 'r': ++c_.reads; break;
            case 'w': ++c_.writes; break;
            case 's': ++c_.stats; break;
            default: ++c_.dirs; break;
        }
        if (!trace_) return;
        const auto self = std::this_thread::get_id();
        auto it = tids_.find(self);
        if (it == tids_.end()) it = tids_.emplace(self, unsigned(tids_.size())).first;
        std::fprintf(trace_, "%lld %.1f %s t%u %.1f %llu %llu %llu %s %s\n", (long long)c.guest_ns, double(c.t0 - t_start_) / 1e6, op, it->second,
                     dur_ns / 1e3, (unsigned long long)off, (unsigned long long)len, (unsigned long long)got,
                     err.c_str(), path.c_str());
        std::fflush(trace_);
    }

    kshim::IVfs& in_;
    IoModelSpec spec_;
    IoHooks hooks_;
    std::FILE* trace_;
    std::string game_prefix_;  // paths under it are the game class; empty = every path is the game class
    uint64_t t_start_ = 0;
    mutable std::mutex mu_;
    std::map<Fd, std::string> paths_;
    std::map<std::thread::id, unsigned> tids_;
    std::atomic<int64_t> last_guest_ns_{0};
    Counters c_;
};

}  // namespace ngb::hostboot
