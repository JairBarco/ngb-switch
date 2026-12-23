// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: shader / pipeline cache storage (RENDERER.md §7).
//
// Layout on the SD card (runtime only; cache contents are game-derived and are never committed or shipped):
//   sdmc:/switch/ngb-switch/cache/<epoch>/modules.bin    L1  ShaderKey -> SPIR-V / DKSH bytes      magic NGBM
//   sdmc:/switch/ngb-switch/cache/<epoch>/pipelines.bin  L2  VkPipelineCache blob (one record)      magic NGBP
//   sdmc:/switch/ngb-switch/cache/<epoch>/recipes.bin    L3  prewarm list (keys + rebuild state)    magic NGBR
// <epoch> = hex of SHA-256 over translator, IR, uber-shader and our versions, backend id, driver identity and
// the title hash. Any change starts a new directory; older ones are pruned after a successful prewarm.
//
// File: 32-byte header {magic[4], u16 version, u16 flags, u64 payload_bytes, u32 record_count, u32 crc32(payload),
// u64 reserved}, little-endian, then records {u64 key_lo, u64 key_hi, u32 len, bytes}. Records are written
// least-recently-used first, so the LRU order survives a restart without a per-record field.
#pragma once
#include "cache_fs.hpp"
#include "hash.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <list>
#include <string>
#include <unordered_map>
#include <vector>

namespace ngb::gfx {

constexpr const char* kSdCacheRoot = "sdmc:/switch/ngb-switch/cache";
constexpr std::uint16_t kCacheFileVersion = 1;
constexpr std::uint64_t kCacheReadCap = 256ull * 1024 * 1024;  // RENDERER.md §7.2
constexpr std::size_t kCacheHeaderBytes = 32;

struct DriverIdentity {
    std::uint32_t vendor_id = 0;
    std::uint32_t device_id = 0;
    std::uint32_t driver_version = 0;
    std::array<std::uint8_t, 16> pipeline_cache_uuid{};
    std::string driver_pin;  // e.g. NXVK/mesa-switch commit + NAK revision, or uam version for deko3d
};

struct CacheVersionInputs {
    std::string translator_version;
    std::string ir_version;
    std::string uber_version;
    std::string backend_id;  // "vk" or "dk"
    DriverIdentity driver;
    std::string ngb_version;
    std::string title_hash;  // hash of the player's XBE, computed at run time; never stored in the repo
};

std::string cache_epoch(const CacheVersionInputs& in);  // 64 hex chars
std::string epoch_dir(const std::string& root, const std::string& epoch);
// Versioned record key: hash(epoch || translated-state bytes).
Key128 versioned_key(const std::string& epoch, const void* state, std::size_t len);

enum class CacheKind : std::uint32_t { Modules, Pipelines, Recipes };
const char* magic_of(CacheKind k);  // "NGBM" / "NGBP" / "NGBR"
const char* file_name_of(CacheKind k);

struct LoadReport {
    enum class Status { Missing, Ok, Corrupt, VersionMismatch, TooLarge } status = Status::Missing;
    std::size_t records = 0;
    std::string detail;
    bool quarantined = false;  // a bad file was renamed to <file>.corrupt for diagnosis
    Recovery recovery = Recovery::Nothing;  // what recover_atomic() did before reading (power cut during a flush)
};
const char* to_string(LoadReport::Status s);

// Encode / decode one cache file (pure; exposed for tests and tools).
std::vector<std::uint8_t> encode_cache_file(CacheKind kind, const std::vector<std::pair<Key128, std::vector<std::uint8_t>>>& recs);
LoadReport decode_cache_file(CacheKind kind, const std::vector<std::uint8_t>& file,
                             std::vector<std::pair<Key128, std::vector<std::uint8_t>>>* out);

// Key -> bytes store with an LRU byte cap and atomic persistence. Owned by one thread (the cache-writer thread
// flushes a snapshot; the snapshot hand-off is the caller's job).
class BlobCache {
public:
    BlobCache(FileSystem& fs, std::string path, CacheKind kind, std::uint64_t byte_cap);
    LoadReport load();
    const std::vector<std::uint8_t>* find(const Key128& k);  // touches the entry (most recently used)
    const std::vector<std::uint8_t>* peek(const Key128& k) const;  // no LRU touch, no hit/miss count
    bool contains(const Key128& k) const { return map_.count(k) != 0; }
    // Inserts or replaces; evicts least-recently-used entries to stay under the cap. False if the entry alone is
    // larger than the cap.
    bool put(const Key128& k, std::vector<std::uint8_t> bytes);
    bool erase(const Key128& k);
    // Flush policy from RENDERER.md §7.2: every 64 new entries or 60 s.
    bool should_flush(double now_s) const;
    bool flush(double now_s = 0);
    std::vector<Key128> keys_lru_first() const;

    std::size_t size() const { return map_.size(); }
    std::uint64_t bytes() const { return bytes_; }
    std::uint64_t evictions() const { return evictions_; }
    std::uint64_t hits() const { return hits_; }
    std::uint64_t misses() const { return misses_; }
    bool dirty() const { return dirty_; }
    const std::string& path() const { return path_; }

private:
    struct Entry {
        std::vector<std::uint8_t> bytes;
        std::list<Key128>::iterator lru;
    };
    void evict_to(std::uint64_t cap);
    FileSystem& fs_;
    std::string path_;
    CacheKind kind_;
    std::uint64_t cap_;
    std::list<Key128> lru_;  // front = least recently used
    std::unordered_map<Key128, Entry, Key128Hash> map_;
    std::uint64_t bytes_ = 0, evictions_ = 0, hits_ = 0, misses_ = 0;
    std::size_t new_since_flush_ = 0;
    double last_flush_s_ = 0;
    bool dirty_ = false;
};

// ---- L2: VkPipelineCache blob -----------------------------------------------------------------------------
// Vulkan's own header (VkPipelineCacheHeaderVersionOne: u32 length, u32 version = 1, u32 vendorID, u32 deviceID,
// u8 uuid[16]) must match the running driver, as ngbrecomp-nx checks (RENDERER.md §7.2). If it does not, start
// empty; the driver may still refuse a matching blob, and then we also start empty.
bool vk_pipeline_cache_header_matches(const std::vector<std::uint8_t>& blob, const DriverIdentity& drv);
std::vector<std::uint8_t> make_vk_pipeline_cache_header(const DriverIdentity& drv);  // for tests and tools

// ---- L3: recipes and prewarm ---------------------------------------------------------------------------
struct Recipe {
    Key128 key;
    std::uint8_t kind = 0;  // 0 = shader module, 1 = pipeline
    std::uint32_t first_seen_frame = 0;
    std::uint32_t use_count = 0;
    std::vector<std::uint8_t> state;  // translated state needed to rebuild the object (game-derived: SD only)
};
std::vector<std::uint8_t> encode_recipe(const Recipe& r);
bool decode_recipe(const Key128& key, const std::vector<std::uint8_t>& bytes, Recipe* out);

class RecipeBook {
public:
    explicit RecipeBook(BlobCache& store) : store_(store) {}
    void note(const Key128& key, std::uint8_t kind, std::uint32_t frame, const std::vector<std::uint8_t>& state);
    // First-seen order (ties by key), the order the prewarm worker compiles in.
    std::vector<Recipe> prewarm_order() const;

private:
    BlobCache& store_;
};

// Runs on the low-priority worker. `compile` builds one object and returns how long it took in ms.
class Prewarmer {
public:
    using CompileFn = std::function<double(const Recipe&)>;
    Prewarmer(std::vector<Recipe> order, CompileFn compile, bool l2_warm);
    struct Step {
        std::size_t compiled = 0;
        bool finished = false;
        bool aborted_stale = false;
    };
    // Compiles until `budget_ms` of compile time is spent (at least one item).
    Step step(double budget_ms);
    double progress() const;
    bool aborted() const { return aborted_; }
    double average_ms() const { return done_ ? total_ms_ / done_ : 0; }

private:
    std::vector<Recipe> order_;
    CompileFn compile_;
    bool l2_warm_;
    std::size_t next_ = 0, done_ = 0;
    double total_ms_ = 0;
    bool aborted_ = false;
};
// Stale-blob guard (RENDERER.md §7.3, after nfsmw-nx): with a warm L2, 8 or more prewarmed objects averaging over
// 20 ms means the blob does not match the driver: stop warming and log it.
constexpr std::size_t kStaleGuardMinItems = 8;
constexpr double kStaleGuardAvgMs = 20.0;


// ---- Startup prewarm schedule (Q-02) ---------------------------------------------------------------------
// The recipes a title needed in earlier runs are rebuilt on the existing async worker at startup, most-used first,
// without ever blocking the guest or the presenter: each presented frame releases a bounded number of them to the
// worker (a count per frame, an estimated compile-time budget per frame, a cap on what is in flight), so the work
// resumes across frames; a total wall-clock cap and a recipe cap bound time and memory. Pure logic (no Vulkan).
// Boot-first prefix (PrewarmLimits::boot_first), measured: a fresh pipeline cache on the harness (card route: boot, menus,
// prologue and the chapter-1 card, to guest 175 s) asks for 6 distinct pipelines, and they are exactly the first 6 recipes
// of the shipped list's first-seen order (rc11b and rc11c lists, at 1x). Those are built first, whatever their use count.
constexpr std::size_t kPrewarmBootFirst = 6;
struct PrewarmLimits {
    std::size_t max_per_frame = 4;     // recipes released to the worker per frame
    double budget_ms = 12.0;           // estimated worker compile time released per frame (avg ms x count)
    std::size_t max_inflight = 8;      // recipes queued or compiling on the worker at once
    std::size_t max_recipes = 8192;    // recipes kept in memory for prewarm (the rest is dropped)
    // Wall clock since the first frame; after it the remaining recipes are dropped. 0 = no limit (rc7 default: every
    // recorded recipe is built; at ~200-300 ms a pipeline on the console 120 s dropped the tail of a long play).
    double max_total_ms = 0.0;
    // rc11c boot-first order: the recipes first seen before this many others (PrewarmItem::order < boot_first) go
    // first, in first-seen order, ahead of the most-used ones. Recipe lists are written in first-seen order, so these
    // are what boot, the menus, the prologue and the chapter-1 card draw, which a most-used-first order built last
    // (seen briefly, few uses). 0 = plain most-used-first.
    std::size_t boot_first = kPrewarmBootFirst;
};
struct PrewarmItem {
    std::vector<std::uint8_t> bytes;   // the recipe's request bytes (game-derived: runtime only)
    std::uint32_t uses = 0;            // draws that used it in earlier runs (accumulated)
    std::uint32_t order = 0;           // first-seen order, the tie break
    std::uint8_t samples = 0;          // rc10.1: build at this MSAA count (0: the renderer's count when released)
};
class PrewarmScheduler {
public:
    explicit PrewarmScheduler(PrewarmLimits l = PrewarmLimits()) : lim_(l) {}
    void set_limits(const PrewarmLimits& l) { lim_ = l; }
    const PrewarmLimits& limits() const { return lim_; }
    // Adds recipes (the boot-first prefix in first-seen order, then most used first, then first seen); the unreleased
    // ones stay sorted. Returns how many were kept (the recipe cap drops the least used outside the prefix).
    std::size_t add(std::vector<PrewarmItem> items);
    // One frame. avg_ms: mean worker compile time so far (0 before any), inflight: recipes queued or compiling,
    // elapsed_ms: wall clock since the prewarm began. Returns the recipes to hand to the worker (at least one when
    // nothing is in flight, so progress is always made).
    std::vector<PrewarmItem> tick(double avg_ms, std::size_t inflight, double elapsed_ms);
    std::vector<PrewarmItem> release_all();   // install-time prebuild, tests: no per-frame bound
    std::size_t pending() const { return items_.size() - next_; }
    std::size_t dropped() const { return dropped_; }
    bool timed_out() const { return timed_out_; }
    bool done() const { return next_ >= items_.size(); }
private:
    PrewarmLimits lim_;
    std::vector<PrewarmItem> items_;   // [next_, end) unreleased, most used first
    std::size_t next_ = 0, dropped_ = 0;
    bool timed_out_ = false;
};

// Recipe record = request bytes + u32 use count (little endian). Old records (no count) read as 0 uses; a record of any
// other length is corrupt.
std::vector<std::uint8_t> recipe_with_uses(const std::vector<std::uint8_t>& req, std::uint32_t uses);
bool split_recipe_uses(const std::vector<std::uint8_t>& rec, std::size_t req_bytes, std::vector<std::uint8_t>* req,
                       std::uint32_t* uses);

// Removes every epoch directory under root except `keep` (after a successful prewarm). Returns dirs removed.
std::size_t prune_old_epochs(FileSystem& fs, const std::string& root, const std::string& keep);

}  // namespace ngb::gfx
