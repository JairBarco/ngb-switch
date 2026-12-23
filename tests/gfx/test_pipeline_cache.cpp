// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the shader/pipeline cache storage: hashing vectors, versioned keys, file format, LRU cap, atomic
// writes under simulated power loss, corruption recovery (including a mutation fuzz), the VkPipelineCache header
// check, recipes/prewarm with the stale-blob guard, and epoch pruning. All payloads are synthetic bytes.
#include "../../src/gfx/cache_fs.hpp"
#include "../../src/gfx/hash.hpp"
#include "../../src/gfx/pipeline_cache.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

using namespace ngb::gfx;

static std::vector<std::uint8_t> bytes_of(const std::string& s) { return {s.begin(), s.end()}; }
static std::vector<std::uint8_t> blob(std::size_t n, std::uint8_t seed) {
    std::vector<std::uint8_t> v(n);
    for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<std::uint8_t>(seed * 31 + i * 7);
    return v;
}
static Key128 K(std::uint64_t i) { return key128(&i, sizeof(i)); }

static CacheVersionInputs base_inputs() {
    CacheVersionInputs in;
    in.translator_version = "glsl-emit 0.1";
    in.ir_version = "ir 1";
    in.uber_version = "uber 1";
    in.backend_id = "vk";
    in.driver.vendor_id = 0x10de;
    in.driver.device_id = 0x1234;
    in.driver.driver_version = 7;
    for (int i = 0; i < 16; ++i) in.driver.pipeline_cache_uuid[i] = static_cast<std::uint8_t>(i);
    in.driver.driver_pin = "nxvk-c3abea1e";
    in.ngb_version = "0.0.1";
    in.title_hash = "synthetic-title";
    return in;
}

TEST(hash_known_vectors) {
    Sha256Digest d = sha256("abc", 3);
    CHECK(to_hex(d.data(), d.size()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    Sha256Digest e = sha256("", 0);
    CHECK(to_hex(e.data(), e.size()) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    std::string m(1000, 'a');
    Sha256 inc;
    for (int i = 0; i < 10; ++i) inc.update(m.data() + i * 100, 100);
    Sha256Digest a = inc.finish(), b = sha256(m.data(), m.size());
    CHECK(a == b);
    CHECK_EQ(crc32("123456789", 9), 0xCBF43926u);
    CHECK_EQ(fnv1a64("", 0), 0xcbf29ce484222325ull);
    CHECK_EQ(fnv1a64("a", 1), 0xaf63dc4c8601ec8cull);
}

TEST(epoch_changes_with_every_input) {
    const std::string base = cache_epoch(base_inputs());
    CHECK_EQ(base.size(), 64u);
    CHECK(base == cache_epoch(base_inputs()));
    auto differs = [&](void (*mut)(CacheVersionInputs&)) {
        CacheVersionInputs in = base_inputs();
        mut(in);
        return cache_epoch(in) != base;
    };
    CHECK(differs([](CacheVersionInputs& i) { i.translator_version += "x"; }));
    CHECK(differs([](CacheVersionInputs& i) { i.ir_version = "ir 2"; }));
    CHECK(differs([](CacheVersionInputs& i) { i.uber_version = "uber 2"; }));
    CHECK(differs([](CacheVersionInputs& i) { i.backend_id = "dk"; }));
    CHECK(differs([](CacheVersionInputs& i) { i.driver.vendor_id++; }));
    CHECK(differs([](CacheVersionInputs& i) { i.driver.device_id++; }));
    CHECK(differs([](CacheVersionInputs& i) { i.driver.driver_version++; }));
    CHECK(differs([](CacheVersionInputs& i) { i.driver.pipeline_cache_uuid[15] ^= 1; }));
    CHECK(differs([](CacheVersionInputs& i) { i.driver.driver_pin = "mesa-switch"; }));
    CHECK(differs([](CacheVersionInputs& i) { i.ngb_version = "0.0.2"; }));
    CHECK(differs([](CacheVersionInputs& i) { i.title_hash = "other"; }));
    // Field boundaries are unambiguous.
    CacheVersionInputs a = base_inputs(), b = base_inputs();
    a.translator_version = "ab";
    a.ir_version = "c";
    b.translator_version = "a";
    b.ir_version = "bc";
    CHECK(cache_epoch(a) != cache_epoch(b));
    CHECK(epoch_dir(kSdCacheRoot, base) == std::string("sdmc:/switch/ngb-switch/cache/") + base);
}

TEST(versioned_keys) {
    const char st[] = "translated-state";
    Key128 a = versioned_key("e1", st, sizeof(st));
    CHECK(a == versioned_key("e1", st, sizeof(st)));
    CHECK(a != versioned_key("e2", st, sizeof(st)));
    CHECK(a != versioned_key("e1", st, sizeof(st) - 1));
}

TEST(file_roundtrip_and_format) {
    std::vector<std::pair<Key128, std::vector<std::uint8_t>>> recs = {{K(1), blob(10, 1)}, {K(2), {}}, {K(3), blob(300, 3)}};
    auto f = encode_cache_file(CacheKind::Modules, recs);
    CHECK(std::memcmp(f.data(), "NGBM", 4) == 0);
    CHECK_EQ(f.size(), kCacheHeaderBytes + 3 * 20 + 310);
    std::vector<std::pair<Key128, std::vector<std::uint8_t>>> back;
    LoadReport r = decode_cache_file(CacheKind::Modules, f, &back);
    CHECK(r.status == LoadReport::Status::Ok);
    CHECK(back == recs);
    // Wrong kind = bad magic.
    CHECK(decode_cache_file(CacheKind::Recipes, f, &back).status == LoadReport::Status::Corrupt);
    // Version bump is reported separately.
    f[4] = 2;
    CHECK(decode_cache_file(CacheKind::Modules, f, &back).status == LoadReport::Status::VersionMismatch);
}

TEST(lru_cap_and_eviction_order) {
    MemFileSystem fs;
    BlobCache c(fs, "/c/modules.bin", CacheKind::Modules, 1000);
    for (int i = 0; i < 10; ++i) CHECK(c.put(K(i), blob(100, static_cast<std::uint8_t>(i))));
    CHECK_EQ(c.bytes(), 1000u);
    CHECK(c.find(K(0)) != nullptr);  // touch 0: now most recent
    CHECK(c.put(K(10), blob(100, 10)));
    CHECK(c.contains(K(0)));
    CHECK(!c.contains(K(1)));  // 1 was least recently used
    CHECK_EQ(c.evictions(), 1u);
    CHECK(c.put(K(11), blob(450, 11)));  // evicts 2..6
    CHECK(c.bytes() <= 1000u);
    CHECK(!c.contains(K(5)) && c.contains(K(7)));
    CHECK(!c.put(K(12), blob(1001, 12)));  // larger than the cap
    // Replace keeps a single entry and adjusts bytes.
    std::uint64_t before = c.bytes();
    CHECK(c.put(K(10), blob(50, 9)));
    CHECK_EQ(c.bytes(), before - 50);
    CHECK(c.find(K(999)) == nullptr);
    CHECK_EQ(c.misses(), 1u);
    // Property: random workload never exceeds the cap and bytes() equals the sum of entries.
    Rng rng(21);
    BlobCache p(fs, "/c/p.bin", CacheKind::Modules, 5000);
    for (int i = 0; i < 5000; ++i) {
        Key128 k = K(static_cast<std::uint64_t>(rng.range(0, 200)));
        if (rng.uniform() < 0.6) p.put(k, blob(static_cast<std::size_t>(rng.range(0, 900)), 1));
        else p.find(k);
        CHECK(p.bytes() <= 5000u);
    }
    std::uint64_t sum = 0;
    for (const Key128& k : p.keys_lru_first()) sum += p.peek(k)->size();
    CHECK_EQ(sum, p.bytes());
}

TEST(lru_order_survives_restart) {
    MemFileSystem fs;
    {
        BlobCache c(fs, "/c/m.bin", CacheKind::Modules, 1000);
        for (int i = 0; i < 5; ++i) c.put(K(i), blob(100, 1));
        c.find(K(0));
        CHECK(c.flush());
    }
    BlobCache d(fs, "/c/m.bin", CacheKind::Modules, 1000);
    LoadReport r = d.load();
    CHECK(r.status == LoadReport::Status::Ok);
    CHECK_EQ(r.records, 5u);
    auto order = d.keys_lru_first();
    CHECK(order.front() == K(1) && order.back() == K(0));
    CHECK(!d.dirty());
    // A smaller cap at load keeps the most recent entries.
    BlobCache small(fs, "/c/m.bin", CacheKind::Modules, 250);
    small.load();
    CHECK_EQ(small.size(), 2u);
    CHECK(small.contains(K(0)) && small.contains(K(4)));
}

TEST(flush_policy) {
    MemFileSystem fs;
    BlobCache c(fs, "/c/m.bin", CacheKind::Modules, 1 << 20);
    CHECK(!c.should_flush(0));
    for (int i = 0; i < 63; ++i) c.put(K(i), blob(8, 1));
    CHECK(!c.should_flush(1));
    c.put(K(63), blob(8, 1));
    CHECK(c.should_flush(1));
    CHECK(c.flush(1));
    CHECK(!c.should_flush(2));
    c.put(K(64), blob(8, 1));
    CHECK(!c.should_flush(30));
    CHECK(c.should_flush(61.5));
}

TEST(power_loss_keeps_previous_file) {
    MemFileSystem fs;
    BlobCache c(fs, "/c/m.bin", CacheKind::Modules, 1 << 20);
    c.put(K(1), blob(100, 1));
    CHECK(c.flush());
    const auto good = fs.files()["/c/m.bin"];
    c.put(K(2), blob(100, 2));
    fs.power_loss_on_next_write(57);  // dies in the middle of the tmp file
    CHECK(!c.flush());
    CHECK(fs.files()["/c/m.bin"] == good);
    CHECK(c.dirty());
    fs.fail_next_rename();
    CHECK(!c.flush());
    CHECK(fs.files()["/c/m.bin"] == good);
    CHECK(!fs.exists("/c/m.bin.tmp"));
    // Simulate a crash that left a tmp file behind: load ignores and removes it.
    fs.files()["/c/m.bin.tmp"] = blob(13, 9);
    BlobCache d(fs, "/c/m.bin", CacheKind::Modules, 1 << 20);
    CHECK(d.load().status == LoadReport::Status::Ok);
    CHECK_EQ(d.size(), 1u);
    CHECK(!fs.exists("/c/m.bin.tmp"));
}

TEST(flush_never_renames_over_an_existing_file) {
    // MemFileSystem refuses rename-over-existing, like the Switch SD devoptab may (review F6). Repeated flushes must
    // still update the file; before the fix every flush after the first failed silently.
    MemFileSystem fs;
    CHECK(fs.write_file("/a", blob(1, 1)) && fs.write_file("/b", blob(1, 2)));
    CHECK(!fs.rename("/a", "/b"));  // the double really models the stricter contract
    BlobCache c(fs, "/c/m.bin", CacheKind::Modules, 1 << 20);
    for (int i = 0; i < 5; ++i) {
        c.put(K(static_cast<std::uint64_t>(i)), blob(50, static_cast<std::uint8_t>(i)));
        CHECK(c.flush());
        BlobCache d(fs, "/c/m.bin", CacheKind::Modules, 1 << 20);
        CHECK(d.load().status == LoadReport::Status::Ok);
        CHECK_EQ(d.size(), static_cast<std::size_t>(i + 1));
    }
    CHECK(!fs.exists("/c/m.bin.tmp") && !fs.exists("/c/m.bin.bak"));
}

TEST(power_cut_at_every_step_of_a_flush_leaves_old_or_new) {
    // Cut the power after k mutating calls, for every k until a flush completes; the next load must see either the
    // previous file (1 record) or the new one (2 records), never an empty or corrupt cache.
    bool saw_old = false, saw_new = false, completed = false;
    for (std::size_t k = 0; k < 12 && !completed; ++k) {
        MemFileSystem fs;
        BlobCache c(fs, "/c/m.bin", CacheKind::Modules, 1 << 20);
        c.put(K(1), blob(100, 1));
        CHECK(c.flush());
        c.put(K(2), blob(100, 2));
        fs.power_cut_after(k);
        completed = c.flush() && !fs.powered_off();
        fs.restore_power();
        BlobCache d(fs, "/c/m.bin", CacheKind::Modules, 1 << 20);
        const LoadReport r = d.load();
        CHECK(r.status == LoadReport::Status::Ok);
        CHECK(d.size() == 1 || d.size() == 2);
        CHECK(d.peek(K(1)) != nullptr);
        saw_old |= d.size() == 1;
        saw_new |= d.size() == 2;
        CHECK(!fs.exists("/c/m.bin.tmp") && !fs.exists("/c/m.bin.bak"));  // recovery leaves a clean directory
    }
    CHECK(completed && saw_old && saw_new);
}

TEST(recover_atomic_states) {
    MemFileSystem fs;
    // Cut between "path -> bak" and "tmp -> path": the complete tmp is the newest version.
    fs.files()["/p.tmp"] = blob(3, 2);
    fs.files()["/p.bak"] = blob(3, 1);
    CHECK(recover_atomic(fs, "/p") == Recovery::PromotedTmp);
    CHECK(fs.files()["/p"] == blob(3, 2) && !fs.exists("/p.bak") && !fs.exists("/p.tmp"));
    // Only the backup survived.
    fs.files().clear();
    fs.files()["/p.bak"] = blob(3, 1);
    CHECK(recover_atomic(fs, "/p") == Recovery::RestoredBackup && fs.files()["/p"] == blob(3, 1));
    // Committed file plus leftovers.
    fs.files()["/p.tmp"] = blob(2, 9);
    fs.files()["/p.bak"] = blob(2, 8);
    CHECK(recover_atomic(fs, "/p") == Recovery::RemovedLeftovers && fs.files()["/p"] == blob(3, 1));
    CHECK(!fs.exists("/p.tmp") && !fs.exists("/p.bak"));
    // A first write that never committed.
    fs.files().clear();
    fs.files()["/p.tmp"] = blob(2, 9);
    CHECK(recover_atomic(fs, "/p") == Recovery::RemovedLeftovers && !fs.exists("/p"));
    CHECK(recover_atomic(fs, "/p") == Recovery::Nothing);
    // The BlobCache reports what it recovered.
    MemFileSystem fs2;
    BlobCache c(fs2, "/m.bin", CacheKind::Modules, 1 << 20);
    c.put(K(1), blob(10, 1));
    CHECK(c.flush());
    CHECK(fs2.rename("/m.bin", "/m.bin.bak"));
    BlobCache d(fs2, "/m.bin", CacheKind::Modules, 1 << 20);
    const LoadReport r = d.load();
    CHECK(r.status == LoadReport::Status::Ok && r.recovery == Recovery::RestoredBackup && d.size() == 1);
}

TEST(corruption_is_quarantined_and_cache_recovers) {
    MemFileSystem fs;
    BlobCache c(fs, "/c/m.bin", CacheKind::Modules, 1 << 20);
    for (int i = 0; i < 20; ++i) c.put(K(i), blob(64, static_cast<std::uint8_t>(i)));
    CHECK(c.flush());
    auto& f = fs.files()["/c/m.bin"];
    f[kCacheHeaderBytes + 100] ^= 0x40;  // payload bit flip
    BlobCache d(fs, "/c/m.bin", CacheKind::Modules, 1 << 20);
    LoadReport r = d.load();
    CHECK(r.status == LoadReport::Status::Corrupt);
    CHECK(r.quarantined);
    CHECK(fs.exists("/c/m.bin.corrupt") && !fs.exists("/c/m.bin"));
    CHECK_EQ(d.size(), 0u);
    d.put(K(1), blob(4, 1));
    CHECK(d.flush());
    BlobCache e(fs, "/c/m.bin", CacheKind::Modules, 1 << 20);
    CHECK(e.load().status == LoadReport::Status::Ok);
    // Truncation and absurd header sizes.
    auto good = fs.files()["/c/m.bin"];
    fs.files()["/c/m.bin"] = std::vector<std::uint8_t>(good.begin(), good.end() - 3);
    CHECK(BlobCache(fs, "/c/m.bin", CacheKind::Modules, 1 << 20).load().status == LoadReport::Status::Corrupt);
    auto huge = good;
    for (int i = 8; i < 16; ++i) huge[static_cast<std::size_t>(i)] = 0xff;
    fs.files()["/c/m.bin"] = huge;
    CHECK(BlobCache(fs, "/c/m.bin", CacheKind::Modules, 1 << 20).load().status == LoadReport::Status::Corrupt);
    fs.files()["/c/m.bin"] = bytes_of("NGB");
    CHECK(BlobCache(fs, "/c/m.bin", CacheKind::Modules, 1 << 20).load().status == LoadReport::Status::Corrupt);
    // Version mismatch: discarded, not quarantined.
    good[4] = 9;
    fs.files().erase("/c/m.bin.corrupt");
    fs.files()["/c/m.bin"] = good;
    LoadReport v = BlobCache(fs, "/c/m.bin", CacheKind::Modules, 1 << 20).load();
    CHECK(v.status == LoadReport::Status::VersionMismatch);
    CHECK(!fs.exists("/c/m.bin") && !fs.exists("/c/m.bin.corrupt"));
}

TEST(mutation_fuzz_never_accepts_damage_silently) {
    // Every single-byte mutation, truncation or extension of a valid file is either detected, or (when it only
    // touches the reserved/flags fields) decodes to exactly the original records. Runs under ASan/UBSan.
    std::vector<std::pair<Key128, std::vector<std::uint8_t>>> recs;
    for (int i = 0; i < 6; ++i) recs.emplace_back(K(i), blob(static_cast<std::size_t>(i * 9), static_cast<std::uint8_t>(i)));
    const auto good = encode_cache_file(CacheKind::Pipelines, recs);
    Rng rng(22);
    std::size_t detected = 0, benign = 0;
    for (int iter = 0; iter < 4000; ++iter) {
        auto f = good;
        int op = rng.range(0, 2);
        if (op == 0) {
            std::size_t at = static_cast<std::size_t>(rng.range(0, static_cast<int>(f.size()) - 1));
            f[at] = static_cast<std::uint8_t>(f[at] ^ (1 + rng.range(0, 254)));
        } else if (op == 1) {
            f.resize(static_cast<std::size_t>(rng.range(0, static_cast<int>(f.size()) - 1)));
        } else {
            for (int k = rng.range(1, 40); k > 0; --k) f.push_back(static_cast<std::uint8_t>(rng.next()));
        }
        std::vector<std::pair<Key128, std::vector<std::uint8_t>>> out;
        LoadReport r = decode_cache_file(CacheKind::Pipelines, f, &out);
        if (r.status == LoadReport::Status::Ok) {
            CHECK(out == recs);
            ++benign;
        } else {
            CHECK(out.empty());
            ++detected;
        }
    }
    CHECK(detected > 3500u);
    CHECK(benign > 0u);  // flags/reserved bytes are not covered by the CRC by design
}

TEST(posix_fs_roundtrip_in_temp_dir) {
    const char* tmpdir = std::getenv("TMPDIR");
    std::string tmpl = std::string(tmpdir && *tmpdir ? tmpdir : "/tmp") + "/ngbgfx-cache-XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    CHECK(mkdtemp(buf.data()) != nullptr);
    const std::string root(buf.data());
    PosixFileSystem fs;
    const std::string epoch = cache_epoch(base_inputs());
    const std::string dir = epoch_dir(root, epoch);
    CHECK(fs.make_dirs(dir));
    BlobCache c(fs, join_path(dir, file_name_of(CacheKind::Modules)), CacheKind::Modules, 1 << 20);
    CHECK(c.load().status == LoadReport::Status::Missing);
    c.put(K(7), blob(1000, 7));
    CHECK(c.flush());
    BlobCache d(fs, join_path(dir, file_name_of(CacheKind::Modules)), CacheKind::Modules, 1 << 20);
    CHECK(d.load().status == LoadReport::Status::Ok);
    CHECK(d.peek(K(7)) && *d.peek(K(7)) == blob(1000, 7));
    // Old epoch pruned, unrelated entries left alone.
    CacheVersionInputs old = base_inputs();
    old.ngb_version = "0.0.0";
    const std::string old_dir = epoch_dir(root, cache_epoch(old));
    CHECK(fs.make_dirs(old_dir));
    CHECK(fs.write_file(join_path(old_dir, "modules.bin"), blob(10, 1)));
    CHECK(fs.make_dirs(join_path(root, "keep-me")));
    CHECK_EQ(prune_old_epochs(fs, root, epoch), 1u);
    CHECK(!fs.exists(old_dir) && fs.exists(dir) && fs.exists(join_path(root, "keep-me")));
    // Cleanup.
    fs.remove(join_path(dir, "modules.bin"));
    fs.remove_dir(dir);
    fs.remove_dir(join_path(root, "keep-me"));
    CHECK(fs.remove_dir(root));
}

TEST(vk_pipeline_cache_header_check) {
    DriverIdentity d = base_inputs().driver;
    auto h = make_vk_pipeline_cache_header(d);
    h.push_back(0xAA);  // driver payload
    CHECK(vk_pipeline_cache_header_matches(h, d));
    DriverIdentity other = d;
    other.pipeline_cache_uuid[3] ^= 1;
    CHECK(!vk_pipeline_cache_header_matches(h, other));
    other = d;
    other.device_id++;
    CHECK(!vk_pipeline_cache_header_matches(h, other));
    auto bad = h;
    bad[4] = 2;
    CHECK(!vk_pipeline_cache_header_matches(bad, d));
    bad = h;
    bad[0] = 200;  // header length beyond the blob
    CHECK(!vk_pipeline_cache_header_matches(bad, d));
    CHECK(!vk_pipeline_cache_header_matches(std::vector<std::uint8_t>(16, 0), d));
}

TEST(recipes_prewarm_order_and_stale_guard) {
    MemFileSystem fs;
    BlobCache store(fs, "/c/recipes.bin", CacheKind::Recipes, 1 << 20);
    RecipeBook book(store);
    book.note(K(30), 1, 300, blob(5, 3));
    book.note(K(10), 0, 100, blob(5, 1));
    book.note(K(20), 1, 200, blob(5, 2));
    book.note(K(10), 0, 999, blob(5, 1));  // seen again: use count, not first-seen, changes
    auto order = book.prewarm_order();
    CHECK_EQ(order.size(), 3u);
    CHECK(order[0].key == K(10) && order[1].key == K(20) && order[2].key == K(30));
    CHECK_EQ(order[0].use_count, 2u);
    CHECK_EQ(order[0].first_seen_frame, 100u);
    CHECK(order[2].state == blob(5, 3));
    CHECK(store.flush());
    BlobCache reload(fs, "/c/recipes.bin", CacheKind::Recipes, 1 << 20);
    CHECK(reload.load().status == LoadReport::Status::Ok);
    CHECK_EQ(RecipeBook(reload).prewarm_order().size(), 3u);

    // Budgeted steps.
    std::vector<Recipe> many;
    for (int i = 0; i < 40; ++i) many.push_back({K(static_cast<std::uint64_t>(i)), 1, static_cast<std::uint32_t>(i), 1, {}});
    int calls = 0;
    Prewarmer warm(many, [&](const Recipe&) { ++calls; return 0.5; }, true);
    Prewarmer::Step s = warm.step(2.0);
    CHECK_EQ(s.compiled, 4u);
    CHECK(!s.finished);
    while (!warm.step(2.0).finished) {}
    CHECK_EQ(calls, 40);
    CHECK_NEAR(warm.progress(), 1.0, 0);
    CHECK(!warm.aborted());
    // A stale blob: 59 ms per pipeline with a "warm" L2 -> stop after 8.
    Prewarmer stale(many, [](const Recipe&) { return 59.0; }, true);
    Prewarmer::Step t;
    do t = stale.step(5.0); while (!t.finished);
    CHECK(t.aborted_stale);
    CHECK_NEAR(stale.progress(), 8.0 / 40.0, 1e-12);
    // Cold L2 is allowed to be slow.
    Prewarmer cold(many, [](const Recipe&) { return 59.0; }, false);
    while (!cold.step(100.0).finished) {}
    CHECK(!cold.aborted());
    // Single slow item never blocks forever: one item per step minimum.
    Prewarmer one(many, [](const Recipe&) { return 500.0; }, false);
    CHECK_EQ(one.step(1.0).compiled, 1u);
    // Empty order.
    Prewarmer none({}, [](const Recipe&) { return 1.0; }, true);
    CHECK(none.step(1).finished);
    CHECK_NEAR(none.progress(), 1.0, 0);
}

TEST(prune_old_epochs_in_memory) {
    MemFileSystem fs;
    const std::string a(64, 'a'), b(64, 'b');
    fs.make_dirs("/r/" + a);
    fs.make_dirs("/r/" + b);
    fs.write_file("/r/" + a + "/modules.bin", blob(3, 1));
    fs.write_file("/r/" + b + "/modules.bin", blob(3, 1));
    fs.write_file("/r/settings.toml", blob(3, 1));
    CHECK_EQ(prune_old_epochs(fs, "/r", b), 1u);
    CHECK(!fs.exists("/r/" + a + "/modules.bin"));
    CHECK(fs.exists("/r/" + b + "/modules.bin"));
    CHECK(fs.exists("/r/settings.toml"));
}

static std::vector<PrewarmItem> synth_items(std::size_t n) {
    std::vector<PrewarmItem> v;
    for (std::size_t i = 0; i < n; ++i) {
        PrewarmItem it;
        it.bytes = blob(8, static_cast<std::uint8_t>(i));
        it.uses = static_cast<std::uint32_t>((i * 5) % 9);
        it.order = static_cast<std::uint32_t>(i);
        v.push_back(it);
    }
    return v;
}

TEST(prewarm_scheduler_order_and_bounds) {
    PrewarmLimits lim;
    lim.max_per_frame = 4;
    lim.budget_ms = 12;
    lim.max_inflight = 8;
    lim.boot_first = 0;   // plain most-used-first (the boot-first prefix has its own test)
    PrewarmScheduler sc(lim);
    CHECK_EQ(sc.add(synth_items(50)), 50u);
    // Most used first, ties in first-seen order.
    std::vector<PrewarmItem> all;
    std::size_t frames = 0, max_batch = 0;
    while (!sc.done()) {
        auto b = sc.tick(0.0, 0, 0.0);   // unknown compile time: the count bound applies
        CHECK(!b.empty());
        max_batch = std::max(max_batch, b.size());
        for (auto& i : b) all.push_back(i);
        ++frames;
    }
    CHECK_EQ(all.size(), 50u);
    CHECK(max_batch <= 4);
    CHECK(frames >= 13);   // resumed across frames
    for (std::size_t i = 1; i < all.size(); ++i)
        CHECK(all[i - 1].uses > all[i].uses || (all[i - 1].uses == all[i].uses && all[i - 1].order < all[i].order));
    // Time bound: 5 ms per compile and a 12 ms budget release 2 per frame (10 ms estimated; a third would be 15).
    PrewarmScheduler t(lim);
    t.add(synth_items(20));
    CHECK_EQ(t.tick(5.0, 0, 0).size(), 2u);
    // Slow compiles (50 ms each) still make progress: one per frame when nothing is in flight.
    CHECK_EQ(t.tick(50.0, 0, 0).size(), 1u);
    // In-flight cap: 8 in flight release nothing, 6 release 2, and an empty worker always gets one.
    CHECK_EQ(t.tick(0.0, 8, 0).size(), 0u);
    CHECK_EQ(t.tick(0.0, 6, 0).size(), 2u);
    lim.max_inflight = 0;
    PrewarmScheduler z(lim);
    z.add(synth_items(3));
    CHECK_EQ(z.tick(0.0, 0, 0).size(), 1u);
}

TEST(prewarm_scheduler_memory_and_total_time_caps) {
    PrewarmLimits lim;
    lim.max_recipes = 10;
    lim.max_total_ms = 1000;
    lim.boot_first = 0;
    PrewarmScheduler sc(lim);
    sc.add(synth_items(30));
    CHECK_EQ(sc.pending(), 10u);
    CHECK_EQ(sc.dropped(), 20u);
    // The kept ones are the most used.
    auto first = sc.tick(0.0, 0, 0.0);
    CHECK(first[0].uses == 8);
    // Past the wall-clock cap the rest is dropped, never released.
    CHECK(sc.tick(0.0, 0, 1000.5).empty());
    CHECK(sc.timed_out());
    CHECK(sc.done());
    CHECK_EQ(sc.dropped(), 20u + 10u - first.size());
    // release_all (install-time prebuild) ignores the per-frame bounds.
    PrewarmLimits all;
    all.boot_first = 0;
    PrewarmScheduler r(all);
    r.add(synth_items(40));
    CHECK_EQ(r.release_all().size(), 40u);
}

TEST(prewarm_scheduler_boot_first_prefix) {
    // rc11c: the recipes first seen at boot (order < boot_first) go first, in first-seen order, even with few uses;
    // the rest stays most used first. Recipes added later (a second list, the phase's leftovers) keep that order.
    PrewarmLimits lim;
    lim.boot_first = 10;
    lim.max_recipes = 25;
    PrewarmScheduler sc(lim);
    std::vector<PrewarmItem> v = synth_items(30);
    for (auto& it : v)
        if (it.order < 10) it.uses = 0;   // seen once at boot: a most-used-first order would build them last
    std::vector<PrewarmItem> later(v.begin() + 5, v.end()), first(v.begin(), v.begin() + 5);
    CHECK_EQ(sc.add(std::move(later)), 25u);
    sc.add(std::move(first));             // the cap now drops 5 of the non-prefix tail, never the prefix
    CHECK_EQ(sc.pending(), 25u);
    CHECK_EQ(sc.dropped(), 5u);
    std::vector<PrewarmItem> all = sc.release_all();
    for (std::uint32_t i = 0; i < 10; ++i) CHECK_EQ(all[i].order, i);
    for (std::size_t i = 11; i < all.size(); ++i) {
        CHECK(all[i].order >= 10);
        CHECK(all[i - 1].uses > all[i].uses || (all[i - 1].uses == all[i].uses && all[i - 1].order < all[i].order));
    }
    // The default prefix is the shipped constant; 0 turns it off.
    CHECK_EQ(PrewarmLimits().boot_first, kPrewarmBootFirst);
    lim.boot_first = 0;
    PrewarmScheduler plain(lim);
    plain.add(synth_items(10));
    CHECK(plain.release_all()[0].uses == 8);
}

TEST(recipe_use_count_record) {
    const auto req = blob(20, 3);
    const auto rec = recipe_with_uses(req, 0x01020304u);
    std::vector<std::uint8_t> r2;
    std::uint32_t u = 0;
    CHECK(split_recipe_uses(rec, 20, &r2, &u));
    CHECK(r2 == req);
    CHECK_EQ(u, 0x01020304u);
    CHECK(split_recipe_uses(req, 20, &r2, &u));   // an old record without a count
    CHECK_EQ(u, 0u);
    CHECK(!split_recipe_uses(blob(21, 1), 20, &r2, &u));
    CHECK(!split_recipe_uses(blob(5, 1), 20, &r2, &u));
}

TEST_MAIN("pipeline_cache")
