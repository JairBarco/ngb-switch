// SPDX-License-Identifier: GPL-3.0-or-later
// NT file I/O over IVfs: object name -> symbolic links -> Xbox device path -> platform path mapper -> case-resolved
// host path -> IVfs. Synchronous, except NtReadFile on a read-only drive (the game files) through a handle opened
// without FILE_SYNCHRONOUS_IO_* that passes an event or an APC: that read runs on the I/O worker and completes later (STATUS_PENDING; the IOSB, event and APC at
// completion, in issue order, at a guest-time point; see "Overlapped reads" at the end and docs/architecture/
// IO_PREFETCH.md). Other requests complete before returning; a completion event is signalled; their APC completion
// routines are not run (reported loudly).
// Layouts: FILE_* information classes per nxdk lib/xboxkrnl/xboxkrnl.h (CC0-1.0) offsets, written out here.
#include "../platform/prof_hooks.hpp"
#include <sys/stat.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "kernel.hpp"
#include "open_prefetch.hpp"
#include "wait_watch.hpp"
#if defined(NGB_HAVE_ZSTD)
#include "zpack_vfs.hpp"
#endif

namespace ngb::kshim {

struct Kernel::FileState {
    std::string xbox_path;  // device path after link resolution (for relative opens and diagnostics)
    std::string host_path;
    // Crash-safe overwrite (shadow): an existing file on a writable drive opened with truncation is written to
    // host_path + kShadowSuffix and moved over host_path when the handle closes; until then the old bytes stay intact,
    // so a run killed mid-save leaves the old file, never a torn one. Empty = writes go to host_path directly.
    std::string shadow_path;
    bool is_dir = false, can_read = false, can_write = false, writable_drive = false, delete_on_close = false;
    bool dvd = false;
    bool wr_cached = false;   // on a cache drive with NGB_IO_WR_CACHE on (IoState::wr_entries)
    bool synchronous = true;  // opened with FILE_SYNCHRONOUS_IO_ALERT/NONALERT (or not by create_file)
    uint32_t trace_id = 0;    // I/O trace file id (0 = not yet named in the trace)
    IVfs::Fd fd = 0;
    uint64_t pos = 0;
    bool listed = false;
    std::vector<VfsEntry> entries;
    size_t cursor = 0;
    bool returned_any = false;
    std::string mask = "*";
};

namespace {
// Counts every call into the host backend (the bottom of the stack; see "File I/O stack"). Forwards unchanged: the
// callers above keep their own locking, so the counters are atomic.
class CountingBackend final : public IVfs {
public:
    explicit CountingBackend(IVfs& v) : v_(v) {}
    std::atomic<uint64_t> stats{0}, opens{0}, reads{0}, writes{0}, lists{0}, list_entries{0}, other{0}, name_lists{0},
        hinted_opens{0};
    // Calls that may add, remove or rename a name (mkdir, remove, rename, an open that may create or truncate), bumped
    // before the call: a cache of names filled under generation g is valid while this still reads g.
    std::atomic<uint64_t> mutations{0};
    // Calls that may change what a listing reports (names as above, plus sizes and times: write, truncate).
    std::atomic<uint64_t> changes{0};
    VfsError stat(const std::string& p, VfsStat& o) override { return bump(stats), v_.stat(p, o); }
    VfsError open(const std::string& p, bool w, bool c, bool t, Fd& fd) override {
        if (c || t) bump(mutations), bump(changes);
        return bump(opens), v_.open(p, w, c, t, fd);
    }
    VfsError close(Fd fd) override { return bump(other), v_.close(fd); }
    VfsError read(Fd fd, uint64_t off, void* d, uint32_t n, uint32_t& got) override { return bump(reads), v_.read(fd, off, d, n, got); }
    VfsError write(Fd fd, uint64_t off, const void* s, uint32_t n, uint32_t& put) override {
        return bump(changes), bump(writes), v_.write(fd, off, s, n, put);
    }
    VfsError size(Fd fd, uint64_t& o) override { return bump(other), v_.size(fd, o); }
    VfsError truncate(Fd fd, uint64_t n) override { return bump(changes), bump(other), v_.truncate(fd, n); }
    VfsError flush(Fd fd) override { return bump(other), v_.flush(fd); }
    VfsError mkdir(const std::string& p) override { return bump(mutations), bump(changes), bump(other), v_.mkdir(p); }
    VfsError remove(const std::string& p) override { return bump(mutations), bump(changes), bump(other), v_.remove(p); }
    VfsError rename(const std::string& a, const std::string& b) override {
        return bump(mutations), bump(changes), bump(other), v_.rename(a, b);
    }
    uint64_t generation() const { return mutations.load(std::memory_order_acquire); }
    uint64_t content_generation() const { return changes.load(std::memory_order_acquire); }
    VfsError list_dir(const std::string& p, std::vector<VfsEntry>& o) override {
        bump(lists);
        const VfsError e = v_.list_dir(p, o);
        if (e == VfsError::Ok) list_entries.fetch_add(o.size(), std::memory_order_relaxed);
        return e;
    }
    VfsError open_known(const std::string& p, bool w, bool c, bool t, const VfsStat& k, Fd& fd) override {
        if (c || t) bump(mutations), bump(changes);
        return bump(opens), bump(hinted_opens), v_.open_known(p, w, c, t, k, fd);
    }
    VfsError list_names(const std::string& p, std::vector<std::string>& o) override {
        return bump(lists), bump(name_lists), v_.list_names(p, o);
    }
    uint64_t free_bytes(const std::string& p) override { return bump(other), v_.free_bytes(p); }
    uint64_t total_bytes(const std::string& p) override { return bump(other), v_.total_bytes(p); }

private:
    static void bump(std::atomic<uint64_t>& c) { c.fetch_add(1, std::memory_order_relaxed); }
    IVfs& v_;
};
}  // namespace

// Overlapped reads and I/O statistics: see "File I/O stack" at the end of this file.
struct Kernel::IoState {
    struct Req {
        uint64_t id = 0;
        uint32_t file_body = 0, event_body = 0, apc = 0, apc_ctx = 0, iosb = 0, buf = 0, tid = 0;
        IVfs::Fd fd = 0;
        uint64_t off = 0;
        uint32_t want = 0, got = 0;
        std::vector<uint8_t> data;
        VfsError err = VfsError::Ok;
        bool started = false;  // the worker (or the completion point, see complete_async_one) took it
        bool done = false, cancelled = false;
        uint32_t trace_id = 0;
        int64_t work_ns = 0;  // host time the worker spent in the read
        uint64_t first_point = 0;  // io_nonblock: guest time (100 ns) of the first completion point that found it unfinished
        bool deferred_once = false;
        int64_t last_point_host_ns = 0;  // io_nonblock: host time of the previous completion point (pacing, nonblock_redefer)
    };
    // RC12 5.1: host closes of file objects and their host time. Shared with each file object's close callback: the
    // object manager outlives io_, so a handle still open at teardown closes after this state is gone.
    struct Closes {
        std::atomic<uint64_t> n{0}, ns{0}, max_ns{0};
        void add(uint64_t t) {
            n.fetch_add(1, std::memory_order_relaxed);
            ns.fetch_add(t, std::memory_order_relaxed);
            uint64_t m = max_ns.load(std::memory_order_relaxed);
            while (t > m && !max_ns.compare_exchange_weak(m, t, std::memory_order_relaxed)) {
            }
        }
    };
    std::shared_ptr<Closes> closes = std::make_shared<Closes>();
    std::mutex mu;  // queue state shared with the worker
    std::condition_variable cv;
    std::deque<std::shared_ptr<Req>> queue;  // issued and not yet completed, oldest first
    uint64_t next_id = 0;
    bool async = false, thread_safe = false, apc_warned = false;
    IoStats st;
    std::FILE* trace = nullptr;
    uint32_t next_trace_id = 0;
    std::string root;  // trace paths are relative to it
    // Folder listings of the read-only game tree (D:\), names only, for case-insensitive name resolution: every
    // NtCreateFile listed each folder on its path (a readdir and a stat per entry, plus a header probe per entry on a
    // zpack layer), about 1 s of the first second of a boot on an M1 and far more on the console's SD card. The game
    // tree cannot change while the game runs, so a listing is read once. Guest side only, but locked anyway.
    std::mutex dir_mu;
    std::unordered_map<std::string, std::vector<std::string>> game_dirs;
    CountingBackend* be = nullptr;  // the backend counter (owned by Kernel::io_backend_counter)
    std::unique_ptr<OpenPrefetch> opf;  // NGB_IO_OPEN_PREFETCH with a loaded list (null: off)
    // RC13 (NGB_IO_WR_CACHE, off by default): the cache drives (X: Y: Z: C:, partition 0; host cache/) are written only
    // through this kernel, so what name resolution learns about them stays true until the next call through the I/O
    // stack that may change a name (CountingBackend::mutations): folder listings, drive roots already created, and
    // paths whose interrupted-save check already ran. Saves (T: U: E:) are not cached: the front end may touch them.
    // Guarded by dir_mu; every entry belongs to generation `wr_gen` and the lot is dropped when it moves on.
    bool wr_cache = false;
    uint64_t wr_gen = 0;
    std::unordered_map<std::string, std::vector<std::string>> wr_dirs;
    std::unordered_set<std::string> wr_ensured, wr_checked;
    uint64_t wr_hits = 0, wr_misses = 0;
    // NtQueryDirectoryFile on a cache drive: the backend listing (names, sizes, times) of a folder, kept while
    // CountingBackend::changes is unchanged (any write, truncate or name change drops it). Each handle still takes its
    // own copy at its first query or restart, as before.
    uint64_t wr_entries_gen = 0;
    std::unordered_map<std::string, std::vector<VfsEntry>> wr_entries;
    uint64_t wr_dir_hits = 0, wr_dir_misses = 0;
    // create_file's stat of a cache-drive path: an absent name stays absent until a name changes (mutation generation),
    // a present one keeps its size and times until anything changes (content generation).
    uint64_t wr_neg_gen = 0, wr_pos_gen = 0;
    std::unordered_map<std::string, VfsError> wr_neg;
    std::unordered_map<std::string, VfsStat> wr_pos;
    uint64_t wr_stat_hits = 0, wr_stat_misses = 0;
    // dir_mu held: drops the cache if a mutation happened since it was filled; returns the current generation.
    uint64_t wr_sync() {
        const uint64_t g = be->generation();
        if (g != wr_gen) {
            wr_dirs.clear();
            wr_ensured.clear();
            wr_checked.clear();
            wr_gen = g;
        }
        return g;
    }
#if defined(NGB_HAVE_ZSTD)
    ZpackVfs* zpack = nullptr;
#endif
};


namespace {

// NGB_IO_SLOW_US (host harness A/B): a slow-storage stand-in, slept before every guest file read.
void io_slow(uint32_t us) {
    if (us) std::this_thread::sleep_for(std::chrono::microseconds(us));
}

constexpr uint32_t kClass_Directory = 1, kClass_Basic = 4, kClass_Standard = 5, kClass_Rename = 10,
                   kClass_Disposition = 13, kClass_Position = 14, kClass_Allocation = 19, kClass_EndOfFile = 20,
                   kClass_NetworkOpen = 34;
constexpr uint32_t kFs_Volume = 1, kFs_Size = 3, kFs_Device = 4, kFs_Attribute = 5, kFs_FullSize = 7;

NTSTATUS from_vfs(VfsError e) {
    switch (e) {
        case VfsError::Ok: return st::SUCCESS;
        case VfsError::NotFound: return st::OBJECT_NAME_NOT_FOUND;
        case VfsError::ParentNotFound: return st::OBJECT_PATH_NOT_FOUND;
        case VfsError::Exists: return st::OBJECT_NAME_COLLISION;
        case VfsError::IsDir: return st::FILE_IS_A_DIRECTORY;
        case VfsError::NotDir: return st::NOT_A_DIRECTORY;
        case VfsError::NotEmpty: return st::DIRECTORY_NOT_EMPTY;
        case VfsError::ReadOnly: return st::ACCESS_DENIED;
        case VfsError::NoSpace: return st::DISK_FULL;
        case VfsError::BadHandle: return st::INVALID_HANDLE;
        case VfsError::Io: return st::UNSUCCESSFUL;
    }
    return st::UNSUCCESSFUL;
}

int64_t steady_ns_io() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// DOS-style, case-insensitive: '*' any run, '?' one char; "*.*" also matches names without a dot.
bool wild_match(const std::string& pat, const std::string& name) {
    if (pat == "*" || pat == "*.*") return true;
    size_t p = 0, n = 0, star = std::string::npos, mark = 0;
    while (n < name.size()) {
        if (p < pat.size() && (pat[p] == '?' || lower(pat[p]) == lower(name[n]))) { ++p; ++n; }
        else if (p < pat.size() && pat[p] == '*') { star = p++; mark = n; }
        else if (star != std::string::npos) { p = star + 1; n = ++mark; }
        else return false;
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

// Suffix of a shadow file (see FileState::shadow_path). Hidden from directory listings.
const char kShadowSuffix[] = ".ngb-tmp";
bool is_shadow_name(const std::string& n) {
    const size_t k = sizeof kShadowSuffix - 1;
    return n.size() > k && n.compare(n.size() - k, k, kShadowSuffix) == 0;
}

// Raw hard disk partitions (\Device\Harddisk0\PartitionN, the bare device): the retail layout, offsets and lengths
// in bytes, per xboxdevwiki "Hard Drive" (https://xboxdevwiki.net/Hard_Drive, unverified against a console). 0 is
// the config area, 1 E:, 2 C:, 3-5 the X/Y/Z title caches. XAPI asks a cache partition for its geometry before it
// formats it (a fresh disk: the config area holds no cache table yet).
struct HddPartition { uint64_t start, length; };
constexpr HddPartition kHddPartitions[] = {
    {0x00000000ull, 0x00080000ull}, {0xABE80000ull, 0x1312D6000ull}, {0x8CA80000ull, 0x1F400000ull},
    {0x00080000ull, 0x2EE00000ull}, {0x2EE80000ull, 0x2EE00000ull}, {0x5DC80000ull, 0x2EE00000ull},
};
constexpr uint32_t kHddSector = 512;
// CTL_CODE(IOCTL_DISK_BASE = 7, function, METHOD_BUFFERED, access), the public NT disk control codes (Microsoft
// winioctl.h documentation, docs/ATTRIBUTION.md; the Xbox kernel is assumed to use the same values, unverified).
constexpr uint32_t kIoctlDiskGetDriveGeometry = 0x00070000, kIoctlDiskGetPartitionInfo = 0x00074004;
// CTL_CODE(FILE_DEVICE_FILE_SYSTEM = 9, 8, METHOD_BUFFERED, FILE_ANY_ACCESS).
constexpr uint32_t kFsctlDismountVolume = 0x00090020;

// Partition number of a bare "\Device\Harddisk0\PartitionN" device path (an optional trailing '\'), else -1.
int hdd_partition(const std::string& path) {
    static const char kPrefix[] = "\\device\\harddisk0\\partition";
    const size_t n = sizeof kPrefix - 1;
    if (path.size() <= n) return -1;
    for (size_t i = 0; i < n; ++i)
        if (lower(path[i]) != kPrefix[i]) return -1;
    std::string rest = path.substr(n);
    if (!rest.empty() && rest.back() == '\\') rest.pop_back();
    if (rest.size() != 1 || rest[0] < '0' || rest[0] > '5') return -1;
    return rest[0] - '0';
}

uint64_t alloc_size(uint64_t size) { return (size + 0x3FFF) & ~uint64_t(0x3FFF); }  // 16 KB clusters (FATX; unverified for DVD)

}  // namespace

// Counts the enclosing kernel call's host time into IoStats::count_field / ns_field (diagnostic; every return counts).
#define NGB_IO_TIMED(count_field, ns_field)                                          \
    struct IoTimed_ {                                                                \
        Kernel* k;                                                                   \
        int64_t t0 = steady_ns_io();                                                 \
        ~IoTimed_() {                                                                \
            const auto d = static_cast<uint64_t>(steady_ns_io() - t0);               \
            std::lock_guard<std::mutex> g(k->io_->mu);                               \
            ++k->io_->st.count_field;                                                \
            k->io_->st.ns_field += d;                                                \
        }                                                                            \
    } io_timed_{this}

bool Kernel::object_name(uint32_t oa_va, std::string& out, NTSTATUS& err) {
    if (!oa_va || !mem.valid(oa_va, 12)) { err = st::INVALID_PARAMETER; return false; }
    const uint32_t root = mem.rd32(oa_va), name_va = mem.rd32(oa_va + 4);
    const std::string name = read_ansi(name_va);
    // Pseudo-handles for the two well-known object directories: ObDosDevicesDirectory() = (HANDLE)-3 (\??) and
    // ObWin32NamedObjectsDirectory() = (HANDLE)-4 (\BaseNamedObjects). XAPI's CreateFile passes -3 with a name such as
    // "d:\x". Values from nxdk lib/xboxkrnl/xboxkrnl.h (MIT, read only) and Cxbx-Reloaded EmuKrnlOb.cpp (read only).
    if (root == kObDosDevicesDirectory || root == kObWin32NamedObjectsDirectory) {
        if (name.empty() || name[0] == '\\') { err = st::OBJECT_NAME_INVALID; return false; }
        out = (root == kObDosDevicesDirectory ? "\\??\\" : "\\BaseNamedObjects\\") + name;
        err = st::SUCCESS;
        return true;
    }
    if (root) {
        Object* r = ob.from_handle(root);
        if (!r) {
            diag.warn("object name: unknown root directory handle " + hex32(root) + " for '" + name + "'");
            err = st::INVALID_HANDLE;
            return false;
        }
        std::string prefix = r->name;
        if (r->type == ObType::File && r->ext) prefix = static_cast<FileState*>(r->ext.get())->xbox_path;
        if (prefix.empty() || (!name.empty() && name[0] == '\\')) { err = st::OBJECT_NAME_INVALID; return false; }
        out = name.empty() ? prefix : prefix + "\\" + name;
    } else {
        out = name;
    }
    if (out.empty()) { err = st::OBJECT_NAME_INVALID; return false; }
    err = st::SUCCESS;
    return true;
}

namespace {
struct Resolved {
    NTSTATUS status = st::SUCCESS;
    std::string device_path, host_path, drive_root;
    bool writable = false, dvd = false;
    bool wr_cached = false;  // a cache drive with NGB_IO_WR_CACHE on (IoState::wr_cache)
    uint64_t lists = 0, list_ns = 0;  // folder listings read from the VFS (not from the game-tree cache) and their time
};


// Counts the listings that reach the VFS (diagnostic: the open-cost split in the IO line).
// NGB_IO_FAST_LIST (`names_only`): asks the VFS for names only (IVfs::list_names), same names in the same order.
struct CountingLister final : platform::IDirLister {
    IVfs& inner;
    uint64_t& n;
    uint64_t& ns;
    bool names_only;
    CountingLister(IVfs& i, uint64_t& count, uint64_t& time, bool fast) : inner(i), n(count), ns(time), names_only(fast) {}
    bool list(const std::string& dir, std::vector<std::string>& names) override {
        const int64_t t0 = steady_ns_io();
        const bool ok = names_only ? inner.list_names(dir, names) == VfsError::Ok : inner.list(dir, names);
        ++n;
        ns += static_cast<uint64_t>(steady_ns_io() - t0);
        return ok;
    }
};
}  // namespace

struct FileOps {
    static Resolved resolve(Kernel& k, const std::string& name, const char* who) {
        Resolved r;
        r.device_path = k.ob.resolve_links(name);
        const platform::MappedPath m = platform::map_xbox_path(k.cfg.roots, r.device_path);
        if (!m.ok()) {
            switch (m.error) {
                case platform::PathError::NoDrive: case platform::PathError::UnknownDrive:
                case platform::PathError::NotMapped:
                    k.diag.warn(std::string(who) + ": '" + name + "' (-> '" + r.device_path + "') is outside the mapped Xbox namespace: " +
                                platform::to_string(m.error));
                    r.status = st::OBJECT_PATH_NOT_FOUND;
                    break;
                default:
                    k.diag.warn(std::string(who) + ": rejected path '" + name + "': " + platform::to_string(m.error));
                    r.status = st::OBJECT_NAME_INVALID;
                    break;
            }
            return r;
        }
        std::string root = k.cfg.roots.root;
        while (!root.empty() && root.back() == '/') root.pop_back();
        r.drive_root = (m.drive == platform::Drive::D && !k.cfg.roots.game_dir.empty()) ? k.cfg.roots.game_dir
                                                                                         : root + "/" + m.host_dir_prefix;
        // The game tree (read-only drive) goes through the listing cache; writable drives always list afresh.
        CountingLister counted(k.vfs, r.lists, r.list_ns, k.cfg.io_fast_list);
        struct CachedLister final : platform::IDirLister {
            Kernel& k;
            platform::IDirLister& miss;
            CachedLister(Kernel& kk, platform::IDirLister& m) : k(kk), miss(m) {}
            bool list(const std::string& dir, std::vector<std::string>& names) override {
                {
                    std::lock_guard<std::mutex> g(k.io_->dir_mu);
                    auto it = k.io_->game_dirs.find(dir);
                    if (it != k.io_->game_dirs.end()) return names = it->second, true;
                }
                if (!miss.list(dir, names)) return false;
                std::lock_guard<std::mutex> g(k.io_->dir_mu);
                k.io_->game_dirs.emplace(dir, names);
                return true;
            }
        } cached(k, counted);
        struct WrLister final : platform::IDirLister {  // NGB_IO_WR_CACHE: cache drives, valid for one generation
            Kernel& k;
            platform::IDirLister& miss;
            WrLister(Kernel& kk, platform::IDirLister& m) : k(kk), miss(m) {}
            bool list(const std::string& dir, std::vector<std::string>& names) override {
                uint64_t g0;
                {
                    std::lock_guard<std::mutex> g(k.io_->dir_mu);
                    g0 = k.io_->wr_sync();
                    auto it = k.io_->wr_dirs.find(dir);
                    if (it != k.io_->wr_dirs.end()) return ++k.io_->wr_hits, names = it->second, true;
                    ++k.io_->wr_misses;
                }
                if (!miss.list(dir, names)) return false;
                std::lock_guard<std::mutex> g(k.io_->dir_mu);
                if (k.io_->wr_sync() == g0) k.io_->wr_dirs.emplace(dir, names);  // nothing changed while listing
                return true;
            }
        } wr_cached(k, counted);
        r.wr_cached = m.writable && k.io_->wr_cache && m.host_dir_prefix.compare(0, 5, "cache") == 0;
        platform::IDirLister& lister = !m.writable ? static_cast<platform::IDirLister&>(cached)
                                       : r.wr_cached ? static_cast<platform::IDirLister&>(wr_cached)
                                                     : static_cast<platform::IDirLister&>(counted);
        const platform::CaseResolved cr = platform::resolve_case(r.drive_root, m.components, lister);
        if (cr.ambiguous) k.diag.warn(std::string(who) + ": several case variants of '" + name + "'; using " + cr.path);
        r.host_path = cr.path;
        r.writable = m.writable && !(k.saves_blocked.load(std::memory_order_relaxed) && m.host_dir_prefix.compare(0, 5, "saves") == 0);   // saves/ = T:, U: and E:\\TDATA|UDATA
        r.dvd = m.drive == platform::Drive::D;
        return r;
    }

    // mkdir -p for the drive's directory under the root (writable drives exist on a real Xbox before any file does).
    static void ensure_drive_root(Kernel& k, const std::string& dir) {
        std::string root = k.cfg.roots.root;
        while (!root.empty() && root.back() == '/') root.pop_back();
        std::string cur = root;
        VfsStat s;
        if (k.vfs.stat(cur, s) != VfsError::Ok) k.vfs.mkdir(cur);
        const std::string rest = dir.size() > root.size() ? dir.substr(root.size() + 1) : std::string();
        size_t i = 0;
        while (i < rest.size()) {
            size_t j = rest.find('/', i);
            if (j == std::string::npos) j = rest.size();
            cur += "/" + rest.substr(i, j - i);
            if (k.vfs.stat(cur, s) != VfsError::Ok) k.vfs.mkdir(cur);
            i = j + 1;
        }
    }

    // NGB_IO_WR_CACHE (r.wr_cached): ensure_drive_root / recover_shadow at most once per path and generation. Each
    // records the generation read after it ran, so its own mkdir or rename does not void the record.
    template <class Fn>
    static void once(Kernel& k, std::unordered_set<std::string> Kernel::IoState::*set, const std::string& key, Fn fn) {
        {
            std::lock_guard<std::mutex> g(k.io_->dir_mu);
            k.io_->wr_sync();
            if ((k.io_.get()->*set).count(key)) return void(++k.io_->wr_hits);
            ++k.io_->wr_misses;
        }
        fn();
        std::lock_guard<std::mutex> g(k.io_->dir_mu);
        k.io_->wr_sync();
        (k.io_.get()->*set).insert(key);
    }
#if defined(NGB_HAVE_ZSTD)
    // NGB_IO_OPEN_PREFETCH: the game opened `r` (game tree); warm the next files of its learned sequence. Paths come back
    // normalised (lower case, below "d:"); their host spelling is taken from the folder cache when it knows it (no I/O
    // here), else the normalised name is used as is (a miss on a case-sensitive host only skips the warm-up).
    static void open_prefetch(Kernel& k, const Resolved& r) {
        if (!k.io_->zpack || r.host_path.size() <= r.drive_root.size() || r.host_path.compare(0, r.drive_root.size(), r.drive_root) != 0)
            return;
        const std::string rel = r.host_path.substr(r.drive_root.size() + 1);
        const std::vector<std::string> next = k.io_->opf->on_open("d:/" + rel, k.sched.interrupt_time() * 100);
        for (const std::string& p : next) {
            std::string host = r.drive_root;
            size_t i = 0;
            while (i <= p.size()) {
                size_t j = p.find('/', i);
                if (j == std::string::npos) j = p.size();
                const std::string want = p.substr(i, j - i);
                std::string chosen = want;
                {
                    std::lock_guard<std::mutex> g(k.io_->dir_mu);
                    auto it = k.io_->game_dirs.find(host);
                    if (it != k.io_->game_dirs.end())
                        for (const auto& n : it->second)
                            if (platform::fold_equal(n, want)) { chosen = n; break; }
                }
                host += "/" + chosen;
                i = j + 1;
            }
            k.io_->zpack->warm(host, 1);
            std::lock_guard<std::mutex> g(k.io_->mu);
            ++k.io_->st.opf_warms;
        }
    }
#endif

    // The backend listing of a cache-drive folder for NtQueryDirectoryFile, shared while nothing changed (wr_entries).
    static VfsError list_entries_cached(Kernel& k, const std::string& dir, std::vector<VfsEntry>& out) {
        uint64_t g0;
        {
            std::lock_guard<std::mutex> g(k.io_->dir_mu);
            g0 = k.io_->be->content_generation();
            if (g0 != k.io_->wr_entries_gen) k.io_->wr_entries.clear(), k.io_->wr_entries_gen = g0;
            auto it = k.io_->wr_entries.find(dir);
            if (it != k.io_->wr_entries.end()) return ++k.io_->wr_dir_hits, out = it->second, VfsError::Ok;
            ++k.io_->wr_dir_misses;
        }
        const VfsError e = k.vfs.list_dir(dir, out);
        if (e != VfsError::Ok) return e;  // errors are not kept: the next query asks the backend again
        std::lock_guard<std::mutex> g(k.io_->dir_mu);
        if (k.io_->be->content_generation() == g0 && k.io_->wr_entries_gen == g0) k.io_->wr_entries.emplace(dir, out);
        return e;
    }
    static VfsError stat_cached(Kernel& k, const Resolved& r, VfsStat& out) {
        if (!r.wr_cached) return k.vfs.stat(r.host_path, out);
        Kernel::IoState& io = *k.io_;
        uint64_t m0, c0;
        {
            std::lock_guard<std::mutex> g(io.dir_mu);
            m0 = io.be->generation();
            c0 = io.be->content_generation();
            if (m0 != io.wr_neg_gen) io.wr_neg.clear(), io.wr_neg_gen = m0;
            if (c0 != io.wr_pos_gen) io.wr_pos.clear(), io.wr_pos_gen = c0;
            auto n = io.wr_neg.find(r.host_path);
            if (n != io.wr_neg.end()) return ++io.wr_stat_hits, n->second;
            auto p = io.wr_pos.find(r.host_path);
            if (p != io.wr_pos.end()) return ++io.wr_stat_hits, out = p->second, VfsError::Ok;
            ++io.wr_stat_misses;
        }
        const VfsError e = k.vfs.stat(r.host_path, out);
        std::lock_guard<std::mutex> g(io.dir_mu);
        if ((e == VfsError::NotFound || e == VfsError::ParentNotFound) && io.be->generation() == m0 && io.wr_neg_gen == m0)
            io.wr_neg.emplace(r.host_path, e);
        else if (e == VfsError::Ok && io.be->content_generation() == c0 && io.wr_pos_gen == c0)
            io.wr_pos.emplace(r.host_path, out);
        return e;
    }
    static void ensure_drive_root_once(Kernel& k, const Resolved& r) {
        if (!r.wr_cached) return ensure_drive_root(k, r.drive_root);
        once(k, &Kernel::IoState::wr_ensured, r.drive_root, [&] { ensure_drive_root(k, r.drive_root); });
    }
    static void recover_shadow_once(Kernel& k, const Resolved& r) {
        if (!r.wr_cached) return recover_shadow(k, r.host_path);
        once(k, &Kernel::IoState::wr_checked, r.host_path, [&] { recover_shadow(k, r.host_path); });
    }

    // A shadow file whose target is gone is a finished overwrite cut between "remove target" and "rename shadow"
    // (commit_shadow removes the target only after the shadow is complete and flushed): finish the move. A shadow next
    // to an existing target is an unfinished write and is ignored (the next shadowed open truncates it).
    static void recover_shadow(Kernel& k, const std::string& host_path) {
        VfsStat s;
        const std::string tmp = host_path + kShadowSuffix;
        if (k.vfs.stat(host_path, s) == VfsError::NotFound && k.vfs.stat(tmp, s) == VfsError::Ok && !s.is_dir &&
            k.vfs.rename(tmp, host_path) == VfsError::Ok)
            k.diag.warn("file: finished an interrupted save of '" + host_path + "'");
    }

    // Moves the finished shadow over its target: flush, close, rename (atomic where the host allows replacing an
    // existing name), otherwise remove the target and rename (recover_shadow covers a stop in between).
    static VfsError commit_shadow(IVfs& v, Kernel::FileState& f) {
        if (f.fd) {
            v.flush(f.fd);
            v.close(f.fd);
            f.fd = 0;
        }
        const std::string tmp = f.shadow_path;
        f.shadow_path.clear();
        if (v.rename(tmp, f.host_path) == VfsError::Ok) return VfsError::Ok;
        VfsStat s;
        if (v.stat(f.host_path, s) == VfsError::Ok) {
            const VfsError re = v.remove(f.host_path);
            if (re != VfsError::Ok) return re;
        }
        return v.rename(tmp, f.host_path);
    }

    // A stale shadow beside a name that is being deleted or renamed away must go first, or recover_shadow would bring a
    // torn file back under that name. (Shadow first: a stop in between leaves the target, never a torn file.)
    static void drop_stale_shadow(IVfs& v, const std::string& host_path) { v.remove(host_path + kShadowSuffix); }

    static void write_times(Kernel& k, uint32_t va, uint64_t t) {
        for (int i = 0; i < 4; ++i) k.mem.wr64(va + 8 * i, t);
    }

    static uint32_t attributes(const VfsStat& s, bool dvd) {
        if (s.is_dir) return fa::ATTRIBUTE_DIRECTORY | ((s.read_only || dvd) ? fa::ATTRIBUTE_READONLY : 0);
        return (s.read_only || dvd) ? fa::ATTRIBUTE_READONLY : fa::ATTRIBUTE_NORMAL;
    }

    static void network_open(Kernel& k, uint32_t va, const VfsStat& s, bool dvd) {
        write_times(k, va, s.mtime);
        k.mem.wr64(va + 0x20, alloc_size(s.size));
        k.mem.wr64(va + 0x28, s.size);
        k.mem.wr32(va + 0x30, attributes(s, dvd));
        k.mem.wr32(va + 0x34, 0);
    }
};

NTSTATUS Kernel::create_file(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va,
                             uint32_t disposition, uint32_t options, const char* who) {
    if (!mem.valid(handle_va, 4)) return st::ACCESS_VIOLATION;
    if (disposition > fa::OVERWRITE_IF) return st::INVALID_PARAMETER;
    struct OpenTimer {   // every return below counts: the host time of the open, whatever its result
        Kernel* k;
        int64_t t0 = steady_ns_io();
        int64_t t_resolved = 0, t_statted = 0, t_opened = 0;  // phase ends reached (0 = returned before)
        uint64_t lists = 0, list_ns = 0;
        bool writable = false, ok = false;
        ~OpenTimer() {
            const int64_t t1 = steady_ns_io();
            const auto ns = static_cast<uint64_t>(t1 - t0);
            // Phase split: each phase ends where the next starts; a return inside a phase ends it at t1.
            const int64_t r_end = t_resolved ? t_resolved : t1;
            const int64_t s_end = t_statted ? t_statted : t1;
            const int64_t o_end = t_opened ? t_opened : t1;
            std::lock_guard<std::mutex> g(k->io_->mu);
            IoStats& s = k->io_->st;
            ++s.opens;
            s.open_ns += ns;
            if (ns > s.max_open_ns) s.max_open_ns = ns;
            s.open_resolve_ns += static_cast<uint64_t>(r_end - t0);
            if (t_resolved) s.open_stat_ns += static_cast<uint64_t>(s_end - t_resolved);
            if (t_statted) s.open_vfs_ns += static_cast<uint64_t>(o_end - t_statted);
            s.open_lists += lists;
            s.open_list_ns += list_ns;
            if (!ok) ++s.open_fails, s.open_fail_ns += ns;
            if (writable) ++s.open_writable, s.open_writable_ns += ns;
        }
    } open_timer{this};
    if ((options & fa::DIRECTORY_FILE) && (options & fa::NON_DIRECTORY_FILE)) return st::INVALID_PARAMETER;
    std::string name;
    NTSTATUS err;
    if (!object_name(oa_va, name, err)) return err;
    if (diag.wants(Sev::Debug)) diag.debug(std::string(who) + ": '" + name + "' disposition " + std::to_string(disposition));
    Resolved r = FileOps::resolve(*this, name, who);
    open_timer.lists = r.lists;
    open_timer.list_ns = r.list_ns;
    open_timer.writable = r.writable;
    if (!nt_success(r.status)) return r.status;

    const bool want_write = (access & (fa::GENERIC_WRITE | fa::GENERIC_ALL | fa::WRITE_DATA | fa::APPEND_DATA)) != 0;
    const bool creating = disposition != fa::OPEN && disposition != fa::OVERWRITE;
    if ((want_write || (creating && disposition != fa::OPEN_IF)) && !r.writable) return st::ACCESS_DENIED;
    if (r.writable) FileOps::ensure_drive_root_once(*this, r);

    auto fs = std::make_shared<FileState>();
    fs->xbox_path = r.device_path;
    fs->host_path = r.host_path;
    fs->writable_drive = r.writable;
    fs->wr_cached = r.wr_cached;
    fs->dvd = r.dvd;
    fs->can_read = true;
    fs->can_write = want_write;
    fs->delete_on_close = (options & fa::DELETE_ON_CLOSE) != 0;
    fs->synchronous = (options & (fa::SYNCHRONOUS_IO_ALERT | fa::SYNCHRONOUS_IO_NONALERT)) != 0;
    if (fs->delete_on_close && !r.writable) return st::CANNOT_DELETE;

    uint32_t info = fa::OPENED;
    if (r.writable) FileOps::recover_shadow_once(*this, r);
    open_timer.t_resolved = steady_ns_io();  // name, links, mapping, case resolve, writable-drive setup
    VfsStat s;
    const uint64_t stat_gen = io_->be->generation();  // NGB_IO_OPEN_HINT: the stat stays valid while this holds
    const VfsError se = FileOps::stat_cached(*this, r, s);
    open_timer.t_statted = steady_ns_io();
    if (se == VfsError::Ok) {
        if (s.is_dir) {
            if (options & fa::NON_DIRECTORY_FILE) return st::FILE_IS_A_DIRECTORY;
            if (disposition == fa::CREATE) return st::OBJECT_NAME_COLLISION;
            if (disposition != fa::OPEN && disposition != fa::OPEN_IF) return st::FILE_IS_A_DIRECTORY;
            fs->is_dir = true;
            fs->can_write = false;
        } else {
            if (options & fa::DIRECTORY_FILE) return st::NOT_A_DIRECTORY;
            if (disposition == fa::CREATE) return st::OBJECT_NAME_COLLISION;
            const bool trunc = disposition == fa::OVERWRITE || disposition == fa::OVERWRITE_IF || disposition == fa::SUPERSEDE;
            if (trunc && !r.writable) return st::ACCESS_DENIED;
            if (trunc && !fs->delete_on_close) fs->shadow_path = r.host_path + kShadowSuffix;
            const bool hint = cfg.io_open_hint && io_->be->generation() == stat_gen;  // no name changed since the stat
            const VfsError oe =
                !fs->shadow_path.empty() ? vfs.open(fs->shadow_path, true, true, true, fs->fd)
                : hint ? vfs.open_known(r.host_path, want_write || trunc, false, trunc, s, fs->fd)
                       : vfs.open(r.host_path, want_write || trunc, false, trunc, fs->fd);
            if (oe != VfsError::Ok) return from_vfs(oe);
            info = disposition == fa::SUPERSEDE ? fa::SUPERSEDED : trunc ? fa::OVERWRITTEN : fa::OPENED;
        }
    } else {
        if (se != VfsError::NotFound && se != VfsError::ParentNotFound) return from_vfs(se);
        if (disposition == fa::OPEN || disposition == fa::OVERWRITE)
            return se == VfsError::ParentNotFound ? st::OBJECT_PATH_NOT_FOUND : st::OBJECT_NAME_NOT_FOUND;
        if (!r.writable) return st::ACCESS_DENIED;
        if (options & fa::DIRECTORY_FILE) {
            const VfsError me = vfs.mkdir(r.host_path);
            if (me != VfsError::Ok) return from_vfs(me);
            fs->is_dir = true;
            fs->can_write = false;
        } else {
            const VfsError oe = vfs.open(r.host_path, true, true, true, fs->fd);
            if (oe != VfsError::Ok) return from_vfs(oe);
        }
        info = fa::CREATED;
    }
    open_timer.t_opened = steady_ns_io();

    uint32_t body = 0, h = 0;
    NTSTATUS s2 = ob.create(ObType::File, "", body);
    if (!nt_success(s2)) {
        if (fs->fd) vfs.close(fs->fd);
        return s2;
    }
    Object* o = ob.get(body);
    o->ext = fs;
    IVfs* v = &vfs;
    Diag* dg = &diag;
    std::shared_ptr<IoState::Closes> closes = io_ ? io_->closes : nullptr;
    o->on_delete = [v, dg, closes](Object& obj) {
        const auto c0 = std::chrono::steady_clock::now();
        auto* f = static_cast<FileState*>(obj.ext.get());
        if (!f->shadow_path.empty() && !f->delete_on_close) {
            const VfsError e = FileOps::commit_shadow(*v, *f);
            if (e != VfsError::Ok) dg->error("file: could not replace '" + f->host_path + "' with its new contents (" + to_string(e) + ")");
        }
        if (f->fd) v->close(f->fd);
        f->fd = 0;
        if (!f->shadow_path.empty()) v->remove(f->shadow_path);  // deleted before commit: drop the new bytes
        if (f->delete_on_close) {
            FileOps::drop_stale_shadow(*v, f->host_path);
            v->remove(f->host_path);
        }
        if (closes)
            closes->add(static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - c0).count()));
    };
    s2 = ob.insert_handle(body, h);
    ob.dereference(body);  // the handle now holds the only reference
    if (!nt_success(s2)) return s2;
    mem.wr32(handle_va, h);
    if (diag.wants(Sev::Debug)) diag.debug(std::string(who) + ": handle " + hex32(h) + " for '" + name + "'");
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, info);
    }
    open_timer.ok = true;
#if defined(NGB_HAVE_ZSTD)
    if (io_->opf && r.dvd && !fs->is_dir) FileOps::open_prefetch(*this, r);
#endif
    return st::SUCCESS;
}

Kernel::FileState* Kernel::file_of(uint32_t handle, NTSTATUS& err) {
    Object* o = ob.from_handle(handle);
    if (!o) { err = st::INVALID_HANDLE; return nullptr; }
    if (o->type != ObType::File || !o->ext) { err = st::OBJECT_TYPE_MISMATCH; return nullptr; }
    err = st::SUCCESS;
    return static_cast<FileState*>(o->ext.get());
}

NTSTATUS Kernel::NtCreateFile(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va, uint32_t,
                              uint32_t, uint32_t, uint32_t disposition, uint32_t options) {
    return create_file(handle_va, access, oa_va, iosb_va, disposition, options, "NtCreateFile");
}

NTSTATUS Kernel::IoCreateFile(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va, uint32_t,
                              uint32_t, uint32_t, uint32_t disposition, uint32_t create_options, uint32_t) {
    return create_file(handle_va, access, oa_va, iosb_va, disposition, create_options, "IoCreateFile");
}

NTSTATUS Kernel::NtOpenFile(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va, uint32_t,
                            uint32_t options) {
    return create_file(handle_va, access, oa_va, iosb_va, fa::OPEN, options, "NtOpenFile");
}

NTSTATUS Kernel::NtReadFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t apc_ctx, uint32_t iosb_va, uint32_t buf,
                            uint32_t len, uint32_t offset_va) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (f->is_dir) return st::INVALID_PARAMETER;
    if (!f->can_read) return st::ACCESS_DENIED;
    uint64_t off = f->pos;
    if (offset_va) {
        const uint64_t o = mem.rd64(offset_va);
        if (o != 0xFFFFFFFFFFFFFFFEull) off = o;  // FILE_USE_FILE_POINTER_POSITION
    }
    uint8_t* dst = len ? mem.ptr(buf, len) : nullptr;
    if (len && !dst) return st::ACCESS_VIOLATION;
    uint64_t size = 0;
    vfs.size(f->fd, size);
    uint32_t got = 0;
    NTSTATUS result = st::SUCCESS;
    if (len && off >= size) {
        result = st::END_OF_FILE;
    } else if (len && (event || apc) && !f->synchronous && !f->writable_drive && io_->async) {
        // Read-only drives only: on a writable drive a write, truncation, rename or shadow commit could race the
        // worker's read of the same fd, and saves are small (the save path stays as it is).
        return read_async(h, f, event, apc, apc_ctx, iosb_va, buf, len, off, size);
    } else {
        const auto t0 = std::chrono::steady_clock::now();
        const int64_t c0 = io_cpu_now();
        ngb::prof::GuestScope zone(ngb::prof::kIo);
        io_slow(cfg.io_slow_us);
        const VfsError e = vfs.read(f->fd, off, dst, len, got);
        io_record(*f, off, len, got,
                  std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(),
                  io_cpu_now() - c0, 'S');
        if (e != VfsError::Ok) return from_vfs(e);
        f->pos = off + got;
    }
    if (iosb_va) {
        mem.wr32(iosb_va, result);
        mem.wr32(iosb_va + 4, got);
    }
    if (apc) diag.error("NtReadFile: APC completion routine " + hex32(apc) + " is not supported (request completed synchronously)");
    if (event) NtSetEvent(event, 0);
    return result;
}

NTSTATUS Kernel::NtWriteFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t, uint32_t iosb_va, uint32_t buf,
                             uint32_t len, uint32_t offset_va) {
    NGB_IO_TIMED(writes, write_ns);
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (f->is_dir) return st::INVALID_PARAMETER;
    if (!f->can_write) return st::ACCESS_DENIED;
    uint64_t off = f->pos;
    if (offset_va) {
        const uint64_t o = mem.rd64(offset_va);
        if (o == 0xFFFFFFFFFFFFFFFFull) vfs.size(f->fd, off);  // FILE_WRITE_TO_END_OF_FILE
        else if (o != 0xFFFFFFFFFFFFFFFEull) off = o;
    }
    const uint8_t* src = len ? mem.ptr(buf, len) : nullptr;
    if (len && !src) return st::ACCESS_VIOLATION;
    uint32_t put = 0;
    const VfsError e = vfs.write(f->fd, off, src, len, put);
    if (e != VfsError::Ok) return from_vfs(e);
    f->pos = off + put;
    {
        std::lock_guard<std::mutex> g(io_->mu);
        io_->st.write_bytes += put;
    }
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, put);
    }
    if (apc) diag.error("NtWriteFile: APC completion routine " + hex32(apc) + " is not supported (request completed synchronously)");
    if (event) NtSetEvent(event, 0);
    return st::SUCCESS;
}

NTSTATUS Kernel::NtQueryInformationFile(uint32_t h, uint32_t iosb_va, uint32_t info, uint32_t len, uint32_t cls) {
    NGB_IO_TIMED(query_infos, query_info_ns);
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    VfsStat s;
    if (f->fd) {
        s.is_dir = false;
        vfs.size(f->fd, s.size);
        VfsStat full;
        if (vfs.stat(f->host_path, full) == VfsError::Ok) s.mtime = full.mtime, s.read_only = full.read_only;
    } else if (vfs.stat(f->host_path, s) != VfsError::Ok) {
        s = VfsStat{};
        s.is_dir = f->is_dir;
    }
    uint32_t need = 0;
    switch (cls) {
        case kClass_Position: need = 8; break;
        case kClass_Standard: need = 24; break;
        case kClass_Basic: need = 40; break;
        case kClass_NetworkOpen: need = 56; break;
        default:
            diag.warn("NtQueryInformationFile: information class " + std::to_string(cls) + " is not supported");
            return st::INVALID_INFO_CLASS;
    }
    if (len < need) return st::INFO_LENGTH_MISMATCH;
    switch (cls) {
        case kClass_Position: mem.wr64(info, f->pos); break;
        case kClass_Standard:
            mem.wr64(info, alloc_size(s.size));
            mem.wr64(info + 8, s.size);
            mem.wr32(info + 16, 1);
            mem.wr8(info + 20, f->delete_on_close ? 1 : 0);
            mem.wr8(info + 21, f->is_dir ? 1 : 0);
            mem.wr16(info + 22, 0);
            break;
        case kClass_Basic:
            FileOps::write_times(*this, info, s.mtime);
            mem.wr32(info + 32, FileOps::attributes(s, f->dvd));
            mem.wr32(info + 36, 0);
            break;
        case kClass_NetworkOpen: FileOps::network_open(*this, info, s, f->dvd); break;
    }
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, need);
    }
    return st::SUCCESS;
}

NTSTATUS Kernel::NtSetInformationFile(uint32_t h, uint32_t iosb_va, uint32_t info, uint32_t len, uint32_t cls) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    NTSTATUS result = st::SUCCESS;
    switch (cls) {
        case kClass_Position:
            if (len < 8) return st::INFO_LENGTH_MISMATCH;
            f->pos = mem.rd64(info);
            break;
        case kClass_EndOfFile:
        case kClass_Allocation: {
            if (len < 8) return st::INFO_LENGTH_MISMATCH;
            if (cls == kClass_Allocation) break;  // allocation size is advisory here
            if (!f->can_write || !f->fd) return st::ACCESS_DENIED;
            const VfsError e = vfs.truncate(f->fd, mem.rd64(info));
            if (e != VfsError::Ok) return from_vfs(e);
            break;
        }
        case kClass_Disposition:
            if (len < 1) return st::INFO_LENGTH_MISMATCH;
            if (!f->writable_drive) return st::CANNOT_DELETE;
            f->delete_on_close = mem.rd8(info) != 0;
            break;
        case kClass_Basic:
            if (len < 36) return st::INFO_LENGTH_MISMATCH;
            diag.debug("NtSetInformationFile: FileBasicInformation ignored (times/attributes are not stored)");
            break;
        case kClass_Rename: {
            if (len < 16) return st::INFO_LENGTH_MISMATCH;
            if (!f->writable_drive || f->is_dir) return st::ACCESS_DENIED;
            const bool replace = mem.rd8(info) != 0;
            const uint32_t root = mem.rd32(info + 4);
            std::string target = read_ansi(info + 8);
            if (root) {
                Object* r = ob.from_handle(root);
                if (!r || r->type != ObType::File) return st::INVALID_HANDLE;
                target = static_cast<FileState*>(r->ext.get())->xbox_path + "\\" + target;
            }
            Resolved r = FileOps::resolve(*this, target, "NtSetInformationFile(rename)");
            if (!nt_success(r.status)) return r.status;
            if (!r.writable) return st::ACCESS_DENIED;
            VfsStat ts;
            if (vfs.stat(r.host_path, ts) == VfsError::Ok) {
                if (!replace) return st::OBJECT_NAME_COLLISION;
                if (ts.is_dir) return st::ACCESS_DENIED;
                FileOps::drop_stale_shadow(vfs, r.host_path);
                vfs.remove(r.host_path);
            }
            if (!f->shadow_path.empty()) {
                const VfsError ce = FileOps::commit_shadow(vfs, *f);  // the renamed file carries the new contents
                if (ce != VfsError::Ok) return from_vfs(ce);
            }
            const bool w = f->can_write;
            if (f->fd) vfs.close(f->fd);
            f->fd = 0;
            FileOps::drop_stale_shadow(vfs, f->host_path);
            const VfsError e = vfs.rename(f->host_path, r.host_path);
            const std::string reopen = e == VfsError::Ok ? r.host_path : f->host_path;
            vfs.open(reopen, w, false, false, f->fd);
            if (e != VfsError::Ok) return from_vfs(e);
            f->host_path = r.host_path;
            f->xbox_path = r.device_path;
            break;
        }
        default:
            diag.warn("NtSetInformationFile: information class " + std::to_string(cls) + " is not supported");
            return st::INVALID_INFO_CLASS;
    }
    if (iosb_va) {
        mem.wr32(iosb_va, result);
        mem.wr32(iosb_va + 4, 0);
    }
    return result;
}

NTSTATUS Kernel::NtQueryDirectoryFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t, uint32_t iosb_va,
                                      uint32_t info, uint32_t len, uint32_t cls, uint32_t mask_va, uint32_t restart) {
    NGB_IO_TIMED(query_dirs, query_dir_ns);
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (!f->is_dir) return st::INVALID_PARAMETER;
    if (cls != kClass_Directory) {
        diag.warn("NtQueryDirectoryFile: information class " + std::to_string(cls) + " is not supported");
        return st::INVALID_INFO_CLASS;
    }
    if (apc) diag.error("NtQueryDirectoryFile: APC completion routine is not supported");
    if (!f->listed || (restart & 0xFF)) {
        f->entries.clear();
        const VfsError e = f->wr_cached ? FileOps::list_entries_cached(*this, f->host_path, f->entries)
                                        : vfs.list_dir(f->host_path, f->entries);
        if (e != VfsError::Ok && e != VfsError::NotFound) return from_vfs(e);
        // Shadow files are ours: finish an interrupted save whose target is gone, then hide them all.
        bool recovered = false;
        for (const VfsEntry& en : f->entries)
            if (is_shadow_name(en.name)) {
                const std::string target = f->host_path + "/" + en.name.substr(0, en.name.size() - (sizeof kShadowSuffix - 1));
                VfsStat ts;
                if (vfs.stat(target, ts) == VfsError::NotFound) {
                    FileOps::recover_shadow(*this, target);
                    recovered = true;
                }
            }
        if (recovered) vfs.list_dir(f->host_path, f->entries);
        f->entries.erase(std::remove_if(f->entries.begin(), f->entries.end(),
                                        [](const VfsEntry& en) { return is_shadow_name(en.name); }),
                         f->entries.end());
        // Deterministic order (case-insensitive name). The real FATX/XDVDFS order is on-disk order: unverified.
        std::sort(f->entries.begin(), f->entries.end(), [](const VfsEntry& a, const VfsEntry& b) {
            return ObjectManager::fold(a.name) < ObjectManager::fold(b.name);
        });
        f->cursor = 0;
        f->returned_any = false;
        if (mask_va) {
            const std::string m = read_ansi(mask_va);
            f->mask = m.empty() ? "*" : m;
        } else if (!f->listed) {
            f->mask = "*";
        }
        f->listed = true;
    }
    while (f->cursor < f->entries.size() && !wild_match(f->mask, f->entries[f->cursor].name)) ++f->cursor;
    if (f->cursor >= f->entries.size()) {
        const NTSTATUS s = f->returned_any ? st::NO_MORE_FILES : st::NO_SUCH_FILE;
        if (iosb_va) {
            mem.wr32(iosb_va, s);
            mem.wr32(iosb_va + 4, 0);
        }
        return s;
    }
    const VfsEntry& e = f->entries[f->cursor];
    const uint32_t need = 0x40 + static_cast<uint32_t>(e.name.size());
    if (len < need) return st::BUFFER_OVERFLOW;  // entry stays queued for the next call
    mem.wr32(info, 0);                           // NextEntryOffset: one entry per call
    mem.wr32(info + 4, static_cast<uint32_t>(f->cursor));
    FileOps::write_times(*this, info + 8, e.st.mtime);
    mem.wr64(info + 0x28, e.st.size);
    mem.wr64(info + 0x30, alloc_size(e.st.size));
    mem.wr32(info + 0x38, FileOps::attributes(e.st, f->dvd));
    mem.wr32(info + 0x3C, static_cast<uint32_t>(e.name.size()));
    mem.write(info + 0x40, e.name.data(), static_cast<uint32_t>(e.name.size()));
    ++f->cursor;
    f->returned_any = true;
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, need);
    }
    if (event) NtSetEvent(event, 0);
    return st::SUCCESS;
}

NTSTATUS Kernel::NtQueryFullAttributesFile(uint32_t oa_va, uint32_t info_va) {
    NGB_IO_TIMED(query_attrs, query_attr_ns);
    std::string name;
    NTSTATUS err;
    if (!object_name(oa_va, name, err)) return err;
    Resolved r = FileOps::resolve(*this, name, "NtQueryFullAttributesFile");
    if (!nt_success(r.status)) return r.status;
    VfsStat s;
    const VfsError e = vfs.stat(r.host_path, s);
    if (e != VfsError::Ok) return from_vfs(e);
    FileOps::network_open(*this, info_va, s, r.dvd);
    return st::SUCCESS;
}

NTSTATUS Kernel::NtQueryVolumeInformationFile(uint32_t h, uint32_t iosb_va, uint32_t info, uint32_t len, uint32_t cls) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    // DVD: 2048-byte sectors, 1 per unit, nothing free. HDD (FATX): 512-byte sectors, 32 per 16 KB cluster.
    const uint32_t bps = f->dvd ? 2048 : 512, spu = f->dvd ? 1 : 32, unit = bps * spu;
    const uint64_t total = vfs.total_bytes(f->host_path) / unit;
    const uint64_t avail = f->dvd ? 0 : vfs.free_bytes(f->host_path) / unit;
    uint32_t need = 0;
    switch (cls) {
        case kFs_Size:
            need = 24;
            if (len < need) return st::INFO_LENGTH_MISMATCH;
            mem.wr64(info, total);
            mem.wr64(info + 8, avail);
            mem.wr32(info + 16, spu);
            mem.wr32(info + 20, bps);
            break;
        case kFs_FullSize:
            need = 32;
            if (len < need) return st::INFO_LENGTH_MISMATCH;
            mem.wr64(info, total);
            mem.wr64(info + 8, avail);
            mem.wr64(info + 16, avail);
            mem.wr32(info + 24, spu);
            mem.wr32(info + 28, bps);
            break;
        case kFs_Device:
            need = 8;
            if (len < need) return st::INFO_LENGTH_MISMATCH;
            mem.wr32(info, f->dvd ? 0x02 : 0x07);  // FILE_DEVICE_CD_ROM / FILE_DEVICE_DISK
            mem.wr32(info + 4, f->dvd ? 0x1 : 0);  // FILE_REMOVABLE_MEDIA for the DVD
            break;
        case kFs_Volume:
        case kFs_Attribute:
        default:
            diag.warn("NtQueryVolumeInformationFile: information class " + std::to_string(cls) + " is not supported");
            return st::INVALID_INFO_CLASS;
    }
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, need);
    }
    return st::SUCCESS;
}

NTSTATUS Kernel::NtDeleteFile(uint32_t oa_va) {
    std::string name;
    NTSTATUS err;
    if (!object_name(oa_va, name, err)) return err;
    Resolved r = FileOps::resolve(*this, name, "NtDeleteFile");
    if (!nt_success(r.status)) return r.status;
    if (!r.writable) return st::CANNOT_DELETE;
    FileOps::drop_stale_shadow(vfs, r.host_path);
    return from_vfs(vfs.remove(r.host_path));
}

NTSTATUS Kernel::NtFlushBuffersFile(uint32_t h, uint32_t iosb_va) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (f->fd) {
        const VfsError e = vfs.flush(f->fd);
        if (e != VfsError::Ok) return from_vfs(e);
    }
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, 0);
    }
    return st::SUCCESS;
}

NTSTATUS Kernel::NtDeviceIoControlFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t, uint32_t iosb_va,
                                       uint32_t code, uint32_t, uint32_t, uint32_t out, uint32_t out_len) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (apc) diag.error("NtDeviceIoControlFile: APC completion routine " + hex32(apc) + " is not supported");
    const int part = hdd_partition(f->xbox_path);
    const HddPartition* p = part >= 0 ? &kHddPartitions[part] : nullptr;
    uint32_t got = 0;
    NTSTATUS result = st::SUCCESS;
    switch (code) {
        case kIoctlDiskGetDriveGeometry:
            // DISK_GEOMETRY: Cylinders (i64), MediaType, TracksPerCylinder, SectorsPerTrack, BytesPerSector. A partition
            // reports itself as one track per cylinder, one sector per track, so Cylinders is its sector count.
            if (!p) { result = st::INVALID_DEVICE_REQUEST; break; }
            if (out_len < 24) { result = st::BUFFER_TOO_SMALL; break; }
            if (!mem.valid(out, 24)) return st::ACCESS_VIOLATION;
            mem.wr64(out, p->length / kHddSector);
            mem.wr32(out + 8, 12);  // FixedMedia
            mem.wr32(out + 12, 1);
            mem.wr32(out + 16, 1);
            mem.wr32(out + 20, kHddSector);
            got = 24;
            break;
        case kIoctlDiskGetPartitionInfo:
            // PARTITION_INFORMATION: StartingOffset, PartitionLength (i64), HiddenSectors, PartitionNumber, then the
            // PartitionType, BootIndicator, RecognizedPartition and RewritePartition bytes.
            if (!p) { result = st::INVALID_DEVICE_REQUEST; break; }
            if (out_len < 32) { result = st::BUFFER_TOO_SMALL; break; }
            if (!mem.valid(out, 32)) return st::ACCESS_VIOLATION;
            mem.wr64(out, p->start);
            mem.wr64(out + 8, p->length);
            mem.wr32(out + 16, 0);
            mem.wr32(out + 20, static_cast<uint32_t>(part));
            mem.wr32(out + 24, part ? 0x00000100u : 0);  // type 0, not bootable, recognized (data partitions), no rewrite
            mem.wr32(out + 28, 0);
            got = 32;
            break;
        default:
            diag.warn("NtDeviceIoControlFile: control code " + hex32(code) + " on '" + f->xbox_path + "' is not supported");
            result = st::INVALID_DEVICE_REQUEST;
            break;
    }
    if (iosb_va && nt_success(result)) {
        mem.wr32(iosb_va, result);
        mem.wr32(iosb_va + 4, got);
    }
    if (event && nt_success(result)) NtSetEvent(event, 0);
    return result;
}

NTSTATUS Kernel::NtFsControlFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t, uint32_t iosb_va, uint32_t code,
                                 uint32_t, uint32_t, uint32_t, uint32_t) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (apc) diag.error("NtFsControlFile: APC completion routine " + hex32(apc) + " is not supported");
    NTSTATUS result = st::SUCCESS;
    switch (code) {
        case kFsctlDismountVolume:
            // A host folder backs the volume: nothing is mounted to drop. Only the bare partition device takes it.
            if (hdd_partition(f->xbox_path) < 0) result = st::INVALID_DEVICE_REQUEST;
            break;
        default:
            diag.warn("NtFsControlFile: control code " + hex32(code) + " on '" + f->xbox_path + "' is not supported");
            result = st::INVALID_DEVICE_REQUEST;
            break;
    }
    if (iosb_va && nt_success(result)) {
        mem.wr32(iosb_va, result);
        mem.wr32(iosb_va + 4, 0);
    }
    if (event && nt_success(result)) NtSetEvent(event, 0);
    return result;
}

NTSTATUS Kernel::IoCreateSymbolicLink(uint32_t link_va, uint32_t target_va) {
    const std::string link = read_ansi(link_va), target = read_ansi(target_va);
    const NTSTATUS s = ob.create_symlink(link, target);
    if (nt_success(s)) diag.debug("IoCreateSymbolicLink " + link + " -> " + target);
    return s;
}

NTSTATUS Kernel::IoDeleteSymbolicLink(uint32_t link_va) { return ob.delete_symlink(read_ansi(link_va)); }

NTSTATUS Kernel::NtOpenSymbolicLinkObject(uint32_t handle_va, uint32_t oa_va) {
    std::string name;
    NTSTATUS err;
    if (!object_name(oa_va, name, err)) return err;
    uint32_t body = 0, h = 0;
    NTSTATUS s = ob.by_name(name, static_cast<uint32_t>(ObType::SymbolicLink), body, false);
    if (!nt_success(s)) return s;
    s = ob.insert_handle(body, h);
    if (nt_success(s)) mem.wr32(handle_va, h);
    return s;
}

NTSTATUS Kernel::NtQuerySymbolicLinkObject(uint32_t h, uint32_t target_va, uint32_t returned_len_va) {
    Object* o = ob.from_handle(h);
    if (!o) return st::INVALID_HANDLE;
    if (o->type != ObType::SymbolicLink) return st::OBJECT_TYPE_MISMATCH;
    const std::string& t = o->link_target;
    if (returned_len_va) mem.wr32(returned_len_va, static_cast<uint32_t>(t.size()));
    const uint16_t max = mem.rd16(target_va + 2);
    if (t.size() > max) return st::BUFFER_TOO_SMALL;
    mem.write(mem.rd32(target_va + 4), t.data(), static_cast<uint32_t>(t.size()));
    mem.wr16(target_va, static_cast<uint16_t>(t.size()));
    return st::SUCCESS;
}

// ---------------------------------------------------------------------------------------------------------------------
// File I/O stack, overlapped reads and the I/O trace (ADR 0030 item (m), docs/architecture/IO_PREFETCH.md)
//
// Stack: backend IVfs -> [ZpackVfs over game/ (builds with NGB_HAVE_ZSTD), read-ahead on the I/O worker] -> Kernel.
// Without zpack but with overlapped reads on, a LockedVfs serialises the backend so the worker may read through it.
//
// Overlapped read: the request is queued (IOSB.Status = STATUS_PENDING, the event reset, file and event objects
// referenced), the worker reads into a host buffer, and a deferred scheduler callback (ISched::defer, a guest-time
// point) completes the oldest outstanding request: it waits for the worker if the worker is reading it, reads it
// itself if the worker has not started it (no waiting on a host thread wake-up), copies the bytes
// into the guest buffer, writes the IOSB, sets the event and queues the APC. One callback per request, each
// completing the oldest one, so requests always complete in the order the guest issued them, whatever the host timing.
// Nothing guest-visible happens on the worker thread.
// ---------------------------------------------------------------------------------------------------------------------
namespace {

class LockedVfs final : public IVfs {
public:
    explicit LockedVfs(IVfs& v) : v_(v) {}
#define NGB_LOCKED(expr)                     \
    std::lock_guard<std::mutex> g(mu_);      \
    return expr
    VfsError stat(const std::string& p, VfsStat& o) override { NGB_LOCKED(v_.stat(p, o)); }
    VfsError open(const std::string& p, bool w, bool c, bool t, Fd& fd) override { NGB_LOCKED(v_.open(p, w, c, t, fd)); }
    VfsError close(Fd fd) override { NGB_LOCKED(v_.close(fd)); }
    VfsError read(Fd fd, uint64_t off, void* d, uint32_t n, uint32_t& got) override { NGB_LOCKED(v_.read(fd, off, d, n, got)); }
    VfsError write(Fd fd, uint64_t off, const void* s, uint32_t n, uint32_t& put) override {
        NGB_LOCKED(v_.write(fd, off, s, n, put));
    }
    VfsError size(Fd fd, uint64_t& o) override { NGB_LOCKED(v_.size(fd, o)); }
    VfsError truncate(Fd fd, uint64_t n) override { NGB_LOCKED(v_.truncate(fd, n)); }
    VfsError flush(Fd fd) override { NGB_LOCKED(v_.flush(fd)); }
    VfsError mkdir(const std::string& p) override { NGB_LOCKED(v_.mkdir(p)); }
    VfsError remove(const std::string& p) override { NGB_LOCKED(v_.remove(p)); }
    VfsError rename(const std::string& a, const std::string& b) override { NGB_LOCKED(v_.rename(a, b)); }
    VfsError list_dir(const std::string& p, std::vector<VfsEntry>& o) override { NGB_LOCKED(v_.list_dir(p, o)); }
    VfsError list_names(const std::string& p, std::vector<std::string>& o) override { NGB_LOCKED(v_.list_names(p, o)); }
    VfsError open_known(const std::string& p, bool w, bool c, bool t, const VfsStat& k, Fd& fd) override {
        NGB_LOCKED(v_.open_known(p, w, c, t, k, fd));
    }
    uint64_t free_bytes(const std::string& p) override { NGB_LOCKED(v_.free_bytes(p)); }
    uint64_t total_bytes(const std::string& p) override { NGB_LOCKED(v_.total_bytes(p)); }
#undef NGB_LOCKED

private:
    IVfs& v_;
    std::mutex mu_;
};

// CPU time of the calling thread (0 where the platform has no per-thread clock). Host stall numbers are wall time, and
// a loaded host stretches them; the guest thread's CPU time spent in reads is the load-independent counterpart.
int64_t thread_cpu_ns() {
#if defined(CLOCK_THREAD_CPUTIME_ID)
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
#endif
    return 0;
}

bool env_flag(const char* name, bool& out) {
    const char* v = std::getenv(name);
    if (!v || !*v) return false;
    out = !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
    return true;
}
bool env_u32(const char* name, uint32_t& out) {
    const char* v = std::getenv(name);
    if (!v || !*v) return false;
    out = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
    return true;
}
void env_str(const char* name, std::string& out) {
    const char* v = std::getenv(name);
    if (v) out = v;
}

// Which load-cache switches the environment set (the boot line names each one's source).
struct IoEnvSources {
    bool wr_cache = false, fast_list = false, hdr_keep = false, open_prefetch = false, open_hint = false;
};

// Host overrides for A/B runs on the harness (the console has no environment; the defaults apply there).
void apply_io_env(KernelConfig& c, IoEnvSources& src) {
    env_flag("NGB_IO_ASYNC", c.io_async);
    env_flag("NGB_IO_ZPACK", c.io_zpack);
    env_flag("NGB_IO_PREFETCH", c.io_prefetch);
    env_flag("NGB_IO_PREFETCH_LEARN", c.io_prefetch_learn);
    env_flag("NGB_IO_LEGACY", c.io_zpack_legacy);
    env_u32("NGB_IO_LATENCY_US", c.io_async_latency_us);
    env_flag("NGB_IO_NONBLOCK", c.io_nonblock);
    env_u32("NGB_IO_NONBLOCK_US", c.io_nonblock_slice_us);
    env_u32("NGB_IO_NONBLOCK_MAX_US", c.io_nonblock_max_us);
    env_u32("NGB_IO_SLOW_US", c.io_slow_us);
    env_u32("NGB_IO_SLOW_BLOCK_US", c.io_slow_block_us);
    env_u32("NGB_IO_SCENE", c.io_scene_window);
    env_u32("NGB_IO_SCENE_GAP_MS", c.io_scene_gap_ms);
    env_flag("NGB_IO_REQ", c.io_request_states);
    env_u32("NGB_IO_CACHE_MB", c.io_cache_mb);
    env_u32("NGB_IO_HOT_MB", c.io_hot_mb);
    src.wr_cache = env_flag("NGB_IO_WR_CACHE", c.io_wr_cache);
    src.fast_list = env_flag("NGB_IO_FAST_LIST", c.io_fast_list);
    src.open_hint = env_flag("NGB_IO_OPEN_HINT", c.io_open_hint);
    src.open_prefetch = env_flag("NGB_IO_OPEN_PREFETCH", c.io_open_prefetch);
    env_str("NGB_IO_OPEN_PREFETCH_LIST", c.io_open_prefetch_list);
    env_u32("NGB_IO_OPEN_PREFETCH_AHEAD", c.io_open_prefetch_ahead);
    src.hdr_keep = env_u32("NGB_IO_HDR_KEEP", c.io_hdr_keep);
    env_u32("NGB_IO_READAHEAD", c.io_readahead_blocks);
    env_str("NGB_IO_PREFETCH_LIST", c.io_prefetch_list);
    env_str("NGB_IO_TRACE", c.io_trace);
}

// A trace names game files: only an absolute path whose directories hold no git checkout (AGENTS.md).
bool trace_path_ok(const std::string& path, std::string& why) {
    if (path.empty() || path[0] != '/') {
        why = "the trace path must be absolute";
        return false;
    }
    std::string dir = path.substr(0, path.rfind('/'));
    while (!dir.empty()) {
        struct stat sb;
        if (::stat((dir + "/.git").c_str(), &sb) == 0) {
            why = "refusing a trace inside a git checkout (" + dir + ")";
            return false;
        }
        dir = dir.substr(0, dir.rfind('/'));
    }
    return true;
}

}  // namespace

void Kernel::IoStateDelete::operator()(IoState* p) const { delete p; }

namespace {
std::atomic<Kernel*> g_io_kernel{nullptr};  // the kernel io_finish() reports on (one boot per process on the harness)
}  // namespace

std::string io_live_summary() {
    Kernel* k = g_io_kernel.load();
    return k ? k->io_summary() : std::string();
}

uint64_t io_live_blocked_ns() {
    Kernel* k = g_io_kernel.load();
    return k ? k->io_stats().blocked_ns : 0;
}

std::string io_finish() {
    if (!g_io_kernel) return {};
    Kernel* k = g_io_kernel.exchange(nullptr);
    k->io_shutdown_trace();
    return k->io_summary();
}

IVfs& Kernel::io_setup(IVfs& host_backend, ISched& s) {
    io_.reset(new IoState);
    auto counter = std::make_unique<CountingBackend>(host_backend);
    io_->be = counter.get();
    io_backend_counter = std::move(counter);
    IVfs& backend = *io_backend_counter;
    IoEnvSources src;
    apply_io_env(cfg, src);
    io_->wr_cache = cfg.io_wr_cache;  // after the env: NGB_IO_WR_CACHE may set it
    {
        auto from = [](bool env) { return env ? "env" : "config"; };
        char b[256];
        std::snprintf(b, sizeof b, "IO_CACHES wr_cache=%d(%s) fast_list=%d(%s) hdr_keep=%u(%s) open_prefetch=%d(%s) open_hint=%d(%s)",
                      cfg.io_wr_cache ? 1 : 0, from(src.wr_cache), cfg.io_fast_list ? 1 : 0, from(src.fast_list),
                      cfg.io_zpack_legacy ? 0u : cfg.io_hdr_keep, from(src.hdr_keep), cfg.io_open_prefetch ? 1 : 0,
                      from(src.open_prefetch), cfg.io_open_hint ? 1 : 0, from(src.open_hint));
        diag.info(b);
    }
    io_worker = std::make_unique<IoWorker>();
    std::string root = cfg.roots.root;
    while (!root.empty() && root.back() == '/') root.pop_back();
    io_->root = root;
    IVfs* top = &backend;
#if defined(NGB_HAVE_ZSTD)
    if (cfg.io_zpack) {
        ZpackOptions o;
        const bool prefetch = cfg.io_prefetch && !cfg.io_zpack_legacy;
        if (cfg.io_zpack_legacy) {
            o.cache_bytes = 8u << 17;
            o.hot_bytes = 0;
            o.hot_file_max = 0;
        } else {
            o.cache_bytes = static_cast<size_t>(cfg.io_cache_mb) << 20;
            o.hot_bytes = static_cast<size_t>(cfg.io_hot_mb) << 20;
        }
        o.readahead_base = prefetch ? cfg.io_readahead_blocks : 0;
        o.readahead_max = o.readahead_base * 4;
        o.pattern_lookahead = prefetch ? o.pattern_lookahead : 0;
        o.scene_window = cfg.io_scene_window;
        o.scene_gap_ms = cfg.io_scene_gap_ms;
        o.request_states = cfg.io_request_states && prefetch;
        o.slow_block_us = cfg.io_slow_block_us;
        o.keep_headers = cfg.io_zpack_legacy ? 0 : cfg.io_hdr_keep;
        const std::string game = cfg.roots.game_dir.empty() ? root + "/game" : cfg.roots.game_dir;
        auto z = std::make_unique<ZpackVfs>(backend, std::vector<std::string>{game}, o, &diag);
        if (prefetch) {
            z->set_worker(io_worker.get());
            // The recorded list (local, game-derived): next to the game folder unless configured.
            const std::string list = cfg.io_prefetch_list.empty() ? root + "/ngb-io-prefetch.txt" : cfg.io_prefetch_list;
            IVfs::Fd fd = 0;
            if (backend.open(list, false, false, false, fd) == VfsError::Ok) {
                uint64_t n = 0;
                backend.size(fd, n);
                std::string text(static_cast<size_t>(std::min<uint64_t>(n, 64u << 20)), '\0');
                uint32_t got = 0;
                if (!text.empty()) backend.read(fd, 0, &text[0], static_cast<uint32_t>(text.size()), got);
                backend.close(fd);
                text.resize(got);
                io::PatternList pl;
                std::string err;
                const long items = pl.load(text, &err);
                if (items < 0) {
                    diag.error("io: prefetch list " + list + ": " + err + " (ignored)");
                } else {
                    diag.info("io: prefetch list " + list + ": " + std::to_string(items) + " blocks");
                    z->set_pattern(std::move(pl), game);
                }
            } else if (!cfg.io_prefetch_list.empty()) {
                diag.warn("io: prefetch list " + list + " not found");
            }
        }
        if (prefetch && cfg.io_prefetch_learn) {
            const std::string list = cfg.io_prefetch_list.empty() ? root + "/ngb-io-prefetch.txt" : cfg.io_prefetch_list;
            std::string why;
            if (trace_path_ok(list, why)) z->set_learn_path(list, game);
            else diag.warn("io: prefetch learner off: " + why);
        }
        io_->zpack = z.get();
        io_->st.zpack_enabled = true;
        io_->st.prefetch_enabled = prefetch;
        if (cfg.io_open_prefetch && prefetch) {
            const std::string list =
                cfg.io_open_prefetch_list.empty() ? root + "/ngb-open-prefetch.txt" : cfg.io_open_prefetch_list;
            IVfs::Fd fd = 0;
            std::string text;
            if (backend.open(list, false, false, false, fd) == VfsError::Ok) {
                uint64_t n = 0;
                backend.size(fd, n);
                text.assign(static_cast<size_t>(std::min<uint64_t>(n, 8u << 20)), '\0');
                uint32_t got = 0;
                if (!text.empty()) backend.read(fd, 0, &text[0], static_cast<uint32_t>(text.size()), got);
                backend.close(fd);
                text.resize(got);
            }
            auto op = std::make_unique<OpenPrefetch>("d:", std::min<uint32_t>(cfg.io_open_prefetch_ahead, OpenPrefetch::kMaxAhead));
            if (op->load_text(text)) {
                diag.info("io: open-sequence prefetch " + list + ": " + std::to_string(op->sequences()) + " sequences, " +
                          std::to_string(op->entries()) + " paths");
                io_->opf = std::move(op);
            } else {
                diag.warn("io: open-sequence prefetch: no usable list at " + list + " (off)");
            }
        } else if (cfg.io_open_prefetch) {
            diag.warn("io: open-sequence prefetch needs zpack read-ahead (off)");
        }
        io_vfs = std::move(z);
        top = io_vfs.get();
        io_->thread_safe = true;
    }
#endif
    if (!io_->thread_safe && cfg.io_async && s.supports_defer()) {
        io_vfs = std::make_unique<LockedVfs>(backend);
        top = io_vfs.get();
        io_->thread_safe = true;
    }
    io_->async = io_->st.async_enabled = cfg.io_async && s.supports_defer() && io_->thread_safe;
    io_->st.nonblock_enabled = io_->async && cfg.io_nonblock;
    if (io_->st.nonblock_enabled)
        diag.info("io: non-blocking completion on (slice " + std::to_string(cfg.io_nonblock_slice_us) + " us, max " +
                  std::to_string(cfg.io_nonblock_max_us) + " us)");
    if (cfg.io_slow_us) diag.warn("io: slow-storage injection " + std::to_string(cfg.io_slow_us) + " us per read (A/B)");
#if defined(NGB_HAVE_ZSTD)
    if (io_->zpack && io_->zpack->options().keep_headers)
        diag.info("io: zpack header keep on (" + std::to_string(io_->zpack->options().keep_headers) + " containers)");
#endif
    if (cfg.io_slow_block_us)
        diag.warn("io: slow-storage injection " + std::to_string(cfg.io_slow_block_us) + " us per zpack block read (A/B)");
    g_io_kernel = this;
    if (!cfg.io_trace.empty()) {
        std::string why;
        if (!trace_path_ok(cfg.io_trace, why)) {
            diag.error("io: " + why + "; no trace written");
        } else if (!(io_->trace = std::fopen(cfg.io_trace.c_str(), std::getenv("NGB_RELAUNCH") ? "a" : "w"))) {
            diag.error("io: cannot write the trace " + cfg.io_trace);
        } else {
            std::fprintf(io_->trace,
                         "# ngb io trace v1 (local only: names game files). F <id> <path below root>; "
                         "R <guest_ns> <id> <offset> <length> <got> <blocked_ns> <S|A> <cpu_ns>; "
                         "C <guest_ns> <id> <wait_ns> <worker_ns> <got> <cpu_ns> (overlapped completion)\n");
        }
    }
    return *top;
}

void Kernel::io_shutdown() {
    if (!io_) return;
    Kernel* self = this;
    g_io_kernel.compare_exchange_strong(self, nullptr);
    if (io_worker) io_worker->stop();  // the running task finishes; queued overlapped reads are marked cancelled
#if defined(NGB_HAVE_ZSTD)
    if (io_->zpack) io_->zpack->learn_tick(true);   // the learned prefetch list, once more at exit
#endif
    io_shutdown_trace();
}

void Kernel::io_shutdown_trace() {
#if defined(NGB_HAVE_ZSTD)
    if (io_->zpack) io_->zpack->learn_tick(true);
#endif
    if (io_->trace) {
        std::fprintf(io_->trace, "# summary %s\n", io_summary().c_str());
        std::fclose(io_->trace);
        io_->trace = nullptr;
    }
}

Kernel::IoStats Kernel::io_stats() const {
    std::lock_guard<std::mutex> g(io_->mu);
    IoStats s = io_->st;
    s.closes = io_->closes->n.load(std::memory_order_relaxed);
    s.close_ns = io_->closes->ns.load(std::memory_order_relaxed);
    s.max_close_ns = io_->closes->max_ns.load(std::memory_order_relaxed);
    if (const CountingBackend* be = io_->be) {
        s.be_stats = be->stats.load(std::memory_order_relaxed);
        s.be_opens = be->opens.load(std::memory_order_relaxed);
        s.be_reads = be->reads.load(std::memory_order_relaxed);
        s.be_writes = be->writes.load(std::memory_order_relaxed);
        s.be_lists = be->lists.load(std::memory_order_relaxed);
        s.be_list_entries = be->list_entries.load(std::memory_order_relaxed);
        s.be_other = be->other.load(std::memory_order_relaxed);
        s.be_name_lists = be->name_lists.load(std::memory_order_relaxed);
        s.be_hinted_opens = be->hinted_opens.load(std::memory_order_relaxed);
    }
    {
        std::lock_guard<std::mutex> d(io_->dir_mu);
        s.wr_cache_hits = io_->wr_hits;
        s.wr_cache_misses = io_->wr_misses;
        s.wr_dir_hits = io_->wr_dir_hits;
        s.wr_dir_misses = io_->wr_dir_misses;
        s.wr_stat_hits = io_->wr_stat_hits;
        s.wr_stat_misses = io_->wr_stat_misses;
    }
    return s;
}

std::string Kernel::io_summary() const {
    const IoStats s = io_stats();
    char b[2400];
    int n = std::snprintf(b, sizeof b,
                          "reads=%llu async=%llu async_stolen=%llu bytes=%llu blocked_ms=%.3f max_stall_ms=%.3f cpu_ms=%.3f "
                          "max_cpu_ms=%.3f worker_waits=%llu worker_wait_ms=%.3f async_mode=%d zpack=%d prefetch=%d "
                          "nonblock=%d nb_defers=%llu nb_fallbacks=%llu nb_paced=%llu nb_paced_ms=%.3f sync_blocked_ms=%.3f "
                          "stolen_blocked_ms=%.3f opens=%llu open_ms=%.3f max_open_ms=%.3f closes=%llu "
                          "close_ms=%.3f max_close_ms=%.3f",
                          (unsigned long long)s.reads, (unsigned long long)s.async_reads,
                          (unsigned long long)s.async_stolen, (unsigned long long)s.bytes, s.blocked_ns / 1e6,
                          s.max_blocked_ns / 1e6, s.cpu_ns / 1e6, s.max_cpu_ns / 1e6,
                          (unsigned long long)s.worker_waits, s.worker_wait_ns / 1e6, s.async_enabled,
                          s.zpack_enabled, s.prefetch_enabled, s.nonblock_enabled,
                          (unsigned long long)s.nonblock_defers, (unsigned long long)s.nonblock_fallbacks,
                          (unsigned long long)s.nonblock_paced, s.nonblock_paced_ns / 1e6, s.sync_blocked_ns / 1e6,
                          s.stolen_blocked_ns / 1e6, (unsigned long long)s.opens, s.open_ns / 1e6, s.max_open_ns / 1e6,
                          (unsigned long long)s.closes, s.close_ns / 1e6, s.max_close_ns / 1e6);
    if (n > 0 && n < static_cast<int>(sizeof b))  // RC13 open-cost split
        n += std::snprintf(b + n, sizeof b - static_cast<size_t>(n),
                           " open_resolve_ms=%.3f open_stat_ms=%.3f open_vfs_ms=%.3f open_lists=%llu open_list_ms=%.3f "
                           "open_fails=%llu open_fail_ms=%.3f open_wr=%llu open_wr_ms=%.3f query_dirs=%llu "
                           "query_dir_ms=%.3f query_infos=%llu query_info_ms=%.3f query_attrs=%llu query_attr_ms=%.3f "
                           "writes=%llu write_mb=%.1f write_ms=%.3f be_stats=%llu be_opens=%llu be_reads=%llu "
                           "be_writes=%llu be_lists=%llu be_list_entries=%llu be_other=%llu fast_list=%d be_name_lists=%llu open_hint=%d be_hinted_opens=%llu wr_cache=%d wr_hits=%llu wr_misses=%llu "
                           "wr_dir_hits=%llu wr_dir_misses=%llu wr_stat_hits=%llu wr_stat_misses=%llu",
                           s.open_resolve_ns / 1e6, s.open_stat_ns / 1e6, s.open_vfs_ns / 1e6,
                           (unsigned long long)s.open_lists, s.open_list_ns / 1e6, (unsigned long long)s.open_fails,
                           s.open_fail_ns / 1e6, (unsigned long long)s.open_writable, s.open_writable_ns / 1e6,
                           (unsigned long long)s.query_dirs, s.query_dir_ns / 1e6, (unsigned long long)s.query_infos,
                           s.query_info_ns / 1e6, (unsigned long long)s.query_attrs, s.query_attr_ns / 1e6,
                           (unsigned long long)s.writes, s.write_bytes / 1048576.0, s.write_ns / 1e6,
                           (unsigned long long)s.be_stats, (unsigned long long)s.be_opens, (unsigned long long)s.be_reads,
                           (unsigned long long)s.be_writes, (unsigned long long)s.be_lists,
                           (unsigned long long)s.be_list_entries, (unsigned long long)s.be_other, cfg.io_fast_list ? 1 : 0,
                           (unsigned long long)s.be_name_lists, cfg.io_open_hint ? 1 : 0,
                           (unsigned long long)s.be_hinted_opens, io_->wr_cache ? 1 : 0,
                           (unsigned long long)s.wr_cache_hits, (unsigned long long)s.wr_cache_misses,
                           (unsigned long long)s.wr_dir_hits, (unsigned long long)s.wr_dir_misses,
                           (unsigned long long)s.wr_stat_hits, (unsigned long long)s.wr_stat_misses);
#if defined(NGB_HAVE_ZSTD)
    if (io_->zpack && n > 0 && n < static_cast<int>(sizeof b)) {
        const ZpackStats z = io_->zpack->stats();
        const uint64_t look = z.cache_hits + z.cache_misses;
        std::snprintf(b + n, sizeof b - static_cast<size_t>(n),
                      " zpack_hits=%llu zpack_misses=%llu hit_rate=%.3f demand_decodes=%llu prefetch_decodes=%llu "
                      "prefetch_used=%llu prefetch_wasted=%llu inflight_waits=%llu inflight_wait_ms=%.3f "
                      "pattern_hits=%llu evictions=%llu errors=%llu scene_switches=%llu scene_queued=%llu "
                      "scene_cancelled=%llu zp_reads=%llu zp_req_mb=%.1f zp_phys_mb=%.1f zp_decoded_mb=%.1f "
                      "zp_decode_ms=%.1f zp_read_ms=%.1f zp_read_max_ms=%.2f zp_hdr_reads=%llu zp_hdr_ms=%.3f "
                      "zp_live_hits=%llu zp_kept=%llu hdr_keep=%llu zp_warms=%llu zp_keep_drops=%llu",
                      (unsigned long long)z.cache_hits, (unsigned long long)z.cache_misses,
                      look ? double(z.cache_hits) / double(look) : 0.0, (unsigned long long)z.demand_decodes,
                      (unsigned long long)z.prefetch_decodes, (unsigned long long)z.prefetch_used,
                      (unsigned long long)z.prefetch_wasted, (unsigned long long)z.inflight_waits,
                      z.inflight_wait_ns / 1e6, (unsigned long long)z.pattern_hits, (unsigned long long)z.evictions,
                      (unsigned long long)z.errors, (unsigned long long)z.scene_switches,
                      (unsigned long long)z.scene_queued, (unsigned long long)z.scene_cancelled,
                      (unsigned long long)z.reads, z.bytes_requested / 1048576.0, z.bytes_physical / 1048576.0,
                      z.bytes_decoded / 1048576.0, z.decode_ns / 1e6, z.read_ns / 1e6, z.max_read_ns / 1e6,
                      (unsigned long long)z.header_reads, z.header_ns / 1e6, (unsigned long long)z.live_hits,
                      (unsigned long long)z.kept, (unsigned long long)io_->zpack->options().keep_headers,
                      (unsigned long long)z.warm_requests, (unsigned long long)z.keep_drops);
        if (io_->opf) {
            const OpenPrefetch::Stats o = io_->opf->stats();
            const size_t m2 = std::strlen(b);
            if (m2 < sizeof b)
                std::snprintf(b + m2, sizeof b - m2, " opf=1 opf_opens=%llu opf_matched=%llu opf_suggested=%llu opf_contended=%llu opf_warms=%llu",
                              (unsigned long long)o.opens, (unsigned long long)o.matched, (unsigned long long)o.suggested,
                              (unsigned long long)o.contended, (unsigned long long)s.opf_warms);
        }
        const size_t m = std::strlen(b);
        if (z.req_on && m < sizeof b)
            std::snprintf(b + m, sizeof b - m,
                          " req_submitted=%llu req_coalesced=%llu req_upgraded=%llu req_refused=%llu req_displaced=%llu "
                          "req_scene_dropped=%llu req_failed=%llu req_max_queued=%llu",
                          (unsigned long long)z.req.submitted, (unsigned long long)z.req.coalesced,
                          (unsigned long long)z.req.upgraded, (unsigned long long)z.req.refused,
                          (unsigned long long)z.req.displaced, (unsigned long long)z.req.scene_dropped,
                          (unsigned long long)z.req.failed, (unsigned long long)z.req.max_queued_seen);
    }
#else
    (void)n;
#endif
    return b;
}

bool Kernel::io_set_cache_mb(uint32_t general_mb, uint32_t hot_mb) {
#if defined(NGB_HAVE_ZSTD)
    if (!io_->zpack || cfg.io_zpack_legacy) return false;
    io_->zpack->set_cache_budget(static_cast<size_t>(general_mb) << 20, static_cast<size_t>(hot_mb) << 20);
    cfg.io_cache_mb = general_mb;
    cfg.io_hot_mb = hot_mb;
    return true;
#else
    (void)general_mb, (void)hot_mb;
    return false;
#endif
}

int64_t Kernel::io_cpu_now() { return thread_cpu_ns(); }

void Kernel::io_record(FileState& f, uint64_t off, uint32_t len, uint32_t got, int64_t blocked_ns, int64_t cpu_ns,
                       char kind) {
    {
        std::lock_guard<std::mutex> g(io_->mu);
        ++io_->st.reads;
        if (kind == 'A') ++io_->st.async_reads;
        io_->st.bytes += got;
        const uint64_t ns = blocked_ns > 0 ? static_cast<uint64_t>(blocked_ns) : 0;
        if (kind != 'A') io_->st.sync_blocked_ns += ns;   // a synchronous read: the whole guest waited for it
        io_->st.blocked_ns += ns;
        if (ns > io_->st.max_blocked_ns) io_->st.max_blocked_ns = ns;
        const uint64_t c = cpu_ns > 0 ? static_cast<uint64_t>(cpu_ns) : 0;
        io_->st.cpu_ns += c;
        if (c > io_->st.max_cpu_ns) io_->st.max_cpu_ns = c;
    }
#if defined(NGB_HAVE_ZSTD)
    if (io_->zpack) io_->zpack->learn_tick(false);
#endif
    if (!io_->trace) return;
    if (!f.trace_id) {
        f.trace_id = ++io_->next_trace_id;
        const std::string& p = f.host_path;
        const std::string rel = p.compare(0, io_->root.size() + 1, io_->root + "/") == 0 ? p.substr(io_->root.size() + 1) : p;
        std::fprintf(io_->trace, "F %u %s\n", f.trace_id, rel.c_str());
    }
    std::fprintf(io_->trace, "R %llu %u %llu %u %u %lld %c %lld\n", (unsigned long long)(sched.interrupt_time() * 100),
                 f.trace_id, (unsigned long long)off, len, got, (long long)blocked_ns, kind, (long long)cpu_ns);
}

NTSTATUS Kernel::read_async(uint32_t h, FileState* f, uint32_t event, uint32_t apc, uint32_t apc_ctx, uint32_t iosb_va,
                            uint32_t buf, uint32_t len, uint64_t off, uint64_t size) {
    const auto t0 = std::chrono::steady_clock::now();
    const int64_t c0 = io_cpu_now();
    Object* fo = ob.from_handle(h);
    if (!fo) return st::INVALID_HANDLE;
    uint32_t ev = 0;
    if (event) {
        Object* eo = ob.from_handle(event);
        if (!eo) return st::INVALID_HANDLE;
        if (eo->type != ObType::Event) return st::OBJECT_TYPE_MISMATCH;
        ev = eo->body;
    }
    if (iosb_va && !mem.valid(iosb_va, 8)) return st::ACCESS_VIOLATION;
    auto r = std::make_shared<IoState::Req>();
    r->file_body = fo->body;
    r->event_body = ev;
    r->apc = apc;
    r->apc_ctx = apc_ctx;
    r->iosb = iosb_va;
    r->buf = buf;
    r->tid = sched.current_thread();
    r->off = off;
    r->fd = f->fd;
    r->want = static_cast<uint32_t>(std::min<uint64_t>(len, size - off));
    r->data.resize(r->want);
    ob.reference(r->file_body);  // the handle may close before completion: keep the file (and its fd) alive
    if (ev) {
        ob.reference(ev);
        KeResetEvent(ev);  // NT resets the event when the request is queued
    }
    if (iosb_va) {
        mem.wr32(iosb_va, st::PENDING);
        mem.wr32(iosb_va + 4, 0);
    }
    f->pos = off + r->want;
    {
        std::lock_guard<std::mutex> g(io_->mu);
        r->id = ++io_->next_id;
        io_->queue.push_back(r);
    }
    IVfs* v = &vfs;
    const IVfs::Fd fd = f->fd;
    IoState* io = io_.get();
    const uint32_t slow_us = cfg.io_slow_us;
    const bool posted = io_worker->post(
        [r, v, fd, io, slow_us](bool cancelled) {
            {
                std::lock_guard<std::mutex> g(io->mu);
                if (r->started) return;  // the completion point already took it over
                r->started = true;
                if (cancelled) {
                    r->cancelled = r->done = true;
                    io->cv.notify_all();
                    return;
                }
            }
            uint32_t got = 0;
            const auto w0 = std::chrono::steady_clock::now();
            io_slow(slow_us);
            const VfsError e = v->read(fd, r->off, r->data.data(), r->want, got);
            const int64_t wns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
            std::lock_guard<std::mutex> g(io->mu);
            r->work_ns = wns;
            r->got = got;
            r->err = e;
            r->done = true;
            io->cv.notify_all();
        },
        true);
    if (!posted) {
        std::lock_guard<std::mutex> g(io_->mu);
        r->started = r->cancelled = r->done = true;
    }
    // At least one clock unit: a zero delay would be a DPC, which can run inside this call (no overlap at all).
    const int64_t delay = std::max<int64_t>(1, static_cast<int64_t>(cfg.io_async_latency_us) * 10);
    if (!sched.defer(delay, &Kernel::async_done_cb, this))
        complete_async_one();  // cannot happen while io_->async holds; complete now rather than never
    io_record(*f, off, len, r->want,
              std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(),
              io_cpu_now() - c0, 'A');
    r->trace_id = f->trace_id;
    return st::PENDING;
}

void Kernel::async_done_cb(void* kernel) { static_cast<Kernel*>(kernel)->complete_async_one(); }

// io_nonblock (called with io_->mu held through `g`): the oldest overlapped read is not finished at this completion
// point. Every outstanding read owns exactly one pending completion callback and each callback completes the oldest
// read, so moving this callback on by a slice keeps the count and the issue order: whichever callback first finds the
// oldest read done completes it. True when the point was moved on; false (the read finished meanwhile, the bound
// io_nonblock_max_us of guest time is reached, or no defer is available) to complete it here as before.
//
// Pacing: a slice is meant to let other guest threads run. When none is runnable the simulated clock jumps straight to
// the next point, so the previous point was (almost) no host time ago: the points would then run through the whole
// bound in guest time while the worker has had no host time to read. In that case this point first waits for the
// worker for up to the rest of one slice of host time (nothing else wanted the guest CPU), so guest time moves on no
// faster than the host's while a read is outstanding. With a host-clock scheduler the slice already took its time and
// nothing is added.
void Kernel::complete_async_one() {
    auto nonblock_redefer = [this](IoState::Req& r, std::unique_lock<std::mutex>& g) -> bool {
        const uint64_t now = sched.interrupt_time();
        const int64_t slice = std::max<int64_t>(1, static_cast<int64_t>(cfg.io_nonblock_slice_us) * 10);
        auto host_ns = [] {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        };
        if (!r.deferred_once) {
            r.deferred_once = true;
            r.first_point = now;
        } else {
            const int64_t slice_ns = slice * 100, since = host_ns() - r.last_point_host_ns;
            if (since < slice_ns / 2) {
                ++io_->st.nonblock_paced;
                const auto w0 = std::chrono::steady_clock::now();
                io_->cv.wait_for(g, std::chrono::nanoseconds(slice_ns - since), [&] { return r.done; });
                const uint64_t w = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count());
                io_->st.nonblock_paced_ns += w;
                if (r.done) return false;
            }
        }
        r.last_point_host_ns = host_ns();
        const uint64_t max_100ns = static_cast<uint64_t>(cfg.io_nonblock_max_us) * 10;
        if (now - r.first_point >= max_100ns) {
            ++io_->st.nonblock_fallbacks;
            return false;
        }
        if (!sched.defer(slice, &Kernel::async_done_cb, this)) return false;
        ++io_->st.nonblock_defers;
        return true;
    };
    std::shared_ptr<IoState::Req> r;
    int64_t waited = 0;
    const int64_t c0 = io_cpu_now();
    {
        std::unique_lock<std::mutex> g(io_->mu);
        if (io_->queue.empty()) return;
        r = io_->queue.front();
        if (io_->st.nonblock_enabled && !r->done && nonblock_redefer(*r, g)) return;
        io_->queue.pop_front();
        const auto t0 = std::chrono::steady_clock::now();
        ngb::prof::GuestScope zone(ngb::prof::kIo);
        if (!r->started) {
            // The worker has not reached it (busy, or not scheduled yet by the host OS): read it here rather than
            // wait for a thread wake-up. The bytes are the same either way.
            r->started = true;
            ++io_->st.async_stolen;
            g.unlock();
            uint32_t got = 0;
            io_slow(cfg.io_slow_us);
            const VfsError e = vfs.read(r->fd, r->off, r->data.data(), r->want, got);
            g.lock();
            r->got = got;
            r->err = e;
            r->done = true;
            io_->st.stolen_blocked_ns += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        } else if (!r->done) {
            // The worker is reading it: the guest-time completion point waits for it (host time only).
            ++io_->st.worker_waits;
            const auto w0 = std::chrono::steady_clock::now();
            char what[64];
            std::snprintf(what, sizeof what, "read %u bytes", static_cast<unsigned>(r->want));
            ngb::kshim::waitwatch::Scope watch("io-completion", "the I/O worker thread finishing the read (SD card)", what);
            io_->cv.wait(g, [&] { return r->done; });
            io_->st.worker_wait_ns += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count());
        }
        waited = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        io_->st.blocked_ns += static_cast<uint64_t>(waited);
        if (static_cast<uint64_t>(waited) > io_->st.max_blocked_ns) io_->st.max_blocked_ns = static_cast<uint64_t>(waited);
        ++(r->cancelled ? io_->st.async_cancelled : io_->st.async_completed);
    }
    const int64_t cpu = io_cpu_now() - c0;
    {
        std::lock_guard<std::mutex> g(io_->mu);
        io_->st.cpu_ns += static_cast<uint64_t>(cpu > 0 ? cpu : 0);
        if (cpu > 0 && static_cast<uint64_t>(cpu) > io_->st.max_cpu_ns) io_->st.max_cpu_ns = static_cast<uint64_t>(cpu);
    }
    if (io_->trace)
        std::fprintf(io_->trace, "C %llu %u %lld %lld %u %lld\n", (unsigned long long)(sched.interrupt_time() * 100),
                     r->trace_id, (long long)waited, (long long)r->work_ns, r->got, (long long)cpu);
    NTSTATUS status = st::SUCCESS;
    uint32_t got = 0;
    if (r->cancelled) {
        status = st::CANCELLED;
    } else if (r->err != VfsError::Ok) {
        status = from_vfs(r->err);
    } else {
        got = r->got;
        uint8_t* dst = got ? mem.ptr(r->buf, got) : nullptr;
        if (got && !dst) status = st::ACCESS_VIOLATION, got = 0;
        else if (got) std::memcpy(dst, r->data.data(), got);
    }
    if (r->iosb && mem.valid(r->iosb, 8)) {
        mem.wr32(r->iosb, status);
        mem.wr32(r->iosb + 4, got);
    }
    if (r->event_body) {
        KeSetEvent(r->event_body, 0, 0);
        ob.dereference(r->event_body);
    }
    if (r->apc) {
        struct ApcCall {
            Kernel* k;
            uint32_t routine, ctx, iosb;
        };
        ApcCall* a = new ApcCall{this, r->apc, r->apc_ctx, r->iosb};
        const bool queued = sched.queue_user_apc(
            r->tid,
            [](void* p) {
                ApcCall* c = static_cast<ApcCall*>(p);
                const uint32_t args[3] = {c->ctx, c->iosb, 0};  // PIO_APC_ROUTINE(ApcContext, IoStatusBlock, Reserved)
                Kernel* k = c->k;
                const uint32_t routine = c->routine;
                delete c;
                k->call_guest(routine, args, 3, "NtReadFile APC");
            },
            a);
        if (!queued) {
            delete a;
            if (!io_->apc_warned) {
                io_->apc_warned = true;
                diag.error("NtReadFile: APC completion routine " + hex32(r->apc) +
                           " could not be queued (the scheduler has no user APCs); the read completed without it");
            }
        }
    }
    ob.dereference(r->file_body);
#if defined(NGB_HAVE_ZSTD)
    if (io_->zpack) io_->zpack->flush_diag();
#endif
}

}  // namespace ngb::kshim
