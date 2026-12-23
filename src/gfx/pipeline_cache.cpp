// SPDX-License-Identifier: GPL-3.0-or-later
#include "pipeline_cache.hpp"

#include <algorithm>
#include <cstring>

namespace ngb::gfx {

namespace {
void put_u16(std::vector<std::uint8_t>& v, std::uint16_t x) {
    v.push_back(static_cast<std::uint8_t>(x));
    v.push_back(static_cast<std::uint8_t>(x >> 8));
}
void put_u32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<std::uint8_t>(x >> (8 * i)));
}
void put_u64(std::vector<std::uint8_t>& v, std::uint64_t x) {
    for (int i = 0; i < 8; ++i) v.push_back(static_cast<std::uint8_t>(x >> (8 * i)));
}
std::uint16_t get_u16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); }
std::uint32_t get_u32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}
std::uint64_t get_u64(const std::uint8_t* p) { return std::uint64_t(get_u32(p)) | (std::uint64_t(get_u32(p + 4)) << 32); }
}  // namespace

std::string cache_epoch(const CacheVersionInputs& in) {
    Sha256 h;
    h.field("ngb-switch cache epoch v1");
    h.field(in.translator_version);
    h.field(in.ir_version);
    h.field(in.uber_version);
    h.field(in.backend_id);
    h.field_u64(in.driver.vendor_id);
    h.field_u64(in.driver.device_id);
    h.field_u64(in.driver.driver_version);
    h.update(in.driver.pipeline_cache_uuid.data(), in.driver.pipeline_cache_uuid.size());
    h.field(in.driver.driver_pin);
    h.field(in.ngb_version);
    h.field(in.title_hash);
    Sha256Digest d = h.finish();
    return to_hex(d.data(), d.size());
}

std::string epoch_dir(const std::string& root, const std::string& epoch) { return join_path(root, epoch); }

Key128 versioned_key(const std::string& epoch, const void* state, std::size_t len) {
    Sha256 h;
    h.field(epoch);
    h.field_u64(len);
    h.update(state, len);
    Sha256Digest d = h.finish();
    Key128 k;
    for (int i = 0; i < 8; ++i) k.lo |= std::uint64_t(d[i]) << (8 * i);
    for (int i = 0; i < 8; ++i) k.hi |= std::uint64_t(d[8 + i]) << (8 * i);
    return k;
}

const char* magic_of(CacheKind k) {
    switch (k) {
        case CacheKind::Modules: return "NGBM";
        case CacheKind::Pipelines: return "NGBP";
        case CacheKind::Recipes: return "NGBR";
    }
    return "NGB?";
}

const char* file_name_of(CacheKind k) {
    switch (k) {
        case CacheKind::Modules: return "modules.bin";
        case CacheKind::Pipelines: return "pipelines.bin";
        case CacheKind::Recipes: return "recipes.bin";
    }
    return "unknown.bin";
}

const char* to_string(LoadReport::Status s) {
    switch (s) {
        case LoadReport::Status::Missing: return "missing";
        case LoadReport::Status::Ok: return "ok";
        case LoadReport::Status::Corrupt: return "corrupt";
        case LoadReport::Status::VersionMismatch: return "version-mismatch";
        case LoadReport::Status::TooLarge: return "too-large";
    }
    return "?";
}

std::vector<std::uint8_t> encode_cache_file(CacheKind kind,
                                            const std::vector<std::pair<Key128, std::vector<std::uint8_t>>>& recs) {
    std::vector<std::uint8_t> payload;
    for (const auto& r : recs) {
        put_u64(payload, r.first.lo);
        put_u64(payload, r.first.hi);
        put_u32(payload, static_cast<std::uint32_t>(r.second.size()));
        payload.insert(payload.end(), r.second.begin(), r.second.end());
    }
    std::vector<std::uint8_t> out;
    out.reserve(kCacheHeaderBytes + payload.size());
    const char* m = magic_of(kind);
    out.insert(out.end(), m, m + 4);
    put_u16(out, kCacheFileVersion);
    put_u16(out, 0);
    put_u64(out, payload.size());
    put_u32(out, static_cast<std::uint32_t>(recs.size()));
    put_u32(out, crc32(payload.data(), payload.size()));
    put_u64(out, 0);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

LoadReport decode_cache_file(CacheKind kind, const std::vector<std::uint8_t>& f,
                             std::vector<std::pair<Key128, std::vector<std::uint8_t>>>* out) {
    LoadReport rep;
    out->clear();
    auto corrupt = [&](const char* why) {
        rep.status = LoadReport::Status::Corrupt;
        rep.detail = why;
        out->clear();
        return rep;
    };
    if (f.size() < kCacheHeaderBytes) return corrupt("short header");
    if (std::memcmp(f.data(), magic_of(kind), 4) != 0) return corrupt("bad magic");
    if (get_u16(f.data() + 4) != kCacheFileVersion) {
        rep.status = LoadReport::Status::VersionMismatch;
        rep.detail = "file version " + std::to_string(get_u16(f.data() + 4));
        return rep;
    }
    const std::uint64_t payload_bytes = get_u64(f.data() + 8);
    const std::uint32_t count = get_u32(f.data() + 16);
    const std::uint32_t crc = get_u32(f.data() + 20);
    if (payload_bytes != f.size() - kCacheHeaderBytes) return corrupt("payload size mismatch");
    const std::uint8_t* p = f.data() + kCacheHeaderBytes;
    if (crc32(p, static_cast<std::size_t>(payload_bytes)) != crc) return corrupt("crc mismatch");
    std::size_t off = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (payload_bytes - off < 20) return corrupt("truncated record header");
        Key128 k{get_u64(p + off), get_u64(p + off + 8)};
        std::uint32_t len = get_u32(p + off + 16);
        off += 20;
        if (len > payload_bytes - off) return corrupt("record overruns payload");
        out->emplace_back(k, std::vector<std::uint8_t>(p + off, p + off + len));
        off += len;
    }
    if (off != payload_bytes) return corrupt("trailing bytes");
    rep.status = LoadReport::Status::Ok;
    rep.records = count;
    return rep;
}

// ---- BlobCache -------------------------------------------------------------------------------------------

BlobCache::BlobCache(FileSystem& fs, std::string path, CacheKind kind, std::uint64_t byte_cap)
    : fs_(fs), path_(std::move(path)), kind_(kind), cap_(byte_cap) {}

LoadReport BlobCache::load() {
    map_.clear();
    lru_.clear();
    bytes_ = 0;
    dirty_ = false;
    new_since_flush_ = 0;
    // Leftovers of a flush interrupted by a power cut: promote or restore, then read (cache_fs.hpp, write_file_atomic).
    const Recovery recovery = recover_atomic(fs_, path_);
    LoadReport rep;
    rep.recovery = recovery;
    const std::int64_t sz = fs_.file_size(path_);
    if (sz < 0) return rep;  // Missing
    std::vector<std::uint8_t> data;
    std::vector<std::pair<Key128, std::vector<std::uint8_t>>> recs;
    if (static_cast<std::uint64_t>(sz) > kCacheReadCap) {
        rep.status = LoadReport::Status::TooLarge;
        rep.detail = "over the read cap";
    } else if (!fs_.read_file(path_, &data, kCacheReadCap)) {
        rep.status = LoadReport::Status::Corrupt;
        rep.detail = "read failed";
    } else {
        rep = decode_cache_file(kind_, data, &recs);
        rep.recovery = recovery;
    }
    if (rep.status != LoadReport::Status::Ok) {
        // Keep one copy of the bad file for diagnosis, then start empty. A version mismatch is not damage.
        if (rep.status == LoadReport::Status::VersionMismatch) {
            fs_.remove(path_);
        } else {
            fs_.remove(path_ + ".corrupt");
            rep.quarantined = fs_.rename(path_, path_ + ".corrupt");
            if (!rep.quarantined) fs_.remove(path_);
        }
        return rep;
    }
    for (auto& r : recs) put(r.first, std::move(r.second));  // file order = LRU order
    dirty_ = false;
    new_since_flush_ = 0;
    rep.records = map_.size();
    return rep;
}

const std::vector<std::uint8_t>* BlobCache::find(const Key128& k) {
    auto it = map_.find(k);
    if (it == map_.end()) {
        ++misses_;
        return nullptr;
    }
    ++hits_;
    lru_.splice(lru_.end(), lru_, it->second.lru);
    return &it->second.bytes;
}

void BlobCache::evict_to(std::uint64_t cap) {
    while (bytes_ > cap && !lru_.empty()) {
        Key128 victim = lru_.front();
        auto it = map_.find(victim);
        bytes_ -= it->second.bytes.size();
        lru_.pop_front();
        map_.erase(it);
        ++evictions_;
        dirty_ = true;
    }
}

const std::vector<std::uint8_t>* BlobCache::peek(const Key128& k) const {
    auto it = map_.find(k);
    return it == map_.end() ? nullptr : &it->second.bytes;
}

bool BlobCache::put(const Key128& k, std::vector<std::uint8_t> bytes) {
    if (bytes.size() > cap_) return false;
    auto it = map_.find(k);
    if (it != map_.end()) {
        bytes_ -= it->second.bytes.size();
        lru_.erase(it->second.lru);
        map_.erase(it);
    } else {
        ++new_since_flush_;
    }
    evict_to(cap_ - bytes.size());
    lru_.push_back(k);
    bytes_ += bytes.size();
    map_.emplace(k, Entry{std::move(bytes), std::prev(lru_.end())});
    dirty_ = true;
    return true;
}

bool BlobCache::erase(const Key128& k) {
    auto it = map_.find(k);
    if (it == map_.end()) return false;
    bytes_ -= it->second.bytes.size();
    lru_.erase(it->second.lru);
    map_.erase(it);
    dirty_ = true;
    return true;
}

bool BlobCache::should_flush(double now_s) const {
    if (!dirty_) return false;
    return new_since_flush_ >= 64 || (now_s - last_flush_s_) >= 60.0;
}

std::vector<Key128> BlobCache::keys_lru_first() const { return std::vector<Key128>(lru_.begin(), lru_.end()); }

bool BlobCache::flush(double now_s) {
    std::vector<std::pair<Key128, std::vector<std::uint8_t>>> recs;
    recs.reserve(map_.size());
    for (const Key128& k : lru_) recs.emplace_back(k, map_.at(k).bytes);
    if (!write_file_atomic(fs_, path_, encode_cache_file(kind_, recs))) return false;
    dirty_ = false;
    new_since_flush_ = 0;
    last_flush_s_ = now_s;
    return true;
}

// ---- VkPipelineCache header ------------------------------------------------------------------------------

std::vector<std::uint8_t> make_vk_pipeline_cache_header(const DriverIdentity& drv) {
    std::vector<std::uint8_t> v;
    put_u32(v, 32);
    put_u32(v, 1);  // VK_PIPELINE_CACHE_HEADER_VERSION_ONE
    put_u32(v, drv.vendor_id);
    put_u32(v, drv.device_id);
    v.insert(v.end(), drv.pipeline_cache_uuid.begin(), drv.pipeline_cache_uuid.end());
    return v;
}

bool vk_pipeline_cache_header_matches(const std::vector<std::uint8_t>& b, const DriverIdentity& drv) {
    if (b.size() < 32) return false;
    const std::uint32_t len = get_u32(b.data());
    if (len < 32 || len > b.size()) return false;
    if (get_u32(b.data() + 4) != 1) return false;
    if (get_u32(b.data() + 8) != drv.vendor_id || get_u32(b.data() + 12) != drv.device_id) return false;
    return std::memcmp(b.data() + 16, drv.pipeline_cache_uuid.data(), 16) == 0;
}

// ---- Recipes / prewarm ---------------------------------------------------------------------------------

std::vector<std::uint8_t> encode_recipe(const Recipe& r) {
    std::vector<std::uint8_t> v;
    v.push_back(r.kind);
    put_u32(v, r.first_seen_frame);
    put_u32(v, r.use_count);
    v.insert(v.end(), r.state.begin(), r.state.end());
    return v;
}

bool decode_recipe(const Key128& key, const std::vector<std::uint8_t>& b, Recipe* out) {
    if (b.size() < 9) return false;
    out->key = key;
    out->kind = b[0];
    out->first_seen_frame = get_u32(b.data() + 1);
    out->use_count = get_u32(b.data() + 5);
    out->state.assign(b.begin() + 9, b.end());
    return true;
}

void RecipeBook::note(const Key128& key, std::uint8_t kind, std::uint32_t frame, const std::vector<std::uint8_t>& state) {
    Recipe r;
    if (const auto* existing = store_.find(key)) {
        if (decode_recipe(key, *existing, &r)) {
            ++r.use_count;
            store_.put(key, encode_recipe(r));
            return;
        }
    }
    r.key = key;
    r.kind = kind;
    r.first_seen_frame = frame;
    r.use_count = 1;
    r.state = state;
    store_.put(key, encode_recipe(r));
}

std::vector<Recipe> RecipeBook::prewarm_order() const {
    std::vector<Recipe> out;
    for (const Key128& k : store_.keys_lru_first()) {
        Recipe r;
        const auto* bytes = store_.peek(k);
        if (bytes && decode_recipe(k, *bytes, &r)) out.push_back(std::move(r));
    }
    std::sort(out.begin(), out.end(), [](const Recipe& a, const Recipe& b) {
        if (a.first_seen_frame != b.first_seen_frame) return a.first_seen_frame < b.first_seen_frame;
        return a.key < b.key;
    });
    return out;
}

Prewarmer::Prewarmer(std::vector<Recipe> order, CompileFn compile, bool l2_warm)
    : order_(std::move(order)), compile_(std::move(compile)), l2_warm_(l2_warm) {}

Prewarmer::Step Prewarmer::step(double budget_ms) {
    Step s;
    double spent = 0;
    while (!aborted_ && next_ < order_.size() && (s.compiled == 0 || spent < budget_ms)) {
        double ms = compile_(order_[next_]);
        ++next_;
        ++done_;
        ++s.compiled;
        spent += ms;
        total_ms_ += ms;
        if (l2_warm_ && done_ >= kStaleGuardMinItems && average_ms() > kStaleGuardAvgMs) aborted_ = true;
    }
    s.aborted_stale = aborted_;
    s.finished = aborted_ || next_ >= order_.size();
    return s;
}

double Prewarmer::progress() const {
    return order_.empty() ? 1.0 : static_cast<double>(next_) / static_cast<double>(order_.size());
}

std::size_t PrewarmScheduler::add(std::vector<PrewarmItem> items) {
    items_.erase(items_.begin(), items_.begin() + static_cast<std::ptrdiff_t>(next_));
    next_ = 0;
    const std::size_t before = items_.size();
    for (auto& i : items) items_.push_back(std::move(i));
    const std::size_t boot = lim_.boot_first;
    std::stable_sort(items_.begin(), items_.end(), [boot](const PrewarmItem& a, const PrewarmItem& b) {
        const bool ab = a.order < boot, bb = b.order < boot;
        if (ab != bb) return ab;              // the boot-first prefix before everything else
        if (ab) return a.order < b.order;     // inside it: first-seen order (the order the game will draw them)
        return a.uses != b.uses ? a.uses > b.uses : a.order < b.order;
    });
    if (items_.size() > lim_.max_recipes) {
        dropped_ += items_.size() - lim_.max_recipes;
        items_.resize(lim_.max_recipes);
    }
    return items_.size() > before ? items_.size() - before : 0;
}

std::vector<PrewarmItem> PrewarmScheduler::tick(double avg_ms, std::size_t inflight, double elapsed_ms) {
    std::vector<PrewarmItem> out;
    if (done()) return out;
    if (lim_.max_total_ms > 0 && elapsed_ms > lim_.max_total_ms) {
        dropped_ += pending();
        next_ = items_.size();
        timed_out_ = true;
        return out;
    }
    std::size_t slots = inflight >= lim_.max_inflight ? 0 : lim_.max_inflight - inflight;
    slots = std::min(slots, lim_.max_per_frame);
    if (inflight == 0 && slots == 0) slots = 1;
    double est = 0;
    while (slots-- > 0 && !done()) {
        if (!out.empty() && est + avg_ms > lim_.budget_ms) break;
        out.push_back(std::move(items_[next_++]));
        est += avg_ms;
    }
    return out;
}

std::vector<PrewarmItem> PrewarmScheduler::release_all() {
    std::vector<PrewarmItem> out;
    while (!done()) out.push_back(std::move(items_[next_++]));
    return out;
}

std::vector<std::uint8_t> recipe_with_uses(const std::vector<std::uint8_t>& req, std::uint32_t uses) {
    std::vector<std::uint8_t> b = req;
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(uses >> (8 * i)));
    return b;
}

bool split_recipe_uses(const std::vector<std::uint8_t>& rec, std::size_t req_bytes, std::vector<std::uint8_t>* req,
                       std::uint32_t* uses) {
    if (rec.size() == req_bytes) {
        *req = rec;
        *uses = 0;
        return true;
    }
    if (rec.size() != req_bytes + 4) return false;
    req->assign(rec.begin(), rec.begin() + static_cast<std::ptrdiff_t>(req_bytes));
    std::uint32_t u = 0;
    for (int i = 0; i < 4; ++i) u |= static_cast<std::uint32_t>(rec[req_bytes + static_cast<std::size_t>(i)]) << (8 * i);
    *uses = u;
    return true;
}

std::size_t prune_old_epochs(FileSystem& fs, const std::string& root, const std::string& keep) {
    std::size_t removed = 0;
    for (const std::string& name : fs.list_dir(root)) {
        if (name == keep) continue;
        // Only touch directories that look like an epoch (64 hex chars): never delete anything else on the SD.
        if (name.size() != 64 || name.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
        const std::string dir = join_path(root, name);
        for (const std::string& f : fs.list_dir(dir)) fs.remove(join_path(dir, f));
        if (fs.remove_dir(dir)) ++removed;
    }
    return removed;
}

}  // namespace ngb::gfx
