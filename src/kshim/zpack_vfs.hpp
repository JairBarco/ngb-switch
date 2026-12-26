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
// blocks they touch, through a shared decoded-block cache (io_prefetch.hpp: a general LRU tier for streamed blocks and
// a hot tier for small files); a block whose stored bytes are short, whose zstd frame does
// not decode to exactly the block size, or whose CRC-32 differs, fails the read with VfsError::Io. Nothing is ever
// read past the end of the container or written past the caller's buffer. Containers are read-only.
//
// Version 2 (ADR 0034, docs/adr/0034-zpack-v2-reference-blocks.md): a block may be stored as a zstd frame coded against
// a block of another container (or of its own), or be an exact duplicate of one. The container names the other
// containers by path relative to the game root (its "base table"); they are resolved through the same inner IVfs, so
// the tree layout and an NGBA archive behave alike. v1 containers read exactly as before.
//
// Decoder: libzstd (BSD-3-Clause), from devkitPro's switch-libzstd portlib on the console and the host's libzstd in
// tests (docs/ATTRIBUTION.md). Thread-safe: one mutex around the decorator's state, another around every call into the
// backend; decodes run outside both, so the guest thread and the I/O worker decode in parallel, and a reader that
// finds its block already being decoded waits for that decode instead of starting a second one.
// Read-ahead (ADR 0030 (m), docs/architecture/IO_PREFETCH.md): with an IoWorker set, a sequential read pattern on a
// handle queues the next blocks on the worker, and a recorded prefetch list (set_pattern) queues what the user's own
// earlier run read next. Read-ahead only fills the cache: the bytes a read returns never depend on it.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "diag.hpp"
#include "io_prefetch.hpp"
#include "io_request.hpp"
#include "vfs.hpp"

namespace ngb::kshim {

namespace zpack {
constexpr uint32_t kHeaderSize = 96;
constexpr uint32_t kEntrySize = 16;     // v1 table entry
constexpr uint32_t kEntrySize2 = 24;    // v2 table entry
constexpr uint16_t kVersion = 1;
constexpr uint16_t kVersion2 = 2;
constexpr uint16_t kSelfSlot = 0xFFFF;  // v2: the base is this container
constexpr uint8_t kKindRaw = 0, kKindZstd = 1, kKindRef = 2, kKindDup = 3;
constexpr uint8_t kCodecZstd = 1;
constexpr uint8_t kMinShift = 12, kMaxShift = 24;
constexpr uint32_t kRawFlag = 0x80000000u;

uint32_t crc32(const void* data, size_t len, uint32_t crc = 0);  // IEEE 802.3 / zlib CRC-32

struct Entry {
    uint64_t offset;
    uint32_t stored;  // length in the container (0 for a duplicate)
    bool raw;         // kind 0
    uint32_t crc;     // of the decoded block
    uint8_t kind = 0;         // 0 raw, 1 zstd, 2 zstd against a base block (prefix), 3 duplicate of a base block
    uint16_t slot = 0;        // kinds 2, 3: index into Header::bases, or kSelfSlot
    uint32_t base_block = 0;  // kinds 2, 3: block index in the base
};

struct BaseRef {
    std::string path;  // below the game root, '/'-separated
    uint64_t size = 0;
    uint8_t sha256[32] = {};
    uint8_t shift = 17;
};

struct Header {
    uint16_t version = 1;
    uint8_t shift = 17;
    uint64_t size = 0;      // original size
    uint64_t data_off = 0;
    uint8_t sha256[32] = {};
    std::vector<Entry> table;
    std::vector<BaseRef> bases;
    uint32_t block_size() const { return 1u << shift; }
    uint32_t block_len(size_t i) const;  // the last block may be short
};

// Validate a header + table read from a container of `container_size` bytes. `head` holds kHeaderSize bytes,
// `table` the bytes that follow (at least table_extent(head): the block table, and for v2 the base table).
// Returns an empty string or the reason.
std::string parse(const uint8_t* head, const uint8_t* table, size_t table_len, uint64_t container_size, Header& out);
// Block count a header claims (0 if the header is too short); used to size the table read.
uint32_t block_count(const uint8_t* head, size_t head_len);
// Bytes that follow the header and must be read before parse: block table plus (v2) base table; 0 if unknown.
uint64_t table_extent(const uint8_t* head, size_t head_len);
}  // namespace zpack

struct ZpackStats {
    uint64_t opens = 0;           // containers opened
    uint64_t blocks_decoded = 0;  // zstd blocks decoded (cached, direct or prefetched)
    uint64_t raw_blocks = 0;      // raw blocks copied
    uint64_t cache_hits = 0;      // block lookups served from the decoded-block cache
    uint64_t cache_misses = 0;    // block lookups that found nothing (decoded by the reader, or waited for)
    uint64_t direct = 0;          // blocks decoded straight into the caller's buffer (fully covered by the read)
    uint64_t demand_decodes = 0;  // blocks a reader decoded itself (miss, nothing in flight)
    uint64_t prefetch_queued = 0, prefetch_decodes = 0, prefetch_dropped = 0;  // read-ahead work on the I/O worker
    uint64_t prefetch_used = 0, prefetch_wasted = 0;  // prefetched blocks later hit / evicted unused
    uint64_t inflight_waits = 0;  // a reader found its block being decoded by another thread and waited for it
    uint64_t inflight_wait_ns = 0;
    uint64_t pattern_hits = 0;    // demand reads found in the recorded prefetch list
    // Scene prefetch (rc11 P3; lists with "#scene" segments): scene switches, blocks asked for by the active scene,
    // and queued scene blocks dropped because the scene changed before the worker reached them.
    uint64_t scene_switches = 0, scene_queued = 0, scene_cancelled = 0;
    uint64_t evictions = 0;
    uint64_t bytes_out = 0;
    uint64_t errors = 0;
    // zpack v2 (ADR 0034)
    uint64_t ref_decodes = 0;       // reference blocks (kind 2) decoded
    uint64_t ref_base_decodes = 0;  // base blocks decoded for a reference or duplicate
    uint64_t ref_base_hits = 0;     // base block found in the decoded-block cache
    uint64_t dup_blocks = 0;        // duplicate blocks (kind 3) served
    uint64_t max_prefix_bytes = 0;  // largest base block used as a prefix
    // RC12 5.1 (zpack as a possible stall source): reads of containers and the bytes they asked for, against the
    // stored bytes physically read from the backend and the bytes decoded (demand, read-ahead and base blocks alike),
    // the host time inside zstd, and the host time readers spent in read() (blocked on the request; the worst one too).
    uint64_t reads = 0, bytes_requested = 0, bytes_physical = 0, bytes_decoded = 0;
    uint64_t decode_ns = 0, read_ns = 0, max_read_ns = 0;
    // RC13 open cost: container headers read from the backend (header + block table + parse, on open, stat probe or
    // base resolve) and their host time; opens and probes served by a container that was still live (no header read).
    uint64_t header_reads = 0, header_ns = 0, live_hits = 0;
    uint64_t kept = 0;  // containers held by the keep cache now (ZpackOptions::keep_headers)
    uint64_t keep_drops = 0;  // keep cache emptied because a backend open failed (out of handles), then retried
    uint64_t warm_requests = 0;  // warm() calls queued (open-sequence prefetch)
    // RC12 5.2 request table (ZpackOptions::request_states): its counters, when on.
    bool req_on = false;
    io::ReqStats req;
};

// Read-ahead and cache configuration (docs/architecture/IO_PREFETCH.md). The defaults fit the memory budget of
// RENDERER.md section 11 with room to spare: 16 MiB of streamed blocks plus 4 MiB for small files.
struct ZpackOptions {
    size_t cache_bytes = 16u << 20;      // general tier (streamed blocks)
    size_t hot_bytes = 4u << 20;         // hot tier: blocks of small files
    uint64_t hot_file_max = 256u << 10;  // a container whose original size is at most this is a "small file"
    uint32_t readahead_base = 4;         // sequential read-ahead window in blocks (0 = off), doubling per
    uint32_t readahead_max = 16;         // sequential read up to this many
    size_t pattern_lookahead = 16;       // recorded-list pairs queued ahead of a matching demand read
    // Scene prefetch (rc11 P3, docs/architecture/IO_PREFETCH.md): with a list split into "#scene" segments, on top of
    // the plain lookahead, the active scene's pairs are queued up to `scene_window` ahead of the guest (bounded memory: at most half the general tier
    // at 128 KiB blocks), never into the next segment; a scene change drops the old scene's queued blocks. 0 = the
    // plain `pattern_lookahead` behaviour even on a segmented list.
    size_t scene_window = 64;
    size_t scene_min_pairs = 8;          // shorter segments (a stream that started alone) never switch the scene
    size_t scene_head = 4;               // a read of a segment's first pairs switches to it even when cached
    uint32_t scene_gap_ms = 1000;        // learner: a first-touch read after this long without one starts a segment
                                         // (0 = no marks written)
    uint32_t slow_block_us = 0;          // harness A/B only: host sleep per block read from the backend (slow card)
    size_t pinned_containers = 16;       // containers kept open for list prefetches of files the guest has not opened
    size_t base_containers = 16;         // v2: base containers kept open while their referrers stream (ADR 0034 3.1)
    bool cache_ref_bases = false;        // v2: keep the base blocks a reference decoded in the cache (ADR 0034 3.4)
    // RC13 open cost (NGB_IO_HDR_KEEP): the most recent `keep_headers` containers stay open after their last close
    // (header, block table and their own backend fd), including those a folder listing probed, so reopening one is a
    // live hit: no header or table read, no second backend open. The bytes served never depend on it. 0 = off.
    size_t keep_headers = 0;
    // RC12 5.2 (NGB_IO_REQ=1, off by default): every read-ahead and demand block goes through an io::RequestTable
    // (io_request.hpp): coalesced, demand over speculative, speculative work bounded by req_cfg (a refused block is
    // simply not read ahead), scene changes drop queued speculative blocks, and each block's states are counted.
    bool request_states = false;
    io::ReqTableConfig req_cfg;
};

class IoWorker;

class ZpackVfs final : public IVfs {
public:
    // `inner` must outlive this object. `prefixes` are host-path prefixes ("sd/game") whose files are sniffed.
    // This form keeps `cache_blocks` decoded blocks (8 x 128 KiB = 1 MiB by default), no hot tier and no read-ahead:
    // the behaviour before ADR 0030 (m). `diag` may be null.
    ZpackVfs(IVfs& inner, std::vector<std::string> prefixes, size_t cache_blocks = 8, Diag* diag = nullptr);
    ZpackVfs(IVfs& inner, std::vector<std::string> prefixes, const ZpackOptions& opt, Diag* diag = nullptr);
    ~ZpackVfs() override;

    ZpackStats stats() const;
    // Resizes the decoded-block cache tiers at run time (the memory-budget owner's knob, RENDERER.md section 11):
    // a smaller budget evicts the least recent blocks at once. Any thread. 0 disables a tier.
    void set_cache_budget(size_t general_bytes, size_t hot_bytes);
    size_t cache_budget(int tier) const;
    bool is_container_fd(Fd fd) const;
    // Read-ahead runs on `w` (null = none). Must be set before reads start; `w` must outlive this object or be
    // stopped first (queued read-ahead is then dropped).
    void set_worker(IoWorker* w) { worker_ = w; }
    // The recorded prefetch list; paths in it are relative to `base` (the game folder's host path, "sd/game").
    void set_pattern(io::PatternList list, const std::string& base);
    // Prefetch-list learner: the first-touch order of (file, block) pairs this run's demand reads made is kept in memory and
    // written to `path` (atomically, on the I/O worker) while the game runs and at exit, so the next run's list exists
    // without any tool. Replaces the file only when this run saw more pairs than the loaded list. Game-derived, local:
    // the caller refuses paths inside a git checkout. Empty path = off.
    void set_learn_path(const std::string& path, const std::string& base);
    // Periodic (cheap; call per read): schedules a write when 20 s passed and at least 64 new pairs arrived. final = write
    // now on the calling thread if anything new was seen (exit).
    void learn_tick(bool final);
    size_t recorded_pairs() const;
    // Errors met on the I/O worker are queued and reported here, on a thread that may use the Diag.
    void flush_diag();
    const ZpackOptions& options() const { return opt_; }
    // Warms a container the guest has not opened yet (RC13 open-sequence prefetch, NGB_IO_PREFETCH): on the I/O worker,
    // its header is read and the container kept like a list prefetch target, and its first `first_blocks` blocks are
    // queued for read-ahead. Only fills caches: the bytes a read returns never depend on it. No-op without a worker,
    // or for a path outside the sniffed prefixes. Never waits for I/O.
    void warm(const std::string& host_path, uint32_t first_blocks = 1);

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
    VfsError list_names(const std::string& path, std::vector<std::string>& out) override;  // no container probe
    // Outside the sniffed prefixes: forwarded with the hint; inside: open() (the container sniff needs its own open).
    VfsError open_known(const std::string& path, bool write, bool create, bool truncate, const VfsStat& known, Fd& fd) override;
    uint64_t free_bytes(const std::string& path) override;
    uint64_t total_bytes(const std::string& path) override;

private:
    struct Container {
        ZpackVfs* owner = nullptr;
        std::string path;
        uint64_t id = 0;  // stable per path (path_ids_), so cached blocks survive a close and reopen
        zpack::Header h;
        bool hot = false;  // small file: its blocks go to the hot tier
        Fd fd = 0;         // own inner fd for decodes (any thread); closed with the container
        std::string game_root;  // the sniffed prefix the path matched: a base path is game_root + "/" + row.path
        mutable std::vector<std::weak_ptr<Container>> base_slots;  // v2: resolved bases (mu_)
        ~Container();
    };
    struct Open {
        std::shared_ptr<Container> c;  // null: pass-through
        io::SeqDetector seq;
    };
    struct DecodeCtx {
        void* dctx = nullptr;  // ZSTD_DCtx
        std::vector<uint8_t> scratch;
        std::vector<uint8_t> prefix;  // v2: the decoded base block (one block, never more: span 1)
    };
    enum class Pend : uint8_t { Queued, InFlight };

    bool sniffed(const std::string& path) const;
    // Loads the container header of an open inner fd if the file is one; `c` stays null for plain files.
    VfsError load(const std::string& path, Fd inner_fd, std::shared_ptr<Container>& c);
    std::string read_header(Fd inner_fd, bool& is_container, zpack::Header& h);  // I/O only, no mu_ needed
    VfsError adopt(const std::string& path, zpack::Header&& h, std::shared_ptr<Container>& c);  // mu_ held
    // Header-only probe for stat/list_dir: original size of a container, or `is_container` false.
    VfsError probe_size(const std::string& path, bool& is_container, uint64_t& size);
    // Decodes block i of c into dst (no lock held). Returns "" or the reason; `raw` tells which counter to bump.
    std::string decode_block(const Container& c, uint32_t i, uint8_t* dst, DecodeCtx& dc, bool& raw);
    // Kinds 0 and 1: the stored bytes of block i, decoded on their own and CRC-checked.
    std::string decode_plain(const Container& c, uint32_t i, uint8_t* dst, DecodeCtx& dc, bool& raw);
    // v2: the container a base slot names (resolved on first use, mu_ not held on entry), or the reason.
    std::string resolve_base(const Container& c, uint16_t slot, std::shared_ptr<Container>& out);
    // v2: decoded base block `blk` of `b` into `into` (null: dc.prefix): cache hit, wait for an in-flight decode, or decode.
    std::string base_block(const Container& b, uint32_t blk, DecodeCtx& dc, uint8_t* into);
    DecodeCtx* take_ctx();
    void give_ctx(DecodeCtx* d);
    VfsError fail(const std::string& path, const std::string& why);
    void close_inner(Fd fd);
    // Read-ahead (mu_ held): queue one block on the worker unless cached, queued or in flight.
    // `gen` != 0: a scene prefetch of scene generation `gen`, dropped if the scene changed before the worker got to it.
    void queue_block(const std::shared_ptr<Container>& c, uint32_t i, uint64_t gen = 0);
    void queue_path(const std::string& rel, std::vector<uint32_t> blocks, uint64_t gen = 0);
    void queue_host_path(const std::string& path, std::vector<uint32_t> blocks, uint64_t gen);  // mu_ held
    void queue_items(const std::shared_ptr<Container>& c, const std::string& rel, const std::vector<io::PatternList::Item>& next,
                     uint64_t gen);
    void prefetch_task(const std::weak_ptr<Container>& wc, uint64_t id, uint32_t i, uint64_t gen, bool cancelled);
    void after_read(Fd fd, const std::shared_ptr<Container>& c, uint64_t off, uint64_t end, bool missed);

    IVfs& inner_;
    std::vector<std::string> prefixes_;
    ZpackOptions opt_;
    Diag* diag_;
    IoWorker* worker_ = nullptr;
    mutable std::mutex mu_;   // all state below; taken before inner_mu_, never after it
    std::mutex inner_mu_;     // every call into inner_ (the host backends are not thread-safe)
    std::condition_variable cv_;  // pending_ changed or outstanding_ dropped
    std::map<Fd, Open> fds_;
    std::map<std::string, std::weak_ptr<Container>> live_;  // path -> shared header while open
    std::list<std::shared_ptr<Container>> bases_;           // v2: base containers kept open (LRU, front = newest)
    std::map<std::string, uint64_t> path_ids_;
    uint64_t next_id_ = 1;
    std::map<std::string, uint64_t> sizes_;                  // container path -> original size (stat cache)
    // Paths under a sniffed prefix whose first bytes were read once and are not a container (the game's plain files):
    // directory listings and name resolution probe every entry of a folder on every NtCreateFile, which on a "copy"
    // install meant opening and reading every file's header again each time (about 1 s on an M1 P-core in the first
    // second after the first flip, docs/perf/BOOT_TIME.md section 8). Dropped when the path is opened for writing,
    // removed or renamed through this layer.
    std::set<std::string> plain_;
    io::BlockCache cache_;
    std::unordered_map<io::BlockKey, Pend, io::BlockKeyHash> pending_;
    std::vector<DecodeCtx*> ctx_pool_;
    io::PatternList pattern_;
    std::string pattern_base_;
    bool have_pattern_ = false;
    bool scene_mode_ = false;  // the list has segments and opt_.scene_window != 0
    uint64_t scene_gen_ = 0;   // bumped on every scene switch
    std::string learn_path_;
    std::vector<std::pair<std::string, uint32_t>> recorded_;   // first-touch order of demand reads
    std::set<std::pair<std::string, uint32_t>> rec_seen_;
    std::vector<size_t> rec_scenes_;  // recorded_ positions that start a segment (a gap of opt_.scene_gap_ms before)
    std::chrono::steady_clock::time_point rec_last_new_{};
    size_t saved_pairs_ = 0;
    bool learn_busy_ = false;
    std::chrono::steady_clock::time_point learn_last_{};
    void write_learned(bool cancelled);
    std::deque<std::pair<std::string, std::shared_ptr<Container>>> pinned_;  // list prefetch targets kept open
    std::list<std::shared_ptr<Container>> kept_;  // opt_.keep_headers: recently adopted containers (front = newest)
    void keep(const std::shared_ptr<Container>& c);  // mu_ held
    // mu_ held, inner_mu_ not: inner_.open, and on VfsError::Io with containers kept, drop the keep cache and retry once.
    VfsError inner_open(const std::string& path, bool write, bool create, bool truncate, Fd& fd);
    void forget(const std::string& path);             // mu_ held: the path changed on the backend
    size_t outstanding_ = 0;  // worker tasks posted and not finished
    bool closing_ = false;
    std::vector<std::string> deferred_errors_;
    ZpackStats st_;
    // Updated outside mu_ (decodes run unlocked): folded into stats().
    std::atomic<uint64_t> phys_bytes_{0}, decoded_bytes_{0}, decode_ns_{0}, header_reads_{0}, header_ns_{0};
    std::unique_ptr<io::RequestTable> req_;  // opt_.request_states only
};

}  // namespace ngb::kshim
