// SPDX-License-Identifier: GPL-3.0-or-later
// zpack v2 reference blocks (ADR 0034) through ZpackVfs: acceptance skeletons. Synthetic data only.
//
// PENDING: the bodies below compile only with -DNGB_ZPACK_V2_TESTS=1, which the implementer turns on (CMakeLists.txt
// and src/kshim/Makefile) in the PR of ADR 0034 step 4, together with `zt::pack_v2` in zpack_writer.hpp. Until then
// this binary runs one test that lists the pending cases, so ctest and `make -C src/kshim test` stay green and the list
// stays visible in the logs. A case may change only if the ADR is amended.
//
// The test writer the implementer adds (tests/kshim/zpack_writer.hpp), mirroring tools/ngbtool/zpack.py:
//   struct zt::V2File { std::string path; std::string data; };       // path below the game root
//   std::map<std::string, std::string> zt::pack_v2(const std::vector<V2File>& files, int level = 3,
//                                                  uint8_t shift = 17);  // path -> container bytes, same packer rules
//   void zt::reseal_v2(std::string& container);                      // recompute table, base table and header CRCs
//   void zt::retarget_base_v2(std::string& container, uint16_t slot, const std::string& path,
//                             const std::string& base_container);    // rewrite one base-table row (path, size,
//                                                                    // SHA-256, shift from base_container), reseal
// and in ZpackStats: ref_decodes, ref_base_decodes, ref_base_hits, dup_blocks, max_prefix_bytes; in ZpackOptions:
// cache_ref_bases (default false), base_containers (default 16).
#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "io_worker.hpp"
#include "kshim_test.hpp"
#include "zpack_writer.hpp"

using namespace ngb::kshim;

#if !NGB_ZPACK_V2_TESTS

TEST(pending_adr0034) {
    static const char* const kCases[] = {
        "v1_container_still_reads_after_v2_parser",
        "v2_parse_rejects_bad_fields (kind, span, slot, block index, dup with stored bytes, base path, CRCs)",
        "ref_block_roundtrip_every_offset",
        "dup_block_roundtrip_and_zero_stored_bytes",
        "self_reference_inside_one_container",
        "missing_base_fails_open_with_diag",
        "replaced_base_fails_on_size_sha_or_shift",
        "corrupt_base_block_fails_the_read_never_serves_bytes",
        "reference_to_a_reference_rejected",
        "base_block_cached_and_counted",
        "readahead_decodes_ref_blocks_on_worker",
        "concurrent_base_and_variant_readers_no_deadlock",
        "archive_vfs_serves_v2_with_base_in_archive",
        "decode_scratch_bounded_by_span_times_block",
    };
    std::printf("  pending (ADR 0034, enable with -DNGB_ZPACK_V2_TESTS=1):\n");
    for (const char* c : kCases) std::printf("    %s\n", c);
    CHECK(sizeof(kCases) / sizeof(kCases[0]) == 14);
}

#else  // NGB_ZPACK_V2_TESTS

namespace {

constexpr uint32_t BS = 1u << 17;

// A "movie" and its language variant: same video packs, different audio packs every 4th 2 KiB pack.
std::pair<std::string, std::string> variant_pair(uint32_t blocks, uint64_t seed = 7) {
    std::string base, var;
    for (uint32_t k = 0; k < blocks * (BS / 2048); ++k) {
        const std::string v = zt::synth(2048, 'r', seed * 1000003 + k);
        if (k % 4 == 3) {
            base += zt::synth(2048, 'r', seed * 7 + k * 3 + 1);
            var += zt::synth(2048, 'r', seed * 11 + k * 5 + 2);
        } else {
            base += v;
            var += v;
        }
    }
    return {base, var};
}

struct V2Env {
    MemVfs mem;
    Diag diag;
    ZpackOptions opt;
    std::unique_ptr<ZpackVfs> z;
    explicit V2Env(bool worker = false) {
        diag.sink = [](Sev, const std::string&) {};
        diag.keep = 64;
        mem.capacity = 512ull << 20;
        if (!worker) opt.readahead_base = opt.readahead_max = 0;
        z.reset(new ZpackVfs(mem, {"sd/game"}, opt, &diag));
    }
    void install(const std::map<std::string, std::string>& containers) {
        for (const auto& kv : containers) mem.put_file("sd/game/" + kv.first, kv.second);
    }
    std::string read_all(const std::string& rel, VfsError* err = nullptr) {
        IVfs::Fd fd = 0;
        VfsError e = z->open("sd/game/" + rel, false, false, false, fd);
        std::string out;
        if (e == VfsError::Ok) {
            uint64_t n = 0;
            z->size(fd, n);
            out.assign(n, '\0');
            uint32_t got = 0;
            e = z->read(fd, 0, n ? &out[0] : nullptr, static_cast<uint32_t>(n), got);
            out.resize(got);
            z->close(fd);
        }
        if (err) *err = e;
        return out;
    }
};

}  // namespace

TEST(v1_container_still_reads_after_v2_parser) {
    V2Env e;
    const std::string d = zt::synth(3 * BS + 77, 'm', 3);
    e.mem.put_file("sd/game/a.bin", zt::pack(d, 3));
    CHECK(e.read_all("a.bin") == d);
}

TEST(v2_parse_rejects_bad_fields) {
    auto pr = variant_pair(2);
    const auto good = zt::pack_v2({{"movie/a.sfd", pr.first}, {"movie/b.sfd", pr.second}});
    // Entry layout (ADR 0034): +0 u64 offset, +8 u32 stored, +12 u32 crc, +16 u8 kind, +17 u8 span, +18 u16 slot,
    // +20 u32 base block. Entry 0 of b is a reference (variant_pair makes every block one).
    const size_t e0 = zpack::kHeaderSize;
    struct Edit { size_t at; std::string bytes; };
    const std::vector<Edit> edits = {
        {e0 + 16, std::string(1, '\x09')},          // unknown kind
        {e0 + 17, std::string(1, '\x02')},          // span 2 (reserved in v2)
        {e0 + 18, std::string("\x07\x00", 2)},      // base slot past the base table
        {e0 + 20, std::string("\xff\xff\xff\x00", 4)},  // base block past the base's block count
        {80, std::string(1, '\x01')},               // reserved header byte
    };
    for (const Edit& ed : edits) {
        V2Env e;
        auto c = good;
        c["movie/b.sfd"].replace(ed.at, ed.bytes.size(), ed.bytes);
        zt::reseal_v2(c["movie/b.sfd"]);
        e.install(c);
        VfsError err = VfsError::Ok;
        e.read_all("movie/b.sfd", &err);
        CHECK(err == VfsError::Io);
    }
    for (const char* bad_path : {"../movie/a.sfd", "/movie/a.sfd", "movie/b.sfd", "movie\\a.sfd"}) {
        V2Env e;
        auto c = good;
        zt::retarget_base_v2(c["movie/b.sfd"], 0, bad_path, c["movie/a.sfd"]);
        e.install(c);
        VfsError err = VfsError::Ok;
        e.read_all("movie/b.sfd", &err);
        CHECK(err == VfsError::Io);
    }
}

TEST(ref_block_roundtrip_every_offset) {
    V2Env e;
    auto pr = variant_pair(6);
    e.install(zt::pack_v2({{"movie/a.sfd", pr.first}, {"movie/b.sfd", pr.second}}));
    CHECK(e.read_all("movie/b.sfd") == pr.second);
    CHECK(e.read_all("movie/a.sfd") == pr.first);
    CHECK(e.z->stats().ref_decodes > 0);
    // Unaligned reads across block edges.
    IVfs::Fd fd = 0;
    CHECK(e.z->open("sd/game/movie/b.sfd", false, false, false, fd) == VfsError::Ok);
    for (uint64_t off : {uint64_t(0), uint64_t(BS - 3), uint64_t(2 * BS + 11), uint64_t(6 * BS - 1)}) {
        std::string buf(5000, '\0');
        uint32_t got = 0;
        CHECK(e.z->read(fd, off, &buf[0], 5000, got) == VfsError::Ok);
        CHECK(buf.substr(0, got) == pr.second.substr(off, got));
    }
    e.z->close(fd);
}

TEST(dup_block_roundtrip_and_zero_stored_bytes) {
    V2Env e;
    const std::string shared = zt::synth(BS, 'r', 9);
    const std::string x = zt::synth(BS, 'r', 10) + shared, y = shared + zt::synth(BS / 2, 't', 11);
    auto c = zt::pack_v2({{"x.afs", x}, {"y.afs", y}});
    e.install(c);
    CHECK(e.read_all("y.afs") == y);
    CHECK(e.z->stats().dup_blocks > 0);
    CHECK(c["y.afs"].size() < zpack::kHeaderSize + 2 * 24 + 256 + BS / 2);  // the dup stores nothing
}

TEST(self_reference_inside_one_container) {
    V2Env e;
    auto pr = variant_pair(3);
    const std::string f = pr.first + pr.second;  // the second half refers to the first half of the same file
    e.install(zt::pack_v2({{"s.bin", f}}));
    CHECK(e.read_all("s.bin") == f);
}

TEST(missing_base_fails_open_with_diag) {
    V2Env e;
    auto pr = variant_pair(2);
    auto c = zt::pack_v2({{"movie/a.sfd", pr.first}, {"movie/b.sfd", pr.second}});
    c.erase("movie/a.sfd");
    e.install(c);
    VfsError err = VfsError::Ok;
    e.read_all("movie/b.sfd", &err);
    CHECK(err == VfsError::Io);
    CHECK(!e.diag.recent().empty() && e.diag.recent().back().find("movie/a.sfd") != std::string::npos);
}

TEST(replaced_base_fails_on_size_sha_or_shift) {
    auto pr = variant_pair(2);
    auto c = zt::pack_v2({{"movie/a.sfd", pr.first}, {"movie/b.sfd", pr.second}});
    const std::string other_same_size = zt::pack(zt::synth(pr.first.size(), 'r', 99), 3);
    const std::string other_shift = zt::pack(pr.first, 3, 16);
    for (const std::string* repl : {&other_same_size, &other_shift}) {
        V2Env e;
        auto c2 = c;
        c2["movie/a.sfd"] = *repl;
        e.install(c2);
        VfsError err = VfsError::Ok;
        e.read_all("movie/b.sfd", &err);
        CHECK(err == VfsError::Io);
    }
}

TEST(corrupt_base_block_fails_the_read_never_serves_bytes) {
    V2Env e;
    auto pr = variant_pair(2);
    auto c = zt::pack_v2({{"movie/a.sfd", pr.first}, {"movie/b.sfd", pr.second}});
    std::string& a = c["movie/a.sfd"];
    a[a.size() - 100] ^= 0x5A;  // inside the stored data of the last block
    e.install(c);
    VfsError err = VfsError::Ok;
    const std::string got = e.read_all("movie/b.sfd", &err);
    CHECK(err == VfsError::Io);
    CHECK(got.empty());
}

TEST(reference_to_a_reference_rejected) {
    // pack_v2 never writes one; the test edits b's base table to name c (whose blocks are references) and reseals.
    V2Env e;
    auto pr = variant_pair(2);
    auto c = zt::pack_v2({{"m/a.sfd", pr.first}, {"m/b.sfd", pr.second}, {"m/c.sfd", pr.second + "x"}});
    zt::retarget_base_v2(c["m/c.sfd"], 0, "m/b.sfd", c["m/b.sfd"]);  // helper: rewrite slot 0, reseal
    e.install(c);
    VfsError err = VfsError::Ok;
    e.read_all("m/c.sfd", &err);
    CHECK(err == VfsError::Io);
}

TEST(base_block_cached_and_counted) {
    V2Env e;
    auto pr = variant_pair(4);
    e.install(zt::pack_v2({{"movie/a.sfd", pr.first}, {"movie/b.sfd", pr.second}}));
    e.read_all("movie/b.sfd");
    const ZpackStats s1 = e.z->stats();
    CHECK(s1.ref_decodes == 4 && s1.ref_base_decodes == 4);  // cold: every base block decoded once
    e.read_all("movie/b.sfd");                                 // the referring blocks themselves are cached
    CHECK(e.z->stats().ref_decodes == 4 && e.z->stats().cache_hits >= s1.cache_hits + 4);
    e.read_all("movie/a.sfd");                                 // default: base blocks were not cached (ADR 0034 3.4)
    CHECK(e.z->stats().cache_misses >= s1.cache_misses + 4);
    // With cache_ref_bases the base blocks a reference decoded are kept, and the base file then hits them.
    V2Env f;
    f.opt.cache_ref_bases = true;
    f.z.reset(new ZpackVfs(f.mem, {"sd/game"}, f.opt, &f.diag));
    f.install(zt::pack_v2({{"movie/a.sfd", pr.first}, {"movie/b.sfd", pr.second}}));
    f.read_all("movie/b.sfd");
    const ZpackStats s2 = f.z->stats();
    f.read_all("movie/a.sfd");
    CHECK(f.z->stats().cache_hits >= s2.cache_hits + 4);
}

TEST(readahead_decodes_ref_blocks_on_worker) {
    V2Env e(true);
    IoWorker w;
    e.z->set_worker(&w);
    auto pr = variant_pair(24);
    e.install(zt::pack_v2({{"movie/a.sfd", pr.first}, {"movie/b.sfd", pr.second}}));
    IVfs::Fd fd = 0;
    CHECK(e.z->open("sd/game/movie/b.sfd", false, false, false, fd) == VfsError::Ok);
    std::string buf(BS, '\0');
    for (uint32_t i = 0; i < 24; ++i) {
        uint32_t got = 0;
        CHECK(e.z->read(fd, uint64_t(i) * BS, &buf[0], BS, got) == VfsError::Ok);
        CHECK(buf == pr.second.substr(size_t(i) * BS, BS));
    }
    e.z->close(fd);
    w.stop();
    CHECK(e.z->stats().prefetch_decodes > 0);
    CHECK(e.z->stats().ref_decodes == 24);
}

TEST(concurrent_base_and_variant_readers_no_deadlock) {
    V2Env e(true);
    IoWorker w;
    e.z->set_worker(&w);
    auto pr = variant_pair(16);
    e.install(zt::pack_v2({{"movie/a.sfd", pr.first}, {"movie/b.sfd", pr.second}}));
    std::vector<std::thread> t;
    std::vector<int> ok(4, 0);
    for (int k = 0; k < 4; ++k)
        t.emplace_back([&, k] { ok[k] = e.read_all(k % 2 ? "movie/a.sfd" : "movie/b.sfd") == (k % 2 ? pr.first : pr.second); });
    for (auto& x : t) x.join();
    w.stop();
    CHECK(ok == std::vector<int>(4, 1));
}

TEST(decode_scratch_bounded_by_span_times_block) {
    V2Env e;
    auto pr = variant_pair(4);
    e.install(zt::pack_v2({{"movie/a.sfd", pr.first}, {"movie/b.sfd", pr.second}}));
    e.read_all("movie/b.sfd");
    CHECK(e.z->stats().max_prefix_bytes <= BS);  // span 1 in v2 (ADR 0034)
}

// archive_vfs_serves_v2_with_base_in_archive: added to tests/kshim/test_archive_vfs.cpp in step 4 (it needs that
// file's archive builder): a v2 variant and its base stored as two NGBA entries read back through
// PosixVfs -> ArchiveVfs -> ZpackVfs; the v1 cases there stay unchanged.

#endif  // NGB_ZPACK_V2_TESTS
