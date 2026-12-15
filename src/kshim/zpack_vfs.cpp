// SPDX-License-Identifier: GPL-3.0-or-later
// ZpackVfs: see zpack_vfs.hpp and docs/adr/0020-install-size.md ("Container format (version 1)").
#include "zpack_vfs.hpp"

#include <zstd.h>

#include <algorithm>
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

ZpackVfs::ZpackVfs(IVfs& inner, std::vector<std::string> prefixes, size_t cache_blocks, Diag* diag)
    : inner_(inner), prefixes_(std::move(prefixes)), cache_blocks_(cache_blocks), diag_(diag) {
    dctx_ = ZSTD_createDCtx();
}

ZpackVfs::~ZpackVfs() {
    for (auto& f : fds_) inner_.close(f.first);
    ZSTD_freeDCtx(static_cast<ZSTD_DCtx*>(dctx_));
}

ZpackStats ZpackVfs::stats() const {
    std::lock_guard<std::mutex> g(mu_);
    return st_;
}

bool ZpackVfs::is_container_fd(Fd fd) const {
    std::lock_guard<std::mutex> g(mu_);
    auto it = fds_.find(fd);
    return it != fds_.end() && it->second.c;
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
    if (diag_) diag_->error("zpack: " + path + ": " + why);
    return VfsError::Io;
}

VfsError ZpackVfs::load(const std::string& path, Fd ifd, std::shared_ptr<Container>& c) {
    c.reset();
    auto live = live_.find(path);
    if (live != live_.end()) {
        if ((c = live->second.lock())) return VfsError::Ok;
        live_.erase(live);
    }
    uint64_t csize = 0;
    if (inner_.size(ifd, csize) != VfsError::Ok) return fail(path, "cannot read the size");
    uint8_t head[zpack::kHeaderSize];
    uint32_t got = 0;
    const uint32_t want_head = static_cast<uint32_t>(std::min<uint64_t>(csize, zpack::kHeaderSize));
    VfsError e = inner_.read(ifd, 0, head, want_head, got);
    if (e != VfsError::Ok || got != want_head) return fail(path, "cannot read the header");
    if (got < 4 || std::memcmp(head, "NGBZ", 4) != 0) return VfsError::Ok;  // a plain file
    if (got < zpack::kHeaderSize) return fail(path, "truncated header");
    const uint64_t table_bytes = static_cast<uint64_t>(zpack::block_count(head, got)) * zpack::kEntrySize;
    if (table_bytes > csize - zpack::kHeaderSize) return fail(path, "truncated block table");
    std::vector<uint8_t> table(static_cast<size_t>(table_bytes));
    size_t done = 0;
    while (done < table.size()) {  // the table can exceed one read's 32-bit length only in theory; loop anyway
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(table.size() - done, 1u << 30));
        e = inner_.read(ifd, zpack::kHeaderSize + done, table.data() + done, n, got);
        if (e != VfsError::Ok || got != n) return fail(path, "cannot read the block table");
        done += n;
    }
    auto ct = std::make_shared<Container>();
    const std::string why = zpack::parse(head, table.data(), table.size(), csize, ct->h);
    if (!why.empty()) return fail(path, why);
    ct->path = path;
    auto id = path_ids_.find(path);
    if (id == path_ids_.end()) id = path_ids_.emplace(path, next_id_++).first;
    ct->id = id->second;
    sizes_[path] = ct->h.size;
    live_[path] = ct;
    c = std::move(ct);
    ++st_.opens;
    return VfsError::Ok;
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
    if (inner_.open(path, false, false, false, ifd) != VfsError::Ok) return VfsError::Ok;  // let the caller's own
    std::shared_ptr<Container> c;                                                          // call report it
    const VfsError e = load(path, ifd, c);
    inner_.close(ifd);
    if (e != VfsError::Ok) return e;
    if (c) {
        is_container = true;
        size = c->h.size;
    }
    return VfsError::Ok;
}

VfsError ZpackVfs::stat(const std::string& path, VfsStat& out) {
    const VfsError e = inner_.stat(path, out);
    if (e != VfsError::Ok || out.is_dir || !sniffed(path)) return e;
    std::lock_guard<std::mutex> g(mu_);
    bool is_c = false;
    uint64_t size = 0;
    const VfsError pe = probe_size(path, is_c, size);
    if (pe != VfsError::Ok) return pe;
    if (is_c) out.size = size, out.read_only = true;
    return VfsError::Ok;
}

VfsError ZpackVfs::list_dir(const std::string& path, std::vector<VfsEntry>& out) {
    const VfsError e = inner_.list_dir(path, out);
    if (e != VfsError::Ok) return e;
    std::lock_guard<std::mutex> g(mu_);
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
        const VfsError e = inner_.open(path, write, create, truncate, ifd);
        if (e == VfsError::Ok) fds_[ifd] = Open{}, fd = ifd;
        return e;
    }
    // Under a sniffed prefix: look before allowing a write, so a container is never opened for writing.
    Fd ifd = 0;
    VfsError e = inner_.open(path, false, false, false, ifd);
    if (e == VfsError::Ok) {
        std::shared_ptr<Container> c;
        e = load(path, ifd, c);
        if (e != VfsError::Ok) {
            inner_.close(ifd);
            return e;
        }
        if (c) {
            if (write || truncate) {
                inner_.close(ifd);
                return VfsError::ReadOnly;
            }
            fds_[ifd] = Open{c};
            fd = ifd;
            return VfsError::Ok;
        }
        if (!write && !truncate) {
            fds_[ifd] = Open{};
            fd = ifd;
            return VfsError::Ok;
        }
        inner_.close(ifd);
    } else if (!create) {
        return e;
    }
    e = inner_.open(path, write, create, truncate, ifd);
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
    std::lock_guard<std::mutex> g(mu_);
    auto it = fds_.find(fd);
    if (it == fds_.end()) return VfsError::BadHandle;
    fds_.erase(it);
    return inner_.close(fd);
}

const std::vector<uint8_t>* ZpackVfs::cached(const Container& c, uint32_t i) {
    auto it = index_.find(CacheKey{c.id, i});
    if (it == index_.end()) return nullptr;
    lru_.splice(lru_.begin(), lru_, it->second);
    return &it->second->data;
}

VfsError ZpackVfs::decode_block(Fd fd, const Container& c, uint32_t i, uint8_t* dst) {
    const zpack::Entry& e = c.h.table[i];
    const uint32_t want = c.h.block_len(i);
    uint8_t* src = dst;
    if (!e.raw) {
        if (scratch_.size() < e.stored) scratch_.resize(e.stored);
        src = scratch_.data();
    }
    uint32_t got = 0;
    const VfsError re = inner_.read(fd, e.offset, src, e.stored, got);
    if (re != VfsError::Ok || got != e.stored)
        return fail(c.path, "block " + std::to_string(i) + " is truncated (" + std::to_string(got) + " of " +
                                std::to_string(e.stored) + " bytes)");
    if (e.raw) {
        ++st_.raw_blocks;
    } else {
        const size_t n = ZSTD_decompressDCtx(static_cast<ZSTD_DCtx*>(dctx_), dst, want, src, e.stored);
        if (ZSTD_isError(n)) return fail(c.path, "block " + std::to_string(i) + ": zstd: " + ZSTD_getErrorName(n));
        if (n != want) return fail(c.path, "block " + std::to_string(i) + " decodes to the wrong size");
        ++st_.blocks_decoded;
    }
    if (zpack::crc32(dst, want) != e.crc) return fail(c.path, "block " + std::to_string(i) + " CRC-32 mismatch");
    return VfsError::Ok;
}

VfsError ZpackVfs::read(Fd fd, uint64_t off, void* dst, uint32_t len, uint32_t& got) {
    got = 0;
    std::unique_lock<std::mutex> g(mu_);
    auto it = fds_.find(fd);
    if (it == fds_.end()) return VfsError::BadHandle;
    if (!it->second.c) {
        g.unlock();
        return inner_.read(fd, off, dst, len, got);
    }
    const std::shared_ptr<Container> cp = it->second.c;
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
        if (const auto* hit = cached(c, i)) {
            ++st_.cache_hits;
            std::memcpy(out + (pos - off), hit->data() + in, n);
        } else if (in == 0 && n == blen) {
            // The read covers the whole block: decode straight into the caller's buffer, skip the cache.
            const VfsError e = decode_block(fd, c, i, out + (pos - off));
            if (e != VfsError::Ok) return got = 0, e;
            ++st_.direct;
        } else {
            std::vector<uint8_t> buf;
            if (cache_blocks_ && lru_.size() >= cache_blocks_) {  // recycle the least recent slot's storage
                buf.swap(lru_.back().data);
                index_.erase(lru_.back().key);
                lru_.pop_back();
            }
            buf.resize(blen);
            const VfsError e = decode_block(fd, c, i, buf.data());
            if (e != VfsError::Ok) return got = 0, e;
            std::memcpy(out + (pos - off), buf.data() + in, n);
            if (cache_blocks_) {
                lru_.push_front(Slot{CacheKey{c.id, i}, std::move(buf)});
                index_[CacheKey{c.id, i}] = lru_.begin();
            }
        }
        pos += n;
    }
    got = static_cast<uint32_t>(end - off);
    st_.bytes_out += got;
    return VfsError::Ok;
}

VfsError ZpackVfs::write(Fd fd, uint64_t off, const void* src, uint32_t len, uint32_t& put) {
    put = 0;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = fds_.find(fd);
        if (it == fds_.end()) return VfsError::BadHandle;
        if (it->second.c) return VfsError::ReadOnly;
    }
    return inner_.write(fd, off, src, len, put);
}

VfsError ZpackVfs::size(Fd fd, uint64_t& out) {
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = fds_.find(fd);
        if (it == fds_.end()) return VfsError::BadHandle;
        if (it->second.c) return out = it->second.c->h.size, VfsError::Ok;
    }
    return inner_.size(fd, out);
}

VfsError ZpackVfs::truncate(Fd fd, uint64_t size) {
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = fds_.find(fd);
        if (it == fds_.end()) return VfsError::BadHandle;
        if (it->second.c) return VfsError::ReadOnly;
    }
    return inner_.truncate(fd, size);
}

VfsError ZpackVfs::flush(Fd fd) {
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = fds_.find(fd);
        if (it == fds_.end()) return VfsError::BadHandle;
        if (it->second.c) return VfsError::Ok;
    }
    return inner_.flush(fd);
}

VfsError ZpackVfs::mkdir(const std::string& path) { return inner_.mkdir(path); }

VfsError ZpackVfs::remove(const std::string& path) {
    std::lock_guard<std::mutex> g(mu_);
    const VfsError e = inner_.remove(path);
    if (e == VfsError::Ok) sizes_.erase(path), path_ids_.erase(path), live_.erase(path);
    return e;
}

VfsError ZpackVfs::rename(const std::string& from, const std::string& to) {
    std::lock_guard<std::mutex> g(mu_);
    const VfsError e = inner_.rename(from, to);
    if (e == VfsError::Ok) {
        for (const auto* p : {&from, &to}) sizes_.erase(*p), path_ids_.erase(*p), live_.erase(*p);
    }
    return e;
}

}  // namespace ngb::kshim
