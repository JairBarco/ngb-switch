// SPDX-License-Identifier: GPL-3.0-or-later
// ZpackVfs: a read-through IVfs decorator that serves zpack containers (ADR 0020, format in
// docs/adr/0020-install-size.md "Container format (version 1)", writer tools/ngbtool/zpack.py) as their original
// bytes. It sits between the kernel file layer (file_io.cpp) and the host backend:
//
//     Kernel (NtReadFile ...) -> ZpackVfs -> backend IVfs (MemVfs in tests, the POSIX/libnx backend on the console)
//
// Files under one of `prefixes` (the read-only game tree) are sniffed on open/stat: a file that starts with the
// magic "NGBZ" is a container and must validate (header CRC, table CRC, every entry inside the file) or the call
// fails with VfsError::Io and a Diag error; everything else passes through unchanged. Reads decode only the 128 KiB
// blocks they touch, through a small shared LRU cache; a block whose stored bytes are short, whose zstd frame does
// not decode to exactly the block size, or whose CRC-32 differs, fails the read with VfsError::Io. Nothing is ever
// read past the end of the container or written past the caller's buffer. Containers are read-only.
//
// Decoder: libzstd (BSD-3-Clause), from devkitPro's switch-libzstd portlib on the console and the host's libzstd in
// tests (docs/ATTRIBUTION.md). Thread-safe: one mutex around the decorator's state.
#pragma once
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "diag.hpp"
#include "vfs.hpp"

namespace ngb::kshim {

namespace zpack {
constexpr uint32_t kHeaderSize = 96;
constexpr uint32_t kEntrySize = 16;
constexpr uint16_t kVersion = 1;
constexpr uint8_t kCodecZstd = 1;
constexpr uint8_t kMinShift = 12, kMaxShift = 24;
constexpr uint32_t kRawFlag = 0x80000000u;

uint32_t crc32(const void* data, size_t len, uint32_t crc = 0);  // IEEE 802.3 / zlib CRC-32

struct Entry {
    uint64_t offset;
    uint32_t stored;  // length in the container
    bool raw;
    uint32_t crc;     // of the decoded block
};

struct Header {
    uint8_t shift = 17;
    uint64_t size = 0;      // original size
    uint64_t data_off = 0;
    uint8_t sha256[32] = {};
    std::vector<Entry> table;
    uint32_t block_size() const { return 1u << shift; }
    uint32_t block_len(size_t i) const;  // the last block may be short
};

// Validate a header + table read from a container of `container_size` bytes. `head` holds kHeaderSize bytes,
// `table` the bytes that follow (at least block_count * kEntrySize). Returns an empty string or the reason.
std::string parse(const uint8_t* head, const uint8_t* table, size_t table_len, uint64_t container_size, Header& out);
// Block count a header claims (0 if the header is too short); used to size the table read.
uint32_t block_count(const uint8_t* head, size_t head_len);
}  // namespace zpack

struct ZpackStats {
    uint64_t opens = 0;           // containers opened
    uint64_t blocks_decoded = 0;  // zstd blocks decoded (cached or direct)
    uint64_t raw_blocks = 0;      // raw blocks copied
    uint64_t cache_hits = 0;
    uint64_t direct = 0;          // blocks decoded straight into the caller's buffer (fully covered by the read)
    uint64_t bytes_out = 0;
    uint64_t errors = 0;
};

class ZpackVfs final : public IVfs {
public:
    // `inner` must outlive this object. `prefixes` are host-path prefixes ("sd/game") whose files are sniffed;
    // `cache_blocks` decoded blocks are kept (8 x 128 KiB = 1 MiB by default). `diag` may be null.
    ZpackVfs(IVfs& inner, std::vector<std::string> prefixes, size_t cache_blocks = 8, Diag* diag = nullptr);
    ~ZpackVfs() override;

    ZpackStats stats() const;
    bool is_container_fd(Fd fd) const;

    VfsError stat(const std::string& path, VfsStat& out) override;
    VfsError open(const std::string& path, bool write, bool create, bool truncate, Fd& fd) override;
    VfsError close(Fd fd) override;
    VfsError read(Fd fd, uint64_t off, void* dst, uint32_t len, uint32_t& got) override;
    VfsError write(Fd fd, uint64_t off, const void* src, uint32_t len, uint32_t& put) override;
    VfsError size(Fd fd, uint64_t& out) override;
    VfsError truncate(Fd fd, uint64_t size) override;
    VfsError flush(Fd fd) override;
    VfsError mkdir(const std::string& path) override;
    VfsError remove(const std::string& path) override;
    VfsError rename(const std::string& from, const std::string& to) override;
    VfsError list_dir(const std::string& path, std::vector<VfsEntry>& out) override;
    uint64_t free_bytes(const std::string& path) override { return inner_.free_bytes(path); }
    uint64_t total_bytes(const std::string& path) override { return inner_.total_bytes(path); }

private:
    struct Container {
        std::string path;
        uint64_t id = 0;  // stable per path (path_ids_), so cached blocks survive a close and reopen
        zpack::Header h;
    };
    struct Open {
        std::shared_ptr<Container> c;  // null: pass-through
    };
    struct CacheKey {
        uint64_t id;
        uint32_t block;
        bool operator==(const CacheKey& o) const { return id == o.id && block == o.block; }
    };
    struct KeyHash {
        size_t operator()(const CacheKey& k) const {
            return static_cast<size_t>((k.id * 0x9E3779B97F4A7C15ull) ^ k.block);
        }
    };
    struct Slot {
        CacheKey key;
        std::vector<uint8_t> data;
    };

    bool sniffed(const std::string& path) const;
    // Loads the container header of an open inner fd if the file is one; `c` stays null for plain files.
    VfsError load(const std::string& path, Fd inner_fd, std::shared_ptr<Container>& c);
    // Header-only probe for stat/list_dir: original size of a container, or `is_container` false.
    VfsError probe_size(const std::string& path, bool& is_container, uint64_t& size);
    VfsError decode_block(Fd fd, const Container& c, uint32_t i, uint8_t* dst);
    const std::vector<uint8_t>* cached(const Container& c, uint32_t i);
    VfsError fail(const std::string& path, const std::string& why);

    IVfs& inner_;
    std::vector<std::string> prefixes_;
    size_t cache_blocks_;
    Diag* diag_;
    mutable std::mutex mu_;
    std::map<Fd, Open> fds_;
    std::map<std::string, std::weak_ptr<Container>> live_;  // path -> shared header while open
    std::map<std::string, uint64_t> path_ids_;
    uint64_t next_id_ = 1;
    std::map<std::string, uint64_t> sizes_;                  // container path -> original size (stat cache)
    std::list<Slot> lru_;                                    // front = most recent
    std::unordered_map<CacheKey, std::list<Slot>::iterator, KeyHash> index_;
    std::vector<uint8_t> scratch_;                           // stored (compressed) bytes of one block
    void* dctx_ = nullptr;                                   // ZSTD_DCtx
    ZpackStats st_;
};

}  // namespace ngb::kshim
