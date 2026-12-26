// SPDX-License-Identifier: GPL-3.0-or-later
// ZpackVfs: see zpack_vfs.hpp and docs/adr/0020-install-size.md ("Container format (version 1)").
#include "../platform/prof_hooks.hpp"
#include "zpack_vfs.hpp"

#include <zstd.h>

#include "io_worker.hpp"
#include "wait_watch.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

namespace ngb::kshim {

namespace {
// ZpackOptions::slow_block_us (harness A/B only): a slow card that serves one block read at a time (slept with the
// backend lock held, so a demand read waits behind a read-ahead read, as on a real card).
void slow_block(uint32_t us) {
    if (us) std::this_thread::sleep_for(std::chrono::microseconds(us));
}
}  // namespace

namespace zpack {

namespace {
uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }
uint64_t le64(const uint8_t* p) { return le32(p) | static_cast<uint64_t>(le32(p + 4)) << 32; }

#if !defined(__ARM_FEATURE_CRC32)
struct CrcTable {
    uint32_t t[256];
    CrcTable() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
    }
};
#endif
}  // namespace

uint32_t crc32(const void* data, size_t len, uint32_t crc) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    crc = ~crc;
#if defined(__ARM_FEATURE_CRC32)
    // The A64 CRC32X/CRC32B instructions use the same polynomial as zlib (not CRC32C), without the inversions.
    while (len && (reinterpret_cast<uintptr_t>(p) & 7)) { crc = __crc32b(crc, *p++); --len; }
    for (; len >= 8; len -= 8, p += 8) {
        uint64_t v;
        std::memcpy(&v, p, 8);
        crc = __crc32d(crc, v);
    }
    while (len--) crc = __crc32b(crc, *p++);
#else
    static const CrcTable tab;
    while (len--) crc = tab.t[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
#endif
    return ~crc;
}

uint32_t Header::block_len(size_t i) const {
    const uint64_t start = static_cast<uint64_t>(i) << shift;
    return static_cast<uint32_t>(std::min<uint64_t>(block_size(), size - start));
}

uint32_t block_count(const uint8_t* head, size_t head_len) { return head_len >= 16 ? le32(head + 12) : 0; }

uint64_t table_extent(const uint8_t* head, size_t head_len) {
    if (head_len < kHeaderSize) return 0;
    const uint64_t n = le32(head + 12);
    return le16(head + 4) == kVersion2 ? n * kEntrySize2 + le32(head + 68) : n * kEntrySize;
}

namespace {
bool utf8_ok(const uint8_t* p, size_t n) {  // structural check (lead byte and continuation bytes)
    for (size_t i = 0; i < n;) {
        const uint8_t c = p[i];
        const size_t k = c < 0x80 ? 0 : (c >= 0xC2 && c <= 0xDF) ? 1 : (c >> 4) == 14 ? 2 : (c >= 0xF0 && c <= 0xF4) ? 3 : 99;
        if (k == 99 || i + k >= n) return false;
        for (size_t j = 1; j <= k; ++j)
            if ((p[i + j] & 0xC0) != 0x80) return false;
        i += k + 1;
    }
    return true;
}

// ADR 0034 2.3: relative, '/'-separated, 1..1024 bytes, no empty, "." or ".." component, no backslash.
std::string base_path_problem(const std::string& p) {
    if (p.empty() || p.size() > 1024) return "length outside 1..1024";
    if (p[0] == '/' || p.find('\\') != std::string::npos) return "not a relative '/'-separated path";
    size_t a = 0;
    for (;;) {
        const size_t b = p.find('/', a);
        const std::string c = p.substr(a, b == std::string::npos ? std::string::npos : b - a);
        if (c.empty() || c == "." || c == "..") return "empty, '.' or '..' component";
        if (b == std::string::npos) break;
        a = b + 1;
    }
    return {};
}
}  // namespace

std::string parse(const uint8_t* head, const uint8_t* table, size_t table_len, uint64_t container_size, Header& out) {
    if (container_size < kHeaderSize) return "truncated header";
    if (std::memcmp(head, "NGBZ", 4) != 0) return "bad magic";
    if (crc32(head, 92) != le32(head + 92)) return "header checksum mismatch";
    const uint16_t ver = le16(head + 4);
    if ((ver != kVersion && ver != kVersion2) || le16(head + 6) != kHeaderSize) return "unsupported version or header size";
    const uint16_t flags = le16(head + 10);
    uint32_t bt_len = 0, bt_crc = 0, esize = kEntrySize;
    uint16_t bt_count = 0;
    if (ver == kVersion) {
        if (head[8] != kCodecZstd || flags != 0) return "unsupported codec or flags";
        for (int i = 68; i < 92; ++i)
            if (head[i]) return "reserved header bytes are not zero";
    } else {
        if (head[8] != kCodecZstd || (flags & ~1u)) return "unsupported codec or flags";
        bt_len = le32(head + 68), bt_crc = le32(head + 72), bt_count = le16(head + 76);
        if (le16(head + 78) != kEntrySize2) return "unsupported block entry size";
        esize = kEntrySize2;
        for (int i = 80; i < 92; ++i)
            if (head[i]) return "reserved header bytes are not zero";
    }
    const uint8_t shift = head[9];
    if (shift < kMinShift || shift > kMaxShift) return "bad block shift";
    const uint32_t count = le32(head + 12);
    const uint64_t size = le64(head + 16), data_off = le64(head + 24);
    const uint64_t bs = 1ull << shift;
    if (size > (1ull << 48) || count != (size + bs - 1) / bs) return "block count does not match the size";
    const uint64_t table_bytes = static_cast<uint64_t>(count) * esize;
    if (data_off < kHeaderSize + table_bytes + bt_len || data_off > container_size) return "bad data offset";
    if (table_len < table_bytes + bt_len) return "truncated block table";
    if (crc32(table, static_cast<size_t>(table_bytes)) != le32(head + 64)) return "block table checksum mismatch";
    out.version = ver;
    out.shift = shift;
    out.size = size;
    out.data_off = data_off;
    std::memcpy(out.sha256, head + 32, 32);
    out.bases.clear();
    if (ver == kVersion2) {
        if ((bt_len == 0) != (bt_count == 0) || bt_len % 8 || (bt_len == 0 && bt_crc != 0)) return "bad base table length or count";
        if (bt_len) {
            const uint8_t* bt = table + table_bytes;
            if (crc32(bt, bt_len) != bt_crc) return "base table checksum mismatch";
            size_t pos = 0;
            std::string last;
            for (uint16_t i = 0; i < bt_count; ++i) {
                const std::string row = "base table row " + std::to_string(i);
                if (pos + 44 > bt_len) return row + " is truncated";
                BaseRef r;
                r.size = le64(bt + pos);
                std::memcpy(r.sha256, bt + pos + 8, 32);
                r.shift = bt[pos + 40];
                const size_t n = le16(bt + pos + 42);
                const size_t end = pos + 44 + n, padded = (end + 7) & ~size_t(7);
                if (bt[pos + 41] || n < 1 || n > 1024 || padded > bt_len) return row + " is malformed";
                for (size_t k = end; k < padded; ++k)
                    if (bt[k]) return row + " is malformed";
                if (!utf8_ok(bt + pos + 44, n)) return row + ": path is not UTF-8";
                r.path.assign(reinterpret_cast<const char*>(bt + pos + 44), n);
                const std::string why = base_path_problem(r.path);
                if (!why.empty()) return row + ": bad path (" + why + ")";
                if (i && r.path <= last) return "base table rows are not sorted by path";
                if (r.shift != shift) return "base " + r.path + " has a different block shift";
                last = r.path;
                out.bases.push_back(std::move(r));
                pos = padded;
            }
            if (pos != bt_len) return "base table has stray bytes";
        }
    }
    out.table.assign(count, Entry{});
    bool has_ref = false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* e = table + static_cast<size_t>(i) * esize;
        Entry& x = out.table[i];
        x.offset = le64(e);
        const uint32_t want = out.block_len(i);
        const std::string at = "block " + std::to_string(i);
        if (ver == kVersion) {
            const uint32_t word = le32(e + 8);
            x.raw = (word & kRawFlag) != 0;
            x.stored = word & ~kRawFlag;
            x.crc = le32(e + 12);
            x.kind = x.raw ? kKindRaw : kKindZstd;
        } else {
            x.stored = le32(e + 8);
            x.crc = le32(e + 12);
            x.kind = e[16];
            const uint8_t span = e[17];
            x.slot = le16(e + 18);
            x.base_block = le32(e + 20);
            x.raw = x.kind == kKindRaw;
            if (x.kind > kKindDup) return at + " has an unknown kind";
            if (x.kind <= kKindZstd) {
                if (span || x.slot || x.base_block) return at + ": reference fields set on a plain block";
            } else {
                has_ref = true;
                if (span != (x.kind == kKindRef ? 1 : 0)) return at + " has a bad span";
                if (x.slot != kSelfSlot && x.slot >= out.bases.size()) return at + " names a base slot past the base table";
                if (x.slot == kSelfSlot && x.base_block >= count) return at + ": self reference past the block count";
            }
            if (x.kind == kKindDup) {
                if (x.offset || x.stored) return at + " is a duplicate but has stored bytes";
                continue;
            }
        }
        if (x.offset < data_off || x.offset > container_size || x.stored > container_size - x.offset)
            return at + " lies outside the container";
        if (x.raw ? x.stored != want : (x.stored == 0 || x.stored >= want)) return at + " has a bad stored length";
    }
    if (ver == kVersion2) {
        if (((flags & 1) != 0) != has_ref) return "flags do not match the reference blocks";
        for (uint32_t i = 0; i < count; ++i) {
            const Entry& x = out.table[i];
            if (x.kind < kKindRef || x.slot != kSelfSlot) continue;
            const Entry& t = out.table[x.base_block];
            if (t.kind >= kKindRef) return "block " + std::to_string(i) + ": reference to a reference";
            if (x.kind == kKindDup && (out.block_len(x.base_block) != out.block_len(i) || t.crc != x.crc))
                return "block " + std::to_string(i) + ": duplicate differs from its target in length or CRC-32";
        }
    }
    return {};
}

}  // namespace zpack

namespace {
ZpackOptions legacy_options(size_t cache_blocks) {
    ZpackOptions o;
    o.cache_bytes = cache_blocks << 17;
    o.hot_bytes = 0;
    o.hot_file_max = 0;
    o.readahead_base = o.readahead_max = 0;
    o.pattern_lookahead = 0;
    return o;
}
int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
}  // namespace

ZpackVfs::ZpackVfs(IVfs& inner, std::vector<std::string> prefixes, size_t cache_blocks, Diag* diag)
    : ZpackVfs(inner, std::move(prefixes), legacy_options(cache_blocks), diag) {}

ZpackVfs::ZpackVfs(IVfs& inner, std::vector<std::string> prefixes, const ZpackOptions& opt, Diag* diag)
    : inner_(inner), prefixes_(std::move(prefixes)), opt_(opt), diag_(diag), cache_(opt.cache_bytes, opt.hot_bytes) {
    if (opt_.request_states) req_ = std::make_unique<io::RequestTable>(opt_.req_cfg);
}

ZpackVfs::~ZpackVfs() {
    {
        std::unique_lock<std::mutex> g(mu_);
        closing_ = true;  // queued read-ahead becomes a no-op; wait for the tasks already handed to the worker
        cv_.wait(g, [this] { return outstanding_ == 0; });
        pinned_.clear();
        kept_.clear();
        for (auto& f : fds_) f.second.c.reset();
    }
    for (auto& f : fds_) close_inner(f.first);
    for (DecodeCtx* d : ctx_pool_) {
        ZSTD_freeDCtx(static_cast<ZSTD_DCtx*>(d->dctx));
        delete d;
    }
}

ZpackVfs::Container::~Container() {
    if (fd && owner) owner->close_inner(fd);
}

void ZpackVfs::close_inner(Fd fd) {
    std::lock_guard<std::mutex> g(inner_mu_);
    inner_.close(fd);
}

ZpackStats ZpackVfs::stats() const {
    std::lock_guard<std::mutex> g(mu_);
    ZpackStats s = st_;
    s.bytes_physical = phys_bytes_.load(std::memory_order_relaxed);
    s.bytes_decoded = decoded_bytes_.load(std::memory_order_relaxed);
    s.decode_ns = decode_ns_.load(std::memory_order_relaxed);
    s.header_reads = header_reads_.load(std::memory_order_relaxed);
    s.header_ns = header_ns_.load(std::memory_order_relaxed);
    s.kept = kept_.size();
    if (req_) {
        s.req_on = true;
        s.req = req_->stats();
    }
    const io::CacheStats& c = cache_.stats();
    s.prefetch_used = c.prefetch_used;
    s.prefetch_wasted = c.prefetch_wasted;
    s.evictions = c.evictions;
    return s;
}

void ZpackVfs::set_cache_budget(size_t general_bytes, size_t hot_bytes) {
    std::lock_guard<std::mutex> g(mu_);
    cache_.set_budget(general_bytes, hot_bytes);
}

size_t ZpackVfs::cache_budget(int tier) const {
    std::lock_guard<std::mutex> g(mu_);
    return cache_.budget(tier);
}

bool ZpackVfs::is_container_fd(Fd fd) const {
    std::lock_guard<std::mutex> g(mu_);
    auto it = fds_.find(fd);
    return it != fds_.end() && it->second.c;
}

void ZpackVfs::set_pattern(io::PatternList list, const std::string& base) {
    std::lock_guard<std::mutex> g(mu_);
    pattern_ = std::move(list);
    pattern_base_ = base;
    while (!pattern_base_.empty() && pattern_base_.back() == '/') pattern_base_.pop_back();
    have_pattern_ = pattern_.size() != 0;
    scene_mode_ = have_pattern_ && pattern_.scenes() != 0 && opt_.scene_window != 0;
}

void ZpackVfs::set_learn_path(const std::string& path, const std::string& base) {
    std::lock_guard<std::mutex> g(mu_);
    learn_path_ = path;
    if (pattern_base_.empty()) {
        pattern_base_ = base;
        while (!pattern_base_.empty() && pattern_base_.back() == '/') pattern_base_.pop_back();
    }
    saved_pairs_ = pattern_.size();   // never replace the loaded list with a shorter run
    learn_last_ = std::chrono::steady_clock::now();
}

size_t ZpackVfs::recorded_pairs() const {
    std::lock_guard<std::mutex> g(mu_);
    return recorded_.size();
}

void ZpackVfs::learn_tick(bool final) {
    if (final) {
        write_learned(false);
        return;
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        if (learn_path_.empty() || learn_busy_ || closing_ || !worker_ || recorded_.size() < saved_pairs_ + 64 ||
            std::chrono::steady_clock::now() - learn_last_ < std::chrono::seconds(20))
            return;
        learn_busy_ = true;
        ++outstanding_;
    }
    if (!worker_->post([this](bool cancelled) { write_learned(cancelled); std::lock_guard<std::mutex> g(mu_); --outstanding_; cv_.notify_all(); }, false)) {
        std::lock_guard<std::mutex> g(mu_);
        learn_busy_ = false;
        --outstanding_;
        cv_.notify_all();
    }
}

void ZpackVfs::write_learned(bool cancelled) {
    std::string text, path;
    size_t n = 0;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (cancelled || learn_path_.empty() || recorded_.size() <= saved_pairs_) {
            learn_busy_ = false;
            return;
        }
        path = learn_path_;
        n = recorded_.size();
        text = "# ngb io prefetch list v1: game-derived, local only (never commit or share). <path>\t<block>\n";
        text.reserve(n * 48 + rec_scenes_.size() * 8);
        size_t k = 0, si = 0;
        for (const auto& p : recorded_) {
            if (si < rec_scenes_.size() && rec_scenes_[si] == k) {
                text += io::PatternList::kSceneMark;
                text += '\n';
                ++si;
            }
            ++k;
            text += p.first;
            text += '\t';
            text += std::to_string(p.second);
            text += '\n';
        }
    }
    const std::string tmp = path + ".tmp";
    bool ok = false;
    if (std::FILE* f = std::fopen(tmp.c_str(), "wb")) {
        ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
        ok = std::fclose(f) == 0 && ok;
        if (ok) ok = std::rename(tmp.c_str(), path.c_str()) == 0;
        if (!ok) std::remove(tmp.c_str());
    }
    std::lock_guard<std::mutex> g(mu_);
    if (ok) saved_pairs_ = n;
    learn_last_ = std::chrono::steady_clock::now();
    learn_busy_ = false;
}

void ZpackVfs::flush_diag() {
    std::vector<std::string> m;
    {
        std::lock_guard<std::mutex> g(mu_);
        m.swap(deferred_errors_);
    }
    if (diag_)
        for (auto& x : m) diag_->error(x);
}

bool ZpackVfs::sniffed(const std::string& path) const {
    for (const auto& p : prefixes_)
        if (path.size() >= p.size() && path.compare(0, p.size(), p) == 0 &&
            (path.size() == p.size() || path[p.size()] == '/' || p.empty() || p.back() == '/'))
            return true;
    return false;
}

VfsError ZpackVfs::fail(const std::string& path, const std::string& why) {
    ++st_.errors;
    const std::string m = "zpack: " + path + ": " + why;
    if (worker_ && worker_->on_worker_thread()) deferred_errors_.push_back(m);  // the Diag belongs to the guest side
    else if (diag_) diag_->error(m);
    return VfsError::Io;
}

// The I/O half of opening a container: header and table of the open inner fd `ifd`, parsed. No ZpackVfs state is
// touched, so it needs only inner_mu_ (taken here). `is_c` false: a plain file. Returns "" or the reason.
std::string ZpackVfs::read_header(Fd ifd, bool& is_c, zpack::Header& h) {
    const int64_t t0 = now_ns();
    struct Count {  // every return counts (diagnostic: the open-cost split)
        ZpackVfs& z;
        int64_t t0;
        ~Count() {
            z.header_reads_.fetch_add(1, std::memory_order_relaxed);
            z.header_ns_.fetch_add(static_cast<uint64_t>(now_ns() - t0), std::memory_order_relaxed);
        }
    } count{*this, t0};
    is_c = false;
    std::lock_guard<std::mutex> ig(inner_mu_);
    uint64_t csize = 0;
    if (inner_.size(ifd, csize) != VfsError::Ok) return "cannot read the size";
    uint8_t head[zpack::kHeaderSize];
    uint32_t got = 0;
    const uint32_t want_head = static_cast<uint32_t>(std::min<uint64_t>(csize, zpack::kHeaderSize));
    VfsError e = inner_.read(ifd, 0, head, want_head, got);
    if (e != VfsError::Ok || got != want_head) return "cannot read the header";
    if (got < 4 || std::memcmp(head, "NGBZ", 4) != 0) return {};  // a plain file
    is_c = true;
    if (got < zpack::kHeaderSize) return "truncated header";
    const uint64_t table_bytes = zpack::table_extent(head, got);
    if (table_bytes > csize - zpack::kHeaderSize) return "truncated block table";
    std::vector<uint8_t> table(static_cast<size_t>(table_bytes));
    size_t done = 0;
    while (done < table.size()) {  // the table can exceed one read's 32-bit length only in theory; loop anyway
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(table.size() - done, 1u << 30));
        e = inner_.read(ifd, zpack::kHeaderSize + done, table.data() + done, n, got);
        if (e != VfsError::Ok || got != n) return "cannot read the block table";
        done += n;
    }
    return zpack::parse(head, table.data(), table.size(), csize, h);
}

// The state half (mu_ held): a container object for a parsed header, with its own inner fd, registered by path.
VfsError ZpackVfs::adopt(const std::string& path, zpack::Header&& h, std::shared_ptr<Container>& c) {
    auto ct = std::make_shared<Container>();
    if (inner_open(path, false, false, false, ct->fd) != VfsError::Ok) return fail(path, "cannot open for decoding");
    ct->owner = this;
    ct->path = path;
    ct->h = std::move(h);
    ct->hot = ct->h.size <= opt_.hot_file_max;
    ct->base_slots.resize(ct->h.bases.size());
    for (const auto& p : prefixes_)
        if (path.size() >= p.size() && path.compare(0, p.size(), p) == 0 &&
            (path.size() == p.size() || path[p.size()] == '/' || p.empty() || p.back() == '/')) {
            ct->game_root = p;
            while (!ct->game_root.empty() && ct->game_root.back() == '/') ct->game_root.pop_back();
            break;
        }
    auto id = path_ids_.find(path);
    if (id == path_ids_.end()) id = path_ids_.emplace(path, next_id_++).first;
    ct->id = id->second;
    sizes_[path] = ct->h.size;
    live_[path] = ct;
    keep(ct);
    c = std::move(ct);
    ++st_.opens;
    return VfsError::Ok;
}

VfsError ZpackVfs::inner_open(const std::string& path, bool write, bool create, bool truncate, Fd& fd) {
    VfsError e;
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        e = inner_.open(path, write, create, truncate, fd);
    }
    if (e != VfsError::Io || kept_.empty()) return e;
    // Out of backend handles (EMFILE and the like map to Io): the keep cache holds one fd per container, so give those
    // back and try once more. Containers a handle still uses stay open.
    const size_t n = kept_.size();
    kept_.clear();  // inner_mu_ after mu_, as everywhere
    ++st_.keep_drops;
    const std::string m = "zpack: opening " + path + " failed (out of file handles?); dropped " + std::to_string(n) +
                          " kept containers and retried";
    if (worker_ && worker_->on_worker_thread()) deferred_errors_.push_back(m);
    else if (diag_) diag_->warn(m);
    std::lock_guard<std::mutex> ig(inner_mu_);
    return inner_.open(path, write, create, truncate, fd);
}

void ZpackVfs::keep(const std::shared_ptr<Container>& c) {
    if (!opt_.keep_headers) return;
    kept_.push_front(c);  // adopt runs only for a path with no live container, so c is not in the list yet
    while (kept_.size() > opt_.keep_headers) kept_.pop_back();  // may close a container: inner_mu_ after mu_
}

void ZpackVfs::forget(const std::string& path) {
    sizes_.erase(path);
    plain_.erase(path);
    path_ids_.erase(path);
    live_.erase(path);
    for (auto it = kept_.begin(); it != kept_.end();)
        it = (*it)->path == path ? kept_.erase(it) : std::next(it);
}

VfsError ZpackVfs::load(const std::string& path, Fd ifd, std::shared_ptr<Container>& c) {
    c.reset();
    auto live = live_.find(path);
    if (live != live_.end()) {
        if ((c = live->second.lock())) {
            ++st_.live_hits;
            return VfsError::Ok;
        }
        live_.erase(live);
    }
    bool is_c = false;
    zpack::Header h;
    const std::string why = read_header(ifd, is_c, h);
    if (!why.empty()) return fail(path, why);
    if (!is_c) return VfsError::Ok;
    return adopt(path, std::move(h), c);
}

VfsError ZpackVfs::probe_size(const std::string& path, bool& is_container, uint64_t& size) {
    is_container = false;
    auto s = sizes_.find(path);
    if (s != sizes_.end()) {
        is_container = true;
        size = s->second;
        return VfsError::Ok;
    }
    if (plain_.count(path)) return VfsError::Ok;   // read before: a plain file
    Fd ifd = 0;
    if (inner_open(path, false, false, false, ifd) != VfsError::Ok) return VfsError::Ok;  // the caller's own call reports it
    std::shared_ptr<Container> c;
    const VfsError e = load(path, ifd, c);
    close_inner(ifd);
    if (e != VfsError::Ok) return e;
    if (c) {
        is_container = true;
        size = c->h.size;
    } else {
        plain_.insert(path);
    }
    return VfsError::Ok;
}

VfsError ZpackVfs::stat(const std::string& path, VfsStat& out) {
    std::lock_guard<std::mutex> g(mu_);
    VfsError e;
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        e = inner_.stat(path, out);
    }
    if (e != VfsError::Ok || out.is_dir || !sniffed(path)) return e;
    bool is_c = false;
    uint64_t size = 0;
    const VfsError pe = probe_size(path, is_c, size);
    if (pe != VfsError::Ok) return pe;
    if (is_c) out.size = size, out.read_only = true;
    return VfsError::Ok;
}

VfsError ZpackVfs::list_dir(const std::string& path, std::vector<VfsEntry>& out) {
    std::lock_guard<std::mutex> g(mu_);
    VfsError e;
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        e = inner_.list_dir(path, out);
    }
    if (e != VfsError::Ok) return e;
    for (auto& ent : out) {
        const std::string p = path + "/" + ent.name;
        if (ent.st.is_dir || !sniffed(p)) continue;
        bool is_c = false;
        uint64_t size = 0;
        if (probe_size(p, is_c, size) == VfsError::Ok && is_c) ent.st.size = size, ent.st.read_only = true;
    }
    return VfsError::Ok;
}

VfsError ZpackVfs::open_known(const std::string& path, bool write, bool create, bool truncate, const VfsStat& known,
                              Fd& fd) {
    {
        std::lock_guard<std::mutex> g(mu_);
        if (!sniffed(path)) {
            fd = 0;
            Fd ifd = 0;
            VfsError e;
            {
                std::lock_guard<std::mutex> ig(inner_mu_);
                e = inner_.open_known(path, write, create, truncate, known, ifd);
            }
            if (e == VfsError::Ok) fds_[ifd] = Open{}, fd = ifd;
            return e;
        }
    }
    return open(path, write, create, truncate, fd);
}

VfsError ZpackVfs::list_names(const std::string& path, std::vector<std::string>& out) {
    std::lock_guard<std::mutex> g(mu_);  // same lock order as list_dir
    std::lock_guard<std::mutex> ig(inner_mu_);
    return inner_.list_names(path, out);
}

VfsError ZpackVfs::open(const std::string& path, bool write, bool create, bool truncate, Fd& fd) {
    fd = 0;
    std::lock_guard<std::mutex> g(mu_);
    if (!sniffed(path)) {
        Fd ifd = 0;
        VfsError e;
        e = inner_open(path, write, create, truncate, ifd);
        if (e == VfsError::Ok) fds_[ifd] = Open{}, fd = ifd;
        return e;
    }
    // Under a sniffed prefix: look before allowing a write, so a container is never opened for writing.
    Fd ifd = 0;
    VfsError e;
    if (!write && !create && !truncate && plain_.count(path)) {   // known plain file: no header read
        e = inner_open(path, false, false, false, ifd);
        if (e == VfsError::Ok) fds_[ifd] = Open{}, fd = ifd;
        return e;
    }
    e = inner_open(path, false, false, false, ifd);
    if (e == VfsError::Ok) {
        std::shared_ptr<Container> c;
        e = load(path, ifd, c);
        if (e != VfsError::Ok) {
            close_inner(ifd);
            return e;
        }
        if (c) {
            if (write || truncate) {
                close_inner(ifd);
                return VfsError::ReadOnly;
            }
            Open o;
            o.c = c;
            o.seq = io::SeqDetector(opt_.readahead_base, opt_.readahead_max);
            fds_[ifd] = o;
            fd = ifd;
            return VfsError::Ok;
        }
        if (!write && !truncate) {
            plain_.insert(path);
            fds_[ifd] = Open{};
            fd = ifd;
            return VfsError::Ok;
        }
        close_inner(ifd);
    } else if (!create) {
        return e;
    }
    e = inner_open(path, write, create, truncate, ifd);
    if (e == VfsError::Ok) {
        forget(path);
        fds_[ifd] = Open{};
        fd = ifd;
    }
    return e;
}

VfsError ZpackVfs::close(Fd fd) {
    std::shared_ptr<Container> keep;  // a container may die here: its fd closes after mu_ is released
    std::lock_guard<std::mutex> g(mu_);
    auto it = fds_.find(fd);
    if (it == fds_.end()) return VfsError::BadHandle;
    keep = std::move(it->second.c);
    fds_.erase(it);
    std::lock_guard<std::mutex> ig(inner_mu_);
    return inner_.close(fd);
}

ZpackVfs::DecodeCtx* ZpackVfs::take_ctx() {
    if (!ctx_pool_.empty()) {
        DecodeCtx* d = ctx_pool_.back();
        ctx_pool_.pop_back();
        return d;
    }
    DecodeCtx* d = new DecodeCtx;
    d->dctx = ZSTD_createDCtx();
    return d;
}

void ZpackVfs::give_ctx(DecodeCtx* d) { ctx_pool_.push_back(d); }

std::string ZpackVfs::decode_plain(const Container& c, uint32_t i, uint8_t* dst, DecodeCtx& dc, bool& raw) {
    const zpack::Entry& e = c.h.table[i];
    const uint32_t want = c.h.block_len(i);
    raw = e.raw;
    uint8_t* src = dst;
    if (!e.raw) {
        if (dc.scratch.size() < e.stored) dc.scratch.resize(e.stored);
        src = dc.scratch.data();
    }
    uint32_t got = 0;
    VfsError re;
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        slow_block(opt_.slow_block_us);
        re = inner_.read(c.fd, e.offset, src, e.stored, got);
    }
    phys_bytes_.fetch_add(got, std::memory_order_relaxed);
    if (re != VfsError::Ok || got != e.stored)
        return "block " + std::to_string(i) + " is truncated (" + std::to_string(got) + " of " +
               std::to_string(e.stored) + " bytes)";
    if (!e.raw) {
        const int64_t d0 = now_ns();
        const size_t n = ZSTD_decompressDCtx(static_cast<ZSTD_DCtx*>(dc.dctx), dst, want, src, e.stored);
        decode_ns_.fetch_add(static_cast<uint64_t>(now_ns() - d0), std::memory_order_relaxed);
        if (ZSTD_isError(n)) return "block " + std::to_string(i) + ": zstd: " + ZSTD_getErrorName(n);
        if (n != want) return "block " + std::to_string(i) + " decodes to the wrong size";
    }
    decoded_bytes_.fetch_add(want, std::memory_order_relaxed);
    if (zpack::crc32(dst, want) != e.crc) return "block " + std::to_string(i) + " CRC-32 mismatch";
    return {};
}

// v2 (ADR 0034 3.2): the container a reference or duplicate names. Called with no lock held.
std::string ZpackVfs::resolve_base(const Container& c, uint16_t slot, std::shared_ptr<Container>& out) {
    const zpack::BaseRef& row = c.h.bases[slot];
    const std::string path = c.game_root.empty() ? row.path : c.game_root + "/" + row.path;
    const std::string what = "base " + row.path;
    std::unique_lock<std::mutex> g(mu_);
    if ((out = c.base_slots[slot].lock())) return {};
    auto adopt_found = [&](const std::shared_ptr<Container>& b) {
        out = b;
        c.base_slots[slot] = b;
        for (auto it = bases_.begin(); it != bases_.end(); ++it)
            if (*it == b) {
                bases_.splice(bases_.begin(), bases_, it);
                return;
            }
        bases_.push_front(b);
        while (bases_.size() > opt_.base_containers) bases_.pop_back();  // may close a base: inner_mu_ after mu_
    };
    if (path == c.path) return what + " is the container itself";
    auto lv = live_.find(path);
    if (lv != live_.end())
        if (auto b = lv->second.lock()) {
            adopt_found(b);
            return {};
        }
    g.unlock();
    Fd ifd = 0;
    VfsError oe;
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        oe = inner_.open(path, false, false, false, ifd);
    }
    if (oe != VfsError::Ok) return what + " cannot be opened (" + path + ")";
    bool is_c = false;
    zpack::Header h;
    const std::string why = read_header(ifd, is_c, h);
    close_inner(ifd);
    if (!why.empty()) return what + " is not a usable container: " + why;
    if (!is_c) return what + " is not a zpack container";
    if (h.size != row.size || h.shift != row.shift || std::memcmp(h.sha256, row.sha256, 32) != 0)
        return what + " does not match what " + c.path + " was packed against (size, SHA-256 or block shift)";
    g.lock();
    lv = live_.find(path);
    std::shared_ptr<Container> b;
    if (lv != live_.end()) b = lv->second.lock();
    if (!b) {
        const VfsError ae = adopt(path, std::move(h), b);
        if (ae != VfsError::Ok) return what + " cannot be opened for decoding (" + path + ")";
    }
    adopt_found(b);
    return {};
}

std::string ZpackVfs::base_block(const Container& b, uint32_t blk, DecodeCtx& dc, uint8_t* into) {
    if (blk >= b.h.table.size()) return "base block " + std::to_string(blk) + " is past the end of " + b.path;
    if (b.h.table[blk].kind >= zpack::kKindRef)
        return "reference to a reference (block " + std::to_string(blk) + " of " + b.path + ")";
    const uint32_t len = b.h.block_len(blk);
    if (!into) {  // a prefix for a reference frame
        if (dc.prefix.size() < len) dc.prefix.resize(len);
        into = dc.prefix.data();
    }
    const io::BlockKey key{b.id, blk};
    std::unique_lock<std::mutex> g(mu_);
    for (;;) {
        if (cache_.contains(key)) {
            std::memcpy(into, cache_.get(key)->data(), len);
            ++st_.ref_base_hits;
            return {};
        }
        auto p = pending_.find(key);
        if (p == pending_.end() || p->second != Pend::InFlight) break;
        ngb::kshim::waitwatch::Scope watch("zpack-base-block", "another host thread decoding the base block", "in-flight block");
        cv_.wait(g, [&] {
            auto q = pending_.find(key);
            return q == pending_.end() || q->second != Pend::InFlight;
        });
    }
    pending_[key] = Pend::InFlight;  // a base block waits on nothing, so the wait graph stays two levels deep
    g.unlock();
    bool raw = false;
    const std::string why = decode_plain(b, blk, into, dc, raw);
    g.lock();
    pending_.erase(key);
    cv_.notify_all();
    if (!why.empty()) return "base " + b.path + ": " + why;
    ++st_.ref_base_decodes;
    if (opt_.cache_ref_bases && cache_.budget(b.hot ? 1 : 0))
        cache_.put(key, std::vector<uint8_t>(into, into + len), b.hot, false);
    return {};
}

std::string ZpackVfs::decode_block(const Container& c, uint32_t i, uint8_t* dst, DecodeCtx& dc, bool& raw) {
    const zpack::Entry& e = c.h.table[i];
    if (e.kind <= zpack::kKindZstd) return decode_plain(c, i, dst, dc, raw);
    raw = false;
    const uint32_t want = c.h.block_len(i);
    std::shared_ptr<Container> keep;
    const Container* b = &c;
    if (e.slot != zpack::kSelfSlot) {
        const std::string why = resolve_base(c, e.slot, keep);
        if (!why.empty()) return "block " + std::to_string(i) + ": " + why;
        b = keep.get();
    }
    if (e.base_block >= b->h.table.size())
        return "block " + std::to_string(i) + ": base block " + std::to_string(e.base_block) + " is past the end of " + b->path;
    const uint32_t blen = b->h.block_len(e.base_block);
    if (e.kind == zpack::kKindDup) {
        if (blen != want || b->h.table[e.base_block].crc != e.crc)
            return "block " + std::to_string(i) + ": duplicate differs from its base block";
        const std::string why = base_block(*b, e.base_block, dc, dst);  // the base block decodes straight into dst
        if (!why.empty()) return "block " + std::to_string(i) + ": " + why;
        std::lock_guard<std::mutex> g(mu_);
        ++st_.dup_blocks;
        return {};
    }
    const std::string why = base_block(*b, e.base_block, dc, nullptr);
    if (!why.empty()) return "block " + std::to_string(i) + ": " + why;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (blen > st_.max_prefix_bytes) st_.max_prefix_bytes = blen;
    }
    if (dc.scratch.size() < e.stored) dc.scratch.resize(e.stored);
    uint32_t got = 0;
    VfsError re;
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        slow_block(opt_.slow_block_us);
        re = inner_.read(c.fd, e.offset, dc.scratch.data(), e.stored, got);
    }
    phys_bytes_.fetch_add(got, std::memory_order_relaxed);
    if (re != VfsError::Ok || got != e.stored)
        return "block " + std::to_string(i) + " is truncated (" + std::to_string(got) + " of " +
               std::to_string(e.stored) + " bytes)";
    ZSTD_DCtx* dctx = static_cast<ZSTD_DCtx*>(dc.dctx);
    const int64_t d0 = now_ns();
    ZSTD_DCtx_reset(dctx, ZSTD_reset_session_only);
    size_t n = ZSTD_DCtx_refPrefix(dctx, dc.prefix.data(), blen);
    if (!ZSTD_isError(n)) n = ZSTD_decompressDCtx(dctx, dst, want, dc.scratch.data(), e.stored);
    ZSTD_DCtx_reset(dctx, ZSTD_reset_session_and_parameters);  // drop the prefix reference
    decode_ns_.fetch_add(static_cast<uint64_t>(now_ns() - d0), std::memory_order_relaxed);
    if (!ZSTD_isError(n)) decoded_bytes_.fetch_add(want, std::memory_order_relaxed);
    if (ZSTD_isError(n)) return "block " + std::to_string(i) + ": zstd: " + ZSTD_getErrorName(n);
    if (n != want) return "block " + std::to_string(i) + " decodes to the wrong size";
    if (zpack::crc32(dst, want) != e.crc) return "block " + std::to_string(i) + " CRC-32 mismatch";
    std::lock_guard<std::mutex> g(mu_);
    ++st_.ref_decodes;
    return {};
}

VfsError ZpackVfs::read(Fd fd, uint64_t off, void* dst, uint32_t len, uint32_t& got) {
    got = 0;
    if (worker_ && !worker_->on_worker_thread()) flush_diag();
    std::unique_lock<std::mutex> g(mu_);
    auto it = fds_.find(fd);
    if (it == fds_.end()) return VfsError::BadHandle;
    if (!it->second.c) {
        g.unlock();
        std::lock_guard<std::mutex> ig(inner_mu_);
        return inner_.read(fd, off, dst, len, got);
    }
    const std::shared_ptr<Container> cp = it->second.c;  // keeps the container alive while the lock is dropped
    const Container& c = *cp;
    if (off >= c.h.size || len == 0) return VfsError::Ok;
    const int64_t r0 = now_ns();
    const uint64_t end = std::min<uint64_t>(c.h.size, off + len);
    uint8_t* out = static_cast<uint8_t*>(dst);
    const uint32_t shift = c.h.shift;
    bool missed = false;
    for (uint64_t pos = off; pos < end;) {
        const uint32_t i = static_cast<uint32_t>(pos >> shift);
        const uint64_t bstart = static_cast<uint64_t>(i) << shift;
        const uint32_t blen = c.h.block_len(i);
        const uint32_t in = static_cast<uint32_t>(pos - bstart);
        const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(blen - in, end - pos));
        const io::BlockKey key{c.id, i};
        bool counted_miss = false;
        for (;;) {
            if (cache_.contains(key)) {
                const std::vector<uint8_t>* hit = cache_.get(key);
                ++st_.cache_hits;
                std::memcpy(out + (pos - off), hit->data() + in, n);
                break;
            }
            if (!counted_miss) ++st_.cache_misses, counted_miss = true, missed = true;
            auto p = pending_.find(key);
            if (p != pending_.end() && p->second == Pend::InFlight) {
                // Another thread (the I/O worker, or a reader on another host thread) is decoding this block: wait
                // for it rather than decode it twice.
                ++st_.inflight_waits;
                const int64_t t0 = now_ns();
                ngb::kshim::waitwatch::Scope watch("zpack-block", "the I/O worker or another reader decoding the block", "in-flight block");
                cv_.wait(g, [&] {
                    auto q = pending_.find(key);
                    return q == pending_.end() || q->second != Pend::InFlight;
                });
                st_.inflight_wait_ns += static_cast<uint64_t>(now_ns() - t0);
                if (cache_.contains(key)) continue;
                // The other decode failed or its block was not kept (direct, or too big for a tier): decode here.
            }
            pending_[key] = Pend::InFlight;  // a queued read-ahead of this block now skips it
            if (req_) {  // a demand: coalesces with (and upgrades) a queued read-ahead of the block
                req_->submit(key, io::ReqClass::Demand, blen);
                req_->advance(key, io::ReqState::Reading);
            }
            // A reference block is always cached under its own key (ADR 0034 3.4); plain and duplicate blocks decode direct.
            const bool direct = in == 0 && n == blen && !c.hot && c.h.table[i].kind != zpack::kKindRef;
            std::vector<uint8_t> buf;
            if (!direct) buf.resize(blen);
            DecodeCtx* dc = take_ctx();
            g.unlock();
            bool raw = false;
            std::string why;
            {
                ngb::prof::GuestScope zone(ngb::prof::kZpack);   // a no-op on the I/O worker (not the guest thread)
                why = decode_block(c, i, direct ? out + (pos - off) : buf.data(), *dc, raw);
            }
            g.lock();
            give_ctx(dc);
            pending_.erase(key);
            cv_.notify_all();
            if (req_) {
                req_->advance(key, why.empty() ? io::ReqState::CpuReady : io::ReqState::Failed);
                req_->evict(key);
            }
            if (!why.empty()) {
                got = 0;
                return fail(c.path, why);
            }
            ++(raw ? st_.raw_blocks : st_.blocks_decoded);
            ++st_.demand_decodes;
            if (direct) {
                ++st_.direct;
            } else {
                std::memcpy(out + (pos - off), buf.data() + in, n);
                if (cache_.budget(c.hot ? 1 : 0)) cache_.put(key, std::move(buf), c.hot, false);
            }
            break;
        }
        pos += n;
    }
    got = static_cast<uint32_t>(end - off);
    st_.bytes_out += got;
    ++st_.reads;
    st_.bytes_requested += len;
    const uint64_t rns = static_cast<uint64_t>(now_ns() - r0);
    st_.read_ns += rns;
    if (rns > st_.max_read_ns) st_.max_read_ns = rns;
    if (worker_ && !closing_) after_read(fd, cp, off, end, missed);
    return VfsError::Ok;
}

void ZpackVfs::after_read(Fd fd, const std::shared_ptr<Container>& c, uint64_t off, uint64_t end, bool missed) {
    const uint32_t shift = c->h.shift;
    const uint32_t count = static_cast<uint32_t>(c->h.table.size());
    auto it = fds_.find(fd);
    if (it != fds_.end() && opt_.readahead_base) {
        const uint32_t w = it->second.seq.on_read(off, static_cast<uint32_t>(end - off), c->h.block_size());
        const uint32_t last = static_cast<uint32_t>((end - 1) >> shift);
        for (uint32_t k = 1; k <= w && last + k < count; ++k) queue_block(c, last + k);
    }
    const bool under_base = c->path.size() > pattern_base_.size() + 1 &&
                            c->path.compare(0, pattern_base_.size(), pattern_base_) == 0;
    if (!learn_path_.empty() && recorded_.size() < 400000 && under_base) {
        const std::string rel = c->path.substr(pattern_base_.size() + 1);
        const auto now = std::chrono::steady_clock::now();
        bool fresh = false;
        for (uint32_t b = static_cast<uint32_t>(off >> shift), e = static_cast<uint32_t>((end - 1) >> shift); b <= e; ++b) {
            if (!rec_seen_.emplace(rel, b).second) continue;
            // A first-touch read after a quiet spell starts a segment ("#scene" in the written list).
            if (!fresh && opt_.scene_gap_ms && !recorded_.empty() &&
                now - rec_last_new_ >= std::chrono::milliseconds(opt_.scene_gap_ms) &&
                (rec_scenes_.empty() || rec_scenes_.back() != recorded_.size()))
                rec_scenes_.push_back(recorded_.size());
            fresh = true;
            recorded_.emplace_back(rel, b);
        }
        if (fresh) rec_last_new_ = now;
    }
    if (have_pattern_ && opt_.pattern_lookahead && under_base) {
        const std::string rel = c->path.substr(pattern_base_.size() + 1);
        std::vector<io::PatternList::Item> next;
        const uint32_t blk = static_cast<uint32_t>(off >> shift);
        if (scene_mode_) {
            bool switched = false;
            std::vector<io::PatternList::Item> plain;
            if (!pattern_.on_demand_scene(rel, blk, missed, opt_.pattern_lookahead, opt_.scene_window,
                                          opt_.scene_min_pairs, opt_.scene_head, plain, next, switched))
                return;
            ++st_.pattern_hits;
            if (switched) {
                ++scene_gen_, ++st_.scene_switches;  // queued blocks of the old scene are dropped
                if (req_) req_->scene_changed();
            }
            queue_items(c, rel, plain, 0);  // the plain lookahead first: the guest's nearest next reads
            st_.scene_queued += next.size();
            queue_items(c, rel, next, scene_gen_);
        } else if (pattern_.on_demand(rel, blk, opt_.pattern_lookahead, next)) {
            ++st_.pattern_hits;
            queue_items(c, rel, next, 0);
        }
    }
}

void ZpackVfs::queue_items(const std::shared_ptr<Container>& c, const std::string& rel,
                           const std::vector<io::PatternList::Item>& next, uint64_t gen) {
    const uint32_t count = static_cast<uint32_t>(c->h.table.size());
    // Group consecutive pairs of one file into one task.
    for (size_t a = 0; a < next.size();) {
        size_t b = a;
        std::vector<uint32_t> blocks;
        while (b < next.size() && next[b].path == next[a].path) blocks.push_back(next[b++].block);
        if (next[a].path == rel) {
            for (uint32_t blk : blocks)
                if (blk < count) queue_block(c, blk, gen);
        } else {
            queue_path(next[a].path, std::move(blocks), gen);
        }
        a = b;
    }
}

void ZpackVfs::queue_block(const std::shared_ptr<Container>& c, uint32_t i, uint64_t gen) {
    const io::BlockKey key{c->id, i};
    if (cache_.contains(key) || pending_.count(key)) return;
    if (req_ && !req_->submit(key, io::ReqClass::Speculative, c->h.block_len(i)).accepted) {
        ++st_.prefetch_dropped;  // backpressure: over the queue or the speculative byte budget
        return;
    }
    pending_[key] = Pend::Queued;
    ++outstanding_;
    ++st_.prefetch_queued;
    // The task holds the container weakly: a file the guest closed is not decoded ahead any more, and no task can
    // keep a container (whose destructor calls back into this object) alive past ~ZpackVfs.
    std::weak_ptr<Container> wc = c;
    const uint64_t id = c->id;
    if (!worker_->post([this, wc, id, i, gen](bool cancelled) { prefetch_task(wc, id, i, gen, cancelled); }, false)) {
        pending_.erase(key);
        --outstanding_;
        ++st_.prefetch_dropped;
        if (req_) req_->evict(key);
    }
}

void ZpackVfs::queue_path(const std::string& rel, std::vector<uint32_t> blocks, uint64_t gen) {
    queue_host_path(pattern_base_ + "/" + rel, std::move(blocks), gen);
}

void ZpackVfs::warm(const std::string& path, uint32_t first_blocks) {
    std::lock_guard<std::mutex> g(mu_);
    if (!worker_ || closing_ || !sniffed(path) || plain_.count(path)) return;  // a known plain file: nothing to warm
    if (auto lv = live_.find(path); lv != live_.end())
        if (lv->second.lock()) return;  // open or kept already: its reads do their own read-ahead
    ++st_.warm_requests;
    std::vector<uint32_t> blocks;
    for (uint32_t b = 0; b < first_blocks; ++b) blocks.push_back(b);
    queue_host_path(path, std::move(blocks), 0);
}

void ZpackVfs::queue_host_path(const std::string& path, std::vector<uint32_t> blocks, uint64_t gen) {
    // The container may not be open: resolve it on the worker, and read its header without holding mu_ (the guest
    // must never wait on the worker's I/O for a lock).
    ++outstanding_;
    const bool ok = worker_->post(
        [this, path, blocks, gen](bool cancelled) {
            std::unique_lock<std::mutex> g(mu_);
            std::shared_ptr<Container> c;
            if (gen && gen != scene_gen_ && !cancelled) {
                st_.scene_cancelled += blocks.size();  // the scene changed: do not even open the file
                cancelled = true;
            }
            if (!cancelled && !closing_) {
                for (auto& p : pinned_)
                    if (p.first == path) c = p.second;
                if (!c) {
                    auto lv = live_.find(path);
                    if (lv != live_.end()) c = lv->second.lock();
                }
                if (!c && sniffed(path)) {
                    g.unlock();
                    Fd ifd = 0;
                    bool opened, is_c = false;
                    zpack::Header h;
                    std::string why;
                    {
                        std::lock_guard<std::mutex> ig(inner_mu_);
                        opened = inner_.open(path, false, false, false, ifd) == VfsError::Ok;
                    }
                    if (opened) {
                        why = read_header(ifd, is_c, h);
                        close_inner(ifd);
                    }
                    g.lock();
                    if (opened && !is_c && why.empty()) plain_.insert(path);  // not a container: never probe it again
                    auto lv = live_.find(path);  // the guest may have opened it meanwhile
                    if (lv != live_.end()) c = lv->second.lock();
                    if (!c && opened && is_c && why.empty() && !closing_) adopt(path, std::move(h), c);
                }
                if (c && !closing_) {
                    bool pinned = false;
                    for (auto& p : pinned_) pinned |= p.first == path;
                    if (!pinned) {
                        pinned_.emplace_back(path, c);
                        if (pinned_.size() > opt_.pinned_containers) pinned_.pop_front();
                    }
                    for (uint32_t b : blocks)
                        if (b < c->h.table.size()) queue_block(c, b, gen);
                }
            }
            c.reset();
            --outstanding_;
            cv_.notify_all();
        },
        false);
    if (!ok) --outstanding_;
}

void ZpackVfs::prefetch_task(const std::weak_ptr<Container>& wc, uint64_t id, uint32_t i, uint64_t gen, bool cancelled) {
    const io::BlockKey key{id, i};
    std::unique_lock<std::mutex> g(mu_);
    auto p = pending_.find(key);
    const bool mine = p != pending_.end() && p->second == Pend::Queued;
    if (mine && gen && gen != scene_gen_ && !cancelled) {  // queued for a scene the guest has left
        ++st_.scene_cancelled;
        cancelled = true;
    }
    std::shared_ptr<Container> c = mine && !cancelled && !closing_ ? wc.lock() : nullptr;
    if (!c) {  // dropped, the file was closed, or a reader took the block over
        if (mine) pending_.erase(p), ++st_.prefetch_dropped;
        io::ReqState rs;
        if (req_ && mine && req_->find(key, rs) && rs == io::ReqState::Queued) req_->evict(key);  // not a reader's
        --outstanding_;
        cv_.notify_all();
        return;
    }
    p->second = Pend::InFlight;
    if (req_) req_->advance(key, io::ReqState::Reading);
    std::vector<uint8_t> buf(c->h.block_len(i));
    DecodeCtx* dc = take_ctx();
    g.unlock();
    bool raw = false;
    const std::string why = decode_block(*c, i, buf.data(), *dc, raw);
    g.lock();
    give_ctx(dc);
    pending_.erase(key);
    if (req_) {  // CPU-ready (in the cache, which owns the bytes from here) or failed; the record retires either way
        req_->advance(key, why.empty() ? io::ReqState::CpuReady : io::ReqState::Failed);
        req_->evict(key);
    }
    if (why.empty()) {
        ++(raw ? st_.raw_blocks : st_.blocks_decoded);
        ++st_.prefetch_decodes;
        cache_.put(key, std::move(buf), c->hot, true);
    } else {
        fail(c->path, why);  // a later demand read of the block reports it again, on the guest side
    }
    c.reset();  // before the count drops: the destructor may run here (it takes inner_mu_, after mu_)
    --outstanding_;
    cv_.notify_all();
}

VfsError ZpackVfs::write(Fd fd, uint64_t off, const void* src, uint32_t len, uint32_t& put) {
    put = 0;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = fds_.find(fd);
        if (it == fds_.end()) return VfsError::BadHandle;
        if (it->second.c) return VfsError::ReadOnly;
    }
    std::lock_guard<std::mutex> ig(inner_mu_);
    return inner_.write(fd, off, src, len, put);
}

VfsError ZpackVfs::size(Fd fd, uint64_t& out) {
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = fds_.find(fd);
        if (it == fds_.end()) return VfsError::BadHandle;
        if (it->second.c) return out = it->second.c->h.size, VfsError::Ok;
    }
    std::lock_guard<std::mutex> ig(inner_mu_);
    return inner_.size(fd, out);
}

VfsError ZpackVfs::truncate(Fd fd, uint64_t size) {
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = fds_.find(fd);
        if (it == fds_.end()) return VfsError::BadHandle;
        if (it->second.c) return VfsError::ReadOnly;
    }
    std::lock_guard<std::mutex> ig(inner_mu_);
    return inner_.truncate(fd, size);
}

VfsError ZpackVfs::flush(Fd fd) {
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = fds_.find(fd);
        if (it == fds_.end()) return VfsError::BadHandle;
        if (it->second.c) return VfsError::Ok;
    }
    std::lock_guard<std::mutex> ig(inner_mu_);
    return inner_.flush(fd);
}

VfsError ZpackVfs::mkdir(const std::string& path) {
    std::lock_guard<std::mutex> ig(inner_mu_);
    return inner_.mkdir(path);
}

uint64_t ZpackVfs::free_bytes(const std::string& path) {
    std::lock_guard<std::mutex> ig(inner_mu_);
    return inner_.free_bytes(path);
}

uint64_t ZpackVfs::total_bytes(const std::string& path) {
    std::lock_guard<std::mutex> ig(inner_mu_);
    return inner_.total_bytes(path);
}

VfsError ZpackVfs::remove(const std::string& path) {
    std::lock_guard<std::mutex> g(mu_);
    VfsError e;
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        e = inner_.remove(path);
    }
    if (e == VfsError::Ok) forget(path);
    return e;
}

VfsError ZpackVfs::rename(const std::string& from, const std::string& to) {
    std::lock_guard<std::mutex> g(mu_);
    VfsError e;
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        e = inner_.rename(from, to);
    }
    if (e == VfsError::Ok) {
        for (const auto* p : {&from, &to}) forget(*p);
    }
    return e;
}

}  // namespace ngb::kshim
