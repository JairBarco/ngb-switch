// SPDX-License-Identifier: GPL-3.0-or-later
// ZpackVfs: see zpack_vfs.hpp and docs/adr/0020-install-size.md ("Container format (version 1)").
#include "zpack_vfs.hpp"

#include <zstd.h>

#include "io_worker.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

namespace ngb::kshim {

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

std::string parse(const uint8_t* head, const uint8_t* table, size_t table_len, uint64_t container_size, Header& out) {
    if (container_size < kHeaderSize) return "truncated header";
    if (std::memcmp(head, "NGBZ", 4) != 0) return "bad magic";
    if (crc32(head, 92) != le32(head + 92)) return "header checksum mismatch";
    if (le16(head + 4) != kVersion || le16(head + 6) != kHeaderSize) return "unsupported version or header size";
    if (head[8] != kCodecZstd || le16(head + 10) != 0) return "unsupported codec or flags";
    for (int i = 68; i < 92; ++i)
        if (head[i]) return "reserved header bytes are not zero";
    const uint8_t shift = head[9];
    if (shift < kMinShift || shift > kMaxShift) return "bad block shift";
    const uint32_t count = le32(head + 12);
    const uint64_t size = le64(head + 16), data_off = le64(head + 24);
    const uint64_t bs = 1ull << shift;
    if (size > (1ull << 48) || count != (size + bs - 1) / bs) return "block count does not match the size";
    const uint64_t table_bytes = static_cast<uint64_t>(count) * kEntrySize;
    if (data_off < kHeaderSize + table_bytes || data_off > container_size) return "bad data offset";
    if (table_len < table_bytes) return "truncated block table";
    if (crc32(table, static_cast<size_t>(table_bytes)) != le32(head + 64)) return "block table checksum mismatch";
    out.shift = shift;
    out.size = size;
    out.data_off = data_off;
    std::memcpy(out.sha256, head + 32, 32);
    out.table.assign(count, Entry{});
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* e = table + static_cast<size_t>(i) * kEntrySize;
        Entry& x = out.table[i];
        x.offset = le64(e);
        const uint32_t word = le32(e + 8);
        x.raw = (word & kRawFlag) != 0;
        x.stored = word & ~kRawFlag;
        x.crc = le32(e + 12);
        const uint32_t want = out.block_len(i);
        if (x.offset < data_off || x.offset > container_size || x.stored > container_size - x.offset)
            return "block " + std::to_string(i) + " lies outside the container";
        if (x.raw ? x.stored != want : (x.stored == 0 || x.stored >= want))
            return "block " + std::to_string(i) + " has a bad stored length";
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
    : inner_(inner), prefixes_(std::move(prefixes)), opt_(opt), diag_(diag), cache_(opt.cache_bytes, opt.hot_bytes) {}

ZpackVfs::~ZpackVfs() {
    {
        std::unique_lock<std::mutex> g(mu_);
        closing_ = true;  // queued read-ahead becomes a no-op; wait for the tasks already handed to the worker
        cv_.wait(g, [this] { return outstanding_ == 0; });
        pinned_.clear();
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
    const uint64_t table_bytes = static_cast<uint64_t>(zpack::block_count(head, got)) * zpack::kEntrySize;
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
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        if (inner_.open(path, false, false, false, ct->fd) != VfsError::Ok) return fail(path, "cannot open for decoding");
    }
    ct->owner = this;
    ct->path = path;
    ct->h = std::move(h);
    ct->hot = ct->h.size <= opt_.hot_file_max;
    auto id = path_ids_.find(path);
    if (id == path_ids_.end()) id = path_ids_.emplace(path, next_id_++).first;
    ct->id = id->second;
    sizes_[path] = ct->h.size;
    live_[path] = ct;
    c = std::move(ct);
    ++st_.opens;
    return VfsError::Ok;
}

VfsError ZpackVfs::load(const std::string& path, Fd ifd, std::shared_ptr<Container>& c) {
    c.reset();
    auto live = live_.find(path);
    if (live != live_.end()) {
        if ((c = live->second.lock())) return VfsError::Ok;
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
    Fd ifd = 0;
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        if (inner_.open(path, false, false, false, ifd) != VfsError::Ok) return VfsError::Ok;  // let the caller's
    }                                                                                           // own call report it
    std::shared_ptr<Container> c;
    const VfsError e = load(path, ifd, c);
    close_inner(ifd);
    if (e != VfsError::Ok) return e;
    if (c) {
        is_container = true;
        size = c->h.size;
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

VfsError ZpackVfs::open(const std::string& path, bool write, bool create, bool truncate, Fd& fd) {
    fd = 0;
    std::lock_guard<std::mutex> g(mu_);
    if (!sniffed(path)) {
        Fd ifd = 0;
        VfsError e;
        {
            std::lock_guard<std::mutex> ig(inner_mu_);
            e = inner_.open(path, write, create, truncate, ifd);
        }
        if (e == VfsError::Ok) fds_[ifd] = Open{}, fd = ifd;
        return e;
    }
    // Under a sniffed prefix: look before allowing a write, so a container is never opened for writing.
    Fd ifd = 0;
    VfsError e;
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        e = inner_.open(path, false, false, false, ifd);
    }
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
            fds_[ifd] = Open{};
            fd = ifd;
            return VfsError::Ok;
        }
        close_inner(ifd);
    } else if (!create) {
        return e;
    }
    {
        std::lock_guard<std::mutex> ig(inner_mu_);
        e = inner_.open(path, write, create, truncate, ifd);
    }
    if (e == VfsError::Ok) {
        sizes_.erase(path);
        path_ids_.erase(path);
        live_.erase(path);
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

std::string ZpackVfs::decode_block(const Container& c, uint32_t i, uint8_t* dst, DecodeCtx& dc, bool& raw) {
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
        re = inner_.read(c.fd, e.offset, src, e.stored, got);
    }
    if (re != VfsError::Ok || got != e.stored)
        return "block " + std::to_string(i) + " is truncated (" + std::to_string(got) + " of " +
               std::to_string(e.stored) + " bytes)";
    if (!e.raw) {
        const size_t n = ZSTD_decompressDCtx(static_cast<ZSTD_DCtx*>(dc.dctx), dst, want, src, e.stored);
        if (ZSTD_isError(n)) return "block " + std::to_string(i) + ": zstd: " + ZSTD_getErrorName(n);
        if (n != want) return "block " + std::to_string(i) + " decodes to the wrong size";
    }
    if (zpack::crc32(dst, want) != e.crc) return "block " + std::to_string(i) + " CRC-32 mismatch";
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
    const uint64_t end = std::min<uint64_t>(c.h.size, off + len);
    uint8_t* out = static_cast<uint8_t*>(dst);
    const uint32_t shift = c.h.shift;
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
            if (!counted_miss) ++st_.cache_misses, counted_miss = true;
            auto p = pending_.find(key);
            if (p != pending_.end() && p->second == Pend::InFlight) {
                // Another thread (the I/O worker, or a reader on another host thread) is decoding this block: wait
                // for it rather than decode it twice.
                ++st_.inflight_waits;
                const int64_t t0 = now_ns();
                cv_.wait(g, [&] {
                    auto q = pending_.find(key);
                    return q == pending_.end() || q->second != Pend::InFlight;
                });
                st_.inflight_wait_ns += static_cast<uint64_t>(now_ns() - t0);
                if (cache_.contains(key)) continue;
                // The other decode failed or its block was not kept (direct, or too big for a tier): decode here.
            }
            pending_[key] = Pend::InFlight;  // a queued read-ahead of this block now skips it
            const bool direct = in == 0 && n == blen && !c.hot;
            std::vector<uint8_t> buf;
            if (!direct) buf.resize(blen);
            DecodeCtx* dc = take_ctx();
            g.unlock();
            bool raw = false;
            const std::string why = decode_block(c, i, direct ? out + (pos - off) : buf.data(), *dc, raw);
            g.lock();
            give_ctx(dc);
            pending_.erase(key);
            cv_.notify_all();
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
    if (worker_ && !closing_) after_read(fd, cp, off, end);
    return VfsError::Ok;
}

void ZpackVfs::after_read(Fd fd, const std::shared_ptr<Container>& c, uint64_t off, uint64_t end) {
    const uint32_t shift = c->h.shift;
    const uint32_t count = static_cast<uint32_t>(c->h.table.size());
    auto it = fds_.find(fd);
    if (it != fds_.end() && opt_.readahead_base) {
        const uint32_t w = it->second.seq.on_read(off, static_cast<uint32_t>(end - off), c->h.block_size());
        const uint32_t last = static_cast<uint32_t>((end - 1) >> shift);
        for (uint32_t k = 1; k <= w && last + k < count; ++k) queue_block(c, last + k);
    }
    if (have_pattern_ && opt_.pattern_lookahead && c->path.size() > pattern_base_.size() + 1 &&
        c->path.compare(0, pattern_base_.size(), pattern_base_) == 0) {
        const std::string rel = c->path.substr(pattern_base_.size() + 1);
        std::vector<io::PatternList::Item> next;
        if (pattern_.on_demand(rel, static_cast<uint32_t>(off >> shift), opt_.pattern_lookahead, next)) {
            ++st_.pattern_hits;
            // Group consecutive pairs of one file into one task.
            for (size_t a = 0; a < next.size();) {
                size_t b = a;
                std::vector<uint32_t> blocks;
                while (b < next.size() && next[b].path == next[a].path) blocks.push_back(next[b++].block);
                if (next[a].path == rel) {
                    for (uint32_t blk : blocks)
                        if (blk < count) queue_block(c, blk);
                } else {
                    queue_path(next[a].path, std::move(blocks));
                }
                a = b;
            }
        }
    }
}

void ZpackVfs::queue_block(const std::shared_ptr<Container>& c, uint32_t i) {
    const io::BlockKey key{c->id, i};
    if (cache_.contains(key) || pending_.count(key)) return;
    pending_[key] = Pend::Queued;
    ++outstanding_;
    ++st_.prefetch_queued;
    // The task holds the container weakly: a file the guest closed is not decoded ahead any more, and no task can
    // keep a container (whose destructor calls back into this object) alive past ~ZpackVfs.
    std::weak_ptr<Container> wc = c;
    const uint64_t id = c->id;
    if (!worker_->post([this, wc, id, i](bool cancelled) { prefetch_task(wc, id, i, cancelled); }, false)) {
        pending_.erase(key);
        --outstanding_;
        ++st_.prefetch_dropped;
    }
}

void ZpackVfs::queue_path(const std::string& rel, std::vector<uint32_t> blocks) {
    // The container may not be open: resolve it on the worker, and read its header without holding mu_ (the guest
    // must never wait on the worker's I/O for a lock).
    const std::string path = pattern_base_ + "/" + rel;
    ++outstanding_;
    const bool ok = worker_->post(
        [this, path, blocks](bool cancelled) {
            std::unique_lock<std::mutex> g(mu_);
            std::shared_ptr<Container> c;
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
                        if (b < c->h.table.size()) queue_block(c, b);
                }
            }
            c.reset();
            --outstanding_;
            cv_.notify_all();
        },
        false);
    if (!ok) --outstanding_;
}

void ZpackVfs::prefetch_task(const std::weak_ptr<Container>& wc, uint64_t id, uint32_t i, bool cancelled) {
    const io::BlockKey key{id, i};
    std::unique_lock<std::mutex> g(mu_);
    auto p = pending_.find(key);
    const bool mine = p != pending_.end() && p->second == Pend::Queued;
    std::shared_ptr<Container> c = mine && !cancelled && !closing_ ? wc.lock() : nullptr;
    if (!c) {  // dropped, the file was closed, or a reader took the block over
        if (mine) pending_.erase(p), ++st_.prefetch_dropped;
        --outstanding_;
        cv_.notify_all();
        return;
    }
    p->second = Pend::InFlight;
    std::vector<uint8_t> buf(c->h.block_len(i));
    DecodeCtx* dc = take_ctx();
    g.unlock();
    bool raw = false;
    const std::string why = decode_block(*c, i, buf.data(), *dc, raw);
    g.lock();
    give_ctx(dc);
    pending_.erase(key);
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
    if (e == VfsError::Ok) sizes_.erase(path), path_ids_.erase(path), live_.erase(path);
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
        for (const auto* p : {&from, &to}) sizes_.erase(*p), path_ids_.erase(*p), live_.erase(*p);
    }
    return e;
}

}  // namespace ngb::kshim
