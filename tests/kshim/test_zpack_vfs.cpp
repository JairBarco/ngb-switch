// SPDX-License-Identifier: GPL-3.0-or-later
// ZpackVfs (ADR 0020): transparent read-through of zpack containers over MemVfs, random access, the block cache,
// read-only enforcement, and loud failure on truncated or corrupt containers; plus NtCreateFile/NtReadFile through
// the kernel file layer on top of it. Synthetic data only (zpack_writer.hpp).
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <thread>
#include <vector>

#include "io_worker.hpp"
#include "kshim_test.hpp"
#include "zpack_writer.hpp"

using namespace ngb::kshim;

namespace {

constexpr uint32_t BS = 1u << 17;

struct ZEnv {
    MemVfs mem;
    Diag diag;
    ZpackVfs z;
    explicit ZEnv(size_t cache = 8) : z(mem, {"sd/game"}, cache, &diag) {
        diag.sink = [](Sev, const std::string&) {};
        diag.keep = 64;
        mem.capacity = 512ull << 20;
    }
    std::string read(const std::string& path, uint64_t off, uint32_t len, VfsError* err = nullptr) {
        IVfs::Fd fd = 0;
        VfsError e = z.open(path, false, false, false, fd);
        std::string out;
        if (e == VfsError::Ok) {
            out.assign(len, '\0');
            uint32_t got = 0;
            e = z.read(fd, off, len ? &out[0] : nullptr, len, got);
            out.resize(got);
            z.close(fd);
        }
        if (err) *err = e;
        return e == VfsError::Ok ? out : "<err>";
    }
};

}  // namespace

TEST(crc32_matches_zlib) {
    CHECK(zpack::crc32("", 0) == 0);
    CHECK(zpack::crc32("123456789", 9) == 0xCBF43926u);  // the standard CRC-32 check value
    std::string s = zt::synth(1000, 'r');
    CHECK(zpack::crc32(s.data() + 3, 997) == zpack::crc32(s.data() + 503, 497, zpack::crc32(s.data() + 3, 500)));
}

TEST(roundtrip_sizes_and_stat) {
    ZEnv e;
    const size_t sizes[] = {0, 1, 4095, BS - 1, BS, BS + 1, 3 * BS + 77};
    for (size_t n : sizes) {
        const std::string data = zt::synth(n, 'm', n + 1);
        const std::string path = "sd/game/f" + std::to_string(n);
        e.mem.put_file(path, zt::pack(data, 3));
        VfsStat st;
        CHECK(e.z.stat(path, st) == VfsError::Ok);
        CHECK(st.size == n);
        CHECK(st.read_only);
        CHECK(e.read(path, 0, uint32_t(n + 100)) == data);
        IVfs::Fd fd = 0;
        CHECK(e.z.open(path, false, false, false, fd) == VfsError::Ok);
        uint64_t sz = 0;
        CHECK(e.z.size(fd, sz) == VfsError::Ok && sz == n);
        CHECK(e.z.is_container_fd(fd));
        e.z.close(fd);
    }
    std::vector<VfsEntry> ls;
    CHECK(e.z.list_dir("sd/game", ls) == VfsError::Ok);
    std::map<std::string, uint64_t> sz;
    for (auto& x : ls) sz[x.name] = x.st.size;
    CHECK(sz["f131073"] == BS + 1);
    CHECK(sz["f0"] == 0);
    CHECK(e.diag.count(Sev::Error) == 0);
}

TEST(raw_zero_and_mixed_blocks) {
    ZEnv e;
    const std::string data = zt::synth(BS, 'r', 2) + zt::synth(BS, 'z') + zt::synth(BS + 9, 't', 3);
    const std::string c = zt::pack(data, 19);
    CHECK(c.size() < data.size());
    e.mem.put_file("sd/game/mix.bin", c);
    CHECK(e.read("sd/game/mix.bin", 0, uint32_t(data.size())) == data);
    const ZpackStats s = e.z.stats();
    CHECK(s.raw_blocks >= 1);
    CHECK(s.blocks_decoded >= 2);
    const std::string all_raw = zt::pack(data, 0);  // every block stored raw
    e.mem.put_file("sd/game/raw.bin", all_raw);
    CHECK(e.read("sd/game/raw.bin", 5, 3 * BS) == data.substr(5, 3 * BS));
}

TEST(random_access_matches_original) {
    ZEnv e(3);
    const std::string data = zt::synth(7 * BS + 1234, 'm', 9);
    e.mem.put_file("sd/game/big.dat", zt::pack(data, 3));
    IVfs::Fd fd = 0;
    CHECK(e.z.open("sd/game/big.dat", false, false, false, fd) == VfsError::Ok);
    zt::Rng r(5);
    const uint32_t lens[] = {1, 17, 4096, BS - 1, BS, BS + 1, 3 * BS};
    int bad = 0;
    std::string buf(3 * BS + 8, '\0');
    for (int i = 0; i < 400; ++i) {
        const uint64_t off = r.next() % (data.size() + 64);
        const uint32_t len = lens[r.next() % 7];
        uint32_t got = 0;
        if (e.z.read(fd, off, &buf[0], len, got) != VfsError::Ok) { ++bad; continue; }
        const std::string want = off < data.size() ? data.substr(size_t(off), len) : std::string();
        if (got != want.size() || std::memcmp(buf.data(), want.data(), got) != 0) ++bad;
    }
    CHECK(bad == 0);
    // reads that end exactly at EOF, and one byte past it
    uint32_t got = 0;
    CHECK(e.z.read(fd, data.size() - 10, &buf[0], 10, got) == VfsError::Ok && got == 10);
    CHECK(e.z.read(fd, data.size(), &buf[0], 10, got) == VfsError::Ok && got == 0);
    e.z.close(fd);
}

TEST(cache_hits_and_lru_eviction) {
    ZEnv e(2);
    const std::string data = zt::synth(4 * BS, 'm', 4);
    e.mem.put_file("sd/game/c.bin", zt::pack(data, 3));
    IVfs::Fd fd = 0;
    e.z.open("sd/game/c.bin", false, false, false, fd);
    char b[64];
    uint32_t got = 0;
    for (int i = 0; i < 10; ++i) e.z.read(fd, 100 + i * 64, b, 64, got);  // block 0, ten small reads
    ZpackStats s = e.z.stats();
    CHECK(s.blocks_decoded == 1);
    CHECK(s.cache_hits == 9);
    e.z.read(fd, BS + 5, b, 8, got);      // block 1
    e.z.read(fd, 2 * BS + 5, b, 8, got);  // block 2 evicts block 0 (capacity 2)
    e.z.read(fd, 7, b, 8, got);           // block 0 again: decoded again
    s = e.z.stats();
    CHECK(s.blocks_decoded == 4);
    e.z.close(fd);
    e.z.read(fd, 7, b, 8, got);
    CHECK(e.z.read(fd, 7, b, 8, got) == VfsError::BadHandle);
    // reopen: cached blocks survive (stable id per path)
    CHECK(e.read("sd/game/c.bin", 2 * BS + 9, 4) == data.substr(2 * BS + 9, 4));
    CHECK(e.z.stats().cache_hits == s.cache_hits + 1);
    // a whole-block read goes straight into the caller's buffer
    CHECK(e.read("sd/game/c.bin", 3 * BS, BS) == data.substr(3 * BS, BS));
    CHECK(e.z.stats().direct == 1);
}

TEST(requested_physical_and_decoded_bytes_are_counted) {
    // RC12 5.1: a small read asks for few bytes but reads and decodes a whole stored block; a cache hit reads and
    // decodes nothing more. The host time inside zstd and inside read() is counted.
    ZEnv e(4);
    const std::string data = zt::synth(2 * BS, 'q', 4);
    const std::string packed = zt::pack(data, 3);
    e.mem.put_file("sd/game/q.bin", packed);
    CHECK(e.read("sd/game/q.bin", 10, 100) == data.substr(10, 100));
    ZpackStats s = e.z.stats();
    CHECK(s.reads == 1 && s.bytes_requested == 100);
    CHECK(s.bytes_decoded == BS);
    CHECK(s.bytes_physical > 0 && s.bytes_physical < packed.size());   // one stored block, not the container
    CHECK(s.read_ns > 0 && s.max_read_ns == s.read_ns);
    const uint64_t phys = s.bytes_physical;
    CHECK(e.read("sd/game/q.bin", 200, 50) == data.substr(200, 50));   // same block: a hit
    s = e.z.stats();
    CHECK(s.reads == 2 && s.bytes_requested == 150 && s.bytes_physical == phys && s.bytes_decoded == BS);
}

namespace {
// Forwards to a MemVfs and counts the calls a header probe makes.
struct CountingVfs final : IVfs {
    MemVfs mem;
    uint64_t opens = 0, reads = 0;
    VfsError stat(const std::string& p, VfsStat& o) override { return mem.stat(p, o); }
    VfsError open(const std::string& p, bool w, bool c, bool t, Fd& fd) override { ++opens; return mem.open(p, w, c, t, fd); }
    VfsError close(Fd fd) override { return mem.close(fd); }
    VfsError read(Fd fd, uint64_t off, void* d, uint32_t n, uint32_t& got) override { ++reads; return mem.read(fd, off, d, n, got); }
    VfsError write(Fd fd, uint64_t off, const void* s, uint32_t n, uint32_t& put) override { return mem.write(fd, off, s, n, put); }
    VfsError size(Fd fd, uint64_t& o) override { return mem.size(fd, o); }
    VfsError truncate(Fd fd, uint64_t n) override { return mem.truncate(fd, n); }
    VfsError flush(Fd fd) override { return mem.flush(fd); }
    VfsError mkdir(const std::string& p) override { return mem.mkdir(p); }
    VfsError remove(const std::string& p) override { return mem.remove(p); }
    VfsError rename(const std::string& a, const std::string& b) override { return mem.rename(a, b); }
    VfsError list_dir(const std::string& p, std::vector<VfsEntry>& o) override { return mem.list_dir(p, o); }
    uint64_t free_bytes(const std::string& p) override { return mem.free_bytes(p); }
    uint64_t total_bytes(const std::string& p) override { return mem.total_bytes(p); }
};
}  // namespace

// Name resolution lists a folder for every NtCreateFile; each listing used to open and read the header of every plain
// file in it again (about 1 s of the first second of a boot). Plain files are probed once.
TEST(plain_files_are_probed_once_not_on_every_listing) {
    CountingVfs inner;
    Diag diag;
    diag.sink = [](Sev, const std::string&) {};
    ZpackVfs z(inner, {"sd/game"}, 8, &diag);
    const std::string data = zt::synth(5000, 'q');
    for (int i = 0; i < 40; ++i) inner.mem.put_file("sd/game/dir/plain" + std::to_string(i) + ".bin", "plain bytes " + std::to_string(i));
    inner.mem.put_file("sd/game/dir/real.bin", zt::pack(data, 3));
    std::vector<VfsEntry> ls;
    CHECK(z.list_dir("sd/game/dir", ls) == VfsError::Ok);
    CHECK(ls.size() == 41);
    const uint64_t opens1 = inner.opens, reads1 = inner.reads;
    CHECK(opens1 >= 41 && reads1 >= 41);   // the first listing probes every file once
    for (int i = 0; i < 20; ++i) CHECK(z.list_dir("sd/game/dir", ls) == VfsError::Ok);
    CHECK(inner.opens == opens1 && inner.reads == reads1);   // repeat listings: containers cached, plain files remembered
    uint64_t container_size = 0;
    for (const auto& e : ls) if (e.name == "real.bin") container_size = e.st.size;
    CHECK(container_size == 5000);          // a container still shows its original size
    IVfs::Fd fd = 0;
    const uint64_t r0 = inner.reads;
    CHECK(z.open("sd/game/dir/plain7.bin", false, false, false, fd) == VfsError::Ok);   // a known plain file: no header read
    CHECK(inner.reads == r0);
    uint32_t got = 0;
    char buf[32] = {};
    CHECK(z.read(fd, 0, buf, 12, got) == VfsError::Ok && got == 12 && std::string(buf, 12) == "plain bytes ");
    z.close(fd);
    // Rewriting a plain file through this layer forgets it: it may now be a container.
    CHECK(z.open("sd/game/dir/plain7.bin", true, true, true, fd) == VfsError::Ok);
    uint32_t put = 0;
    const std::string c = zt::pack(data, 3);
    CHECK(z.write(fd, 0, c.data(), uint32_t(c.size()), put) == VfsError::Ok);
    z.close(fd);
    VfsStat st;
    CHECK(z.stat("sd/game/dir/plain7.bin", st) == VfsError::Ok && st.size == 5000);
}

TEST(read_only_and_pass_through) {
    ZEnv e;
    const std::string data = zt::synth(5000, 't');
    const std::string c = zt::pack(data, 3);
    e.mem.put_file("sd/game/a.bin", c);
    e.mem.put_file("sd/game/plain.txt", "plain bytes");
    e.mem.put_file("sd/saves/a.bin", c);  // outside the sniffed prefix: served as stored
    IVfs::Fd fd = 0;
    CHECK(e.z.open("sd/game/a.bin", true, false, false, fd) == VfsError::ReadOnly);
    CHECK(e.z.open("sd/game/a.bin", false, true, true, fd) == VfsError::ReadOnly);
    CHECK(e.z.open("sd/game/a.bin", false, false, false, fd) == VfsError::Ok);
    uint32_t put = 0;
    CHECK(e.z.write(fd, 0, "x", 1, put) == VfsError::ReadOnly);
    CHECK(e.z.truncate(fd, 0) == VfsError::ReadOnly);
    CHECK(e.z.flush(fd) == VfsError::Ok);
    e.z.close(fd);
    CHECK(e.read("sd/game/plain.txt", 0, 100) == "plain bytes");
    CHECK(e.read("sd/saves/a.bin", 0, uint32_t(c.size())) == c);
    // writing a plain file under the prefix passes through (the backend decides; MemVfs here allows it)
    CHECK(e.z.open("sd/game/new.txt", true, true, false, fd) == VfsError::Ok);
    CHECK(e.z.write(fd, 0, "hi", 2, put) == VfsError::Ok && put == 2);
    e.z.close(fd);
    CHECK(e.read("sd/game/new.txt", 0, 10) == "hi");
    VfsStat st;
    CHECK(e.z.stat("sd/game/missing", st) == VfsError::NotFound);
    CHECK(e.mem.open_count() == 0);
}

TEST(corrupt_containers_fail_loudly) {
    const std::string data = zt::synth(3 * BS + 100, 'm', 11);
    const std::string good = zt::pack(data, 3);
    struct Case {
        const char* what;
        void (*mut)(std::string&);
        bool fails_on_open;
    };
    const Case cases[] = {
        {"header crc", [](std::string& c) { c[20] ^= 1; }, true},
        {"table crc", [](std::string& c) { c[100] ^= 1; }, true},
        {"version", [](std::string& c) { c[4] = 2; zt::reseal(c); }, true},
        {"block shift", [](std::string& c) { c[9] = 30; zt::reseal(c); }, true},
        {"block count", [](std::string& c) { c[12] = 9; zt::reseal(c); }, true},
        {"reserved", [](std::string& c) { c[70] = 1; zt::reseal(c); }, true},
        {"entry past end", [](std::string& c) { zt::put64(c, 96, c.size() - 4); zt::reseal(c); }, true},
        {"entry inside header", [](std::string& c) { zt::put64(c, 96, 8); zt::reseal(c); }, true},
        {"raw length lie", [](std::string& c) { zt::put32(c, 104, 5 | zpack::kRawFlag); zt::reseal(c); }, true},
        {"truncated table", [](std::string& c) { c.resize(100); }, true},
        {"truncated data", [](std::string& c) { c.resize(c.size() - 1); }, true},
        {"payload flip", [](std::string& c) { c[c.size() - 20] ^= 0x5A; }, false},
        {"block crc", [](std::string& c) { c[96 + 12] ^= 1; zt::reseal(c); }, false},
    };
    for (const Case& k : cases) {
        ZEnv e;
        std::string c = good;
        k.mut(c);
        e.mem.put_file("sd/game/x.bin", c);
        VfsError err = VfsError::Ok;
        IVfs::Fd fd = 0;
        const VfsError oe = e.z.open("sd/game/x.bin", false, false, false, fd);
        if (k.fails_on_open) {
            CHECK(oe == VfsError::Io);
            VfsStat st;
            CHECK(e.z.stat("sd/game/x.bin", st) == VfsError::Io);
        } else {
            CHECK(oe == VfsError::Ok);
            if (oe == VfsError::Ok) e.z.close(fd);
            CHECK(e.read("sd/game/x.bin", 0, uint32_t(data.size()), &err) == "<err>");
            CHECK(err == VfsError::Io);
        }
        CHECK(e.diag.count(Sev::Error) >= 1);
        CHECK(e.diag.saw("zpack: sd/game/x.bin"));
        CHECK(e.mem.open_count() == 0);
        if (e.diag.count(Sev::Error) == 0) std::printf("  case not rejected: %s\n", k.what);
    }
}

TEST(file_truncated_after_open_never_reads_past_end) {
    ZEnv e;
    const std::string data = zt::synth(3 * BS, 'm', 12);
    const std::string c = zt::pack(data, 3);
    e.mem.put_file("sd/game/t.bin", c);
    IVfs::Fd fd = 0;
    CHECK(e.z.open("sd/game/t.bin", false, false, false, fd) == VfsError::Ok);
    e.mem.put_file("sd/game/t.bin", c.substr(0, c.size() - 50));  // the card file shrinks under us
    std::string buf(BS, '\0');
    uint32_t got = 1;
    CHECK(e.z.read(fd, 2 * BS, &buf[0], BS, got) == VfsError::Io);
    CHECK(got == 0);
    CHECK(e.diag.saw("is truncated"));
    CHECK(e.z.read(fd, 0, &buf[0], 100, got) == VfsError::Ok && got == 100);  // earlier blocks still fine
    e.z.close(fd);
}

TEST(concurrent_reads_share_the_cache_safely) {
    // Several host threads (the scheduler's worker threads stand in) read two containers at random offsets through
    // one ZpackVfs with a 2-block cache, so slots are evicted and recycled while other threads read.
    ZEnv e(2);
    const std::string a = zt::synth(5 * BS + 777, 'm', 21), b = zt::synth(4 * BS + 3, 't', 22);
    e.mem.put_file("sd/game/a.bin", zt::pack(a, 3));
    e.mem.put_file("sd/game/b.bin", zt::pack(b, 3));
    IVfs::Fd fa = 0, fb = 0;
    CHECK(e.z.open("sd/game/a.bin", false, false, false, fa) == VfsError::Ok);
    CHECK(e.z.open("sd/game/b.bin", false, false, false, fb) == VfsError::Ok);
    std::atomic<int> bad{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t)
        ts.emplace_back([&, t] {
            uint64_t x = 0x9E3779B97F4A7C15ull * (t + 1);
            for (int k = 0; k < 300; ++k) {
                x ^= x << 13, x ^= x >> 7, x ^= x << 17;
                const bool use_a = x & 1;
                const std::string& src = use_a ? a : b;
                const uint64_t off = (x >> 8) % src.size();
                const uint32_t len = static_cast<uint32_t>(1 + (x >> 40) % (BS + BS / 2));
                std::string buf(len, '\0');
                uint32_t got = 0;
                if (e.z.read(use_a ? fa : fb, off, &buf[0], len, got) != VfsError::Ok ||
                    buf.compare(0, got, src, off, got) != 0 || got != std::min<uint64_t>(len, src.size() - off))
                    ++bad;
            }
        });
    for (auto& th : ts) th.join();
    CHECK(bad.load() == 0);
    CHECK(e.z.stats().errors == 0);
    e.z.close(fa);
    e.z.close(fb);
}

TEST(magic_without_valid_header_is_not_served_raw) {
    ZEnv e;
    e.mem.put_file("sd/game/fake.bin", "NGBZ but not a container");
    VfsError err;
    CHECK(e.read("sd/game/fake.bin", 0, 10, &err) == "<err>");
    CHECK(err == VfsError::Io);
    e.mem.put_file("sd/game/short.bin", "NGB");  // shorter than the magic: a plain file
    CHECK(e.read("sd/game/short.bin", 0, 10) == "NGB");
}

// ---- read-ahead on the I/O worker (ADR 0030 (m)) ---------------------------------------------------------------
namespace {
struct PEnv {
    MemVfs mem;
    Diag diag;
    IoWorker worker;
    ZpackVfs z;
    explicit PEnv(ZpackOptions o = ZpackOptions()) : z(mem, {"sd/game"}, o, &diag) {
        diag.sink = [](Sev, const std::string&) {};
        diag.keep = 64;
        mem.capacity = 512ull << 20;
        z.set_worker(&worker);
    }
    IVfs::Fd open(const std::string& p) {
        IVfs::Fd fd = 0;
        CHECK(z.open(p, false, false, false, fd) == VfsError::Ok);
        return fd;
    }
    std::string read(IVfs::Fd fd, uint64_t off, uint32_t len) {
        std::string out(len, '\0');
        uint32_t got = 0;
        if (z.read(fd, off, &out[0], len, got) != VfsError::Ok) return "<err>";
        out.resize(got);
        return out;
    }
};
}  // namespace

TEST(sequential_reads_are_decoded_ahead_on_the_worker) {
    ZpackOptions o;
    o.readahead_base = 2;
    o.readahead_max = 4;
    PEnv e(o);
    const std::string data = zt::synth(12 * BS + 99, 'm', 31);
    e.mem.put_file("sd/game/stream.bin", zt::pack(data, 3));
    const IVfs::Fd fd = e.open("sd/game/stream.bin");
    bool same = true;
    for (uint64_t off = 0; off < data.size(); off += 48 * 1024) {
        const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(48 * 1024, data.size() - off));
        same &= e.read(fd, off, n) == data.substr(size_t(off), n);
        e.worker.wait_idle();  // the guest reads slower than the worker decodes: read-ahead is ready in time
    }
    CHECK(same);
    const ZpackStats s = e.z.stats();
    CHECK(s.prefetch_decodes >= 8);
    CHECK(s.demand_decodes <= 2);  // only the blocks read before the stream was detected
    CHECK(s.prefetch_used >= 8);
    CHECK(s.errors == 0);
    CHECK(s.blocks_decoded + s.raw_blocks == s.demand_decodes + s.prefetch_decodes);
    e.z.close(fd);
}

TEST(random_reads_do_not_trigger_read_ahead) {
    PEnv e;
    const std::string data = zt::synth(10 * BS, 'm', 32);
    e.mem.put_file("sd/game/r.bin", zt::pack(data, 3));
    const IVfs::Fd fd = e.open("sd/game/r.bin");
    const uint64_t offs[] = {5 * BS + 7, 1 * BS + 3, 8 * BS + 11, 2 * BS + 900, 6 * BS};
    for (uint64_t off : offs) CHECK(e.read(fd, off, 100) == data.substr(size_t(off), 100));
    e.worker.wait_idle();
    CHECK(e.z.stats().prefetch_queued == 0);
    e.z.close(fd);
}

TEST(recorded_list_prefetches_files_not_yet_opened) {
    PEnv e;
    const std::string a = zt::synth(2 * BS, 'm', 33), b = zt::synth(3 * BS + 5, 't', 34);
    e.mem.put_file("sd/game/a.bin", zt::pack(a, 3));
    e.mem.put_file("sd/game/sub/b.bin", zt::pack(b, 3));
    io::PatternList pl;
    CHECK(pl.load("a.bin\t0\nsub/b.bin\t2\nsub/b.bin\t0\na.bin\t1\n") == 4);
    e.z.set_pattern(std::move(pl), "sd/game/");
    const IVfs::Fd fa = e.open("sd/game/a.bin");
    CHECK(e.read(fa, 10, 20) == a.substr(10, 20));  // list position 0: queue the next pairs
    e.worker.wait_idle();
    ZpackStats s = e.z.stats();
    CHECK(s.pattern_hits == 1);
    CHECK(s.prefetch_decodes == 3);  // b.bin 2 and 0 (b.bin was never opened), a.bin 1
    const IVfs::Fd fb = e.open("sd/game/sub/b.bin");
    CHECK(e.read(fb, 2 * BS + 1, 50) == b.substr(2 * BS + 1, 50));
    CHECK(e.read(fb, 0, 50) == b.substr(0, 50));
    CHECK(e.read(fa, BS + 2, 10) == a.substr(BS + 2, 10));
    s = e.z.stats();
    CHECK(s.demand_decodes == 1);  // only the very first block
    CHECK(s.prefetch_used == 3);
    e.z.close(fa);
    e.z.close(fb);
}

TEST(learner_records_first_touch_order_and_writes_a_list) {
    char dir[] = "/tmp/ngb-learn-XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    const std::string list = std::string(dir) + "/ngb-io-prefetch.txt";
    {
        PEnv e;
        const std::string a = zt::synth(2 * BS, 'm', 33), b = zt::synth(3 * BS + 5, 't', 34);
        e.mem.put_file("sd/game/a.bin", zt::pack(a, 3));
        e.mem.put_file("sd/game/sub/b.bin", zt::pack(b, 3));
        e.z.set_learn_path(list, "sd/game/");
        const IVfs::Fd fb = e.open("sd/game/sub/b.bin");
        CHECK(e.read(fb, 2 * BS + 1, 50) == b.substr(2 * BS + 1, 50));
        const IVfs::Fd fa = e.open("sd/game/a.bin");
        CHECK(e.read(fa, 10, 20) == a.substr(10, 20));
        CHECK(e.read(fb, 2 * BS + 9, 10) == b.substr(2 * BS + 9, 10));   // same block again: not recorded twice
        e.worker.wait_idle();
        CHECK(e.z.recorded_pairs() == 2);
        e.z.learn_tick(true);
        e.z.close(fa);
        e.z.close(fb);
    }
    std::FILE* f = std::fopen(list.c_str(), "rb");
    CHECK(f != nullptr);
    std::string text;
    if (f) {
        char buf[512];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        std::fclose(f);
    }
    io::PatternList pl;
    CHECK(pl.load(text) == 2);
    std::vector<io::PatternList::Item> next;
    CHECK(pl.on_demand("sub/b.bin", 2, 4, next) && next.size() == 1 && next[0].path == "a.bin" && next[0].block == 0);
    std::remove(list.c_str());
    ::rmdir(dir);
}

TEST(scene_prefetch_reads_the_scene_ahead_and_drops_the_old_one) {
    ZpackOptions o;
    o.readahead_base = 0;  // isolate the list
    o.scene_window = 16;
    o.scene_min_pairs = 2;
    o.pattern_lookahead = 1;  // the plain lookahead still runs underneath (one pair)
    PEnv e(o);
    const std::string a = zt::synth(6 * BS, 'm', 41), b = zt::synth(6 * BS, 't', 42);
    e.mem.put_file("sd/game/a.bin", zt::pack(a, 3));
    e.mem.put_file("sd/game/b.bin", zt::pack(b, 3));
    std::string text;
    for (int k = 0; k < 6; ++k) text += "a.bin\t" + std::to_string(k) + "\n";
    text += "#scene\n";
    for (int k = 0; k < 6; ++k) text += "b.bin\t" + std::to_string(k) + "\n";
    io::PatternList pl;
    CHECK(pl.load(text) == 12);
    e.z.set_pattern(std::move(pl), "sd/game");

    // Hold the worker so scene a's blocks are still queued when the guest moves on to scene b.
    std::atomic<bool> go{false};
    CHECK(e.worker.post([&](bool) { while (!go.load()) std::this_thread::yield(); }, false));
    const IVfs::Fd fa = e.open("sd/game/a.bin");
    CHECK(e.read(fa, 0, 100) == a.substr(0, 100));  // segment 0's head: plain a.bin 1, scene a.bin 1..5, never b.bin
    ZpackStats s = e.z.stats();
    CHECK(s.scene_switches == 1 && s.scene_queued == 5);
    const IVfs::Fd fb = e.open("sd/game/b.bin");
    CHECK(e.read(fb, 0, 100) == b.substr(0, 100));  // segment 1's head: switch, plain b.bin 1, scene b.bin 1..5
    go = true;
    e.worker.wait_idle();
    s = e.z.stats();
    CHECK(s.scene_switches == 2 && s.scene_queued == 10);
    CHECK(s.scene_cancelled == 4);  // a.bin 2..5 dropped unread (a.bin 1 came from the plain lookahead)
    CHECK(s.prefetch_decodes == 6);
    bool same = true;
    for (uint32_t k = 1; k < 6; ++k) same &= e.read(fb, k * BS + 3, 64) == b.substr(k * BS + 3, 64);
    CHECK(same);
    s = e.z.stats();
    CHECK(s.prefetch_used == 5 && s.demand_decodes == 2 && s.errors == 0);
    // Scene a again (cold): back to segment 0, its blocks come ahead again.
    CHECK(e.read(fa, BS * 3 + 1, 10) == a.substr(BS * 3 + 1, 10));
    e.worker.wait_idle();
    s = e.z.stats();
    CHECK(s.scene_switches == 3 && s.prefetch_decodes == 8);  // a.bin 4 and 5
    e.z.close(fa);
    e.z.close(fb);
}

TEST(request_states_bound_read_ahead_and_count_every_block) {
    // RC12 5.2 (request_states): the same bytes as without it; speculative read-ahead is refused past the byte budget
    // (backpressure: those blocks are just not read ahead), every finished block retires from the table, and a scene
    // change drops the old scene's queued blocks from the table too.
    for (int pass = 0; pass < 2; ++pass) {
        ZpackOptions o;
        o.readahead_base = 4;
        o.readahead_max = 8;
        o.request_states = true;
        o.req_cfg.spec_budget_bytes = pass ? 2ull * BS : 64ull * BS;   // pass 1: room for two blocks only
        PEnv e(o);
        const std::string data = zt::synth(12 * BS, 'm', 51);
        e.mem.put_file("sd/game/s.bin", zt::pack(data, 3));
        std::atomic<bool> go{false};
        CHECK(e.worker.post([&](bool) { while (!go.load()) std::this_thread::yield(); }, false));   // hold the worker
        const IVfs::Fd fd = e.open("sd/game/s.bin");
        CHECK(e.read(fd, 0, 100) == data.substr(0, 100));
        CHECK(e.read(fd, 100, 100) == data.substr(100, 100));   // sequential: read-ahead asked for
        ZpackStats s = e.z.stats();
        CHECK(s.req_on && s.req.submitted >= 2);
        if (pass) CHECK(s.req.refused > 0);
        else CHECK(s.req.refused == 0);
        go = true;
        e.worker.wait_idle();
        bool same = true;
        for (uint64_t off = 0; off < data.size(); off += 40000) {
            const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(40000, data.size() - off));
            same &= e.read(fd, off, n) == data.substr(size_t(off), n);
        }
        e.worker.wait_idle();
        CHECK(same);
        s = e.z.stats();
        uint64_t live = 0;
        for (int k = 0; k < io::kReqStates; ++k) live += s.req.in_state[k];
        CHECK(live == 0);   // every block retired (in the cache or read directly)
        CHECK(s.errors == 0 && s.req.failed == 0 && s.req.bad_transitions == 0);
        e.z.close(fd);
    }
}

TEST(scene_window_zero_keeps_the_plain_lookahead) {
    ZpackOptions o;
    o.readahead_base = 0;
    o.scene_window = 0;
    PEnv e(o);
    const std::string a = zt::synth(2 * BS, 'm', 43), b = zt::synth(2 * BS, 't', 44);
    e.mem.put_file("sd/game/a.bin", zt::pack(a, 3));
    e.mem.put_file("sd/game/b.bin", zt::pack(b, 3));
    io::PatternList pl;
    CHECK(pl.load("a.bin\t0\na.bin\t1\n#scene\nb.bin\t0\nb.bin\t1\n") == 4);
    e.z.set_pattern(std::move(pl), "sd/game");
    const IVfs::Fd fa = e.open("sd/game/a.bin");
    CHECK(e.read(fa, 0, 10) == a.substr(0, 10));
    e.worker.wait_idle();
    const ZpackStats s = e.z.stats();
    CHECK(s.prefetch_decodes == 3 && s.scene_switches == 0);  // crosses the mark, as before
    e.z.close(fa);
}

TEST(learner_marks_a_scene_after_a_quiet_spell) {
    char dir[] = "/tmp/ngb-learn-XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    const std::string list = std::string(dir) + "/ngb-io-prefetch.txt";
    {
        ZpackOptions o;
        o.scene_gap_ms = 20;
        PEnv e(o);
        const std::string a = zt::synth(2 * BS, 'm', 45), b = zt::synth(2 * BS, 't', 46);
        e.mem.put_file("sd/game/a.bin", zt::pack(a, 3));
        e.mem.put_file("sd/game/b.bin", zt::pack(b, 3));
        e.z.set_learn_path(list, "sd/game");
        const IVfs::Fd fa = e.open("sd/game/a.bin");
        CHECK(e.read(fa, 0, 2 * BS) == a);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        CHECK(e.read(fa, 10, 10) == a.substr(10, 10));  // re-read: not new, no mark
        const IVfs::Fd fb = e.open("sd/game/b.bin");
        CHECK(e.read(fb, 0, 2 * BS) == b);  // first touch after the gap: a mark before b.bin 0
        e.worker.wait_idle();
        e.z.learn_tick(true);
        e.z.close(fa);
        e.z.close(fb);
    }
    std::FILE* f = std::fopen(list.c_str(), "rb");
    CHECK(f != nullptr);
    std::string text;
    if (f) {
        char buf[512];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        std::fclose(f);
    }
    CHECK(text.find("a.bin\t1\n#scene\nb.bin\t0\n") != std::string::npos);
    io::PatternList pl;
    CHECK(pl.load(text) == 4 && pl.scenes() == 2 && pl.scene_begin(1) == 2);
    std::remove(list.c_str());
    ::rmdir(dir);
}

TEST(small_files_stay_resident_while_streaming) {
    ZpackOptions o;
    o.cache_bytes = 2 * BS;  // tiny general tier
    o.hot_bytes = 2 * BS;
    o.hot_file_max = BS;
    PEnv e(o);
    const std::string small = zt::synth(5000, 't', 35), big = zt::synth(16 * BS, 'm', 36);
    e.mem.put_file("sd/game/small.cfg", zt::pack(small, 3));
    e.mem.put_file("sd/game/big.bin", zt::pack(big, 3));
    const IVfs::Fd fs = e.open("sd/game/small.cfg"), fb = e.open("sd/game/big.bin");
    CHECK(e.read(fs, 0, 5000) == small);
    for (uint64_t off = 0; off < big.size(); off += BS) CHECK(e.read(fb, off, BS) == big.substr(size_t(off), BS));
    e.worker.wait_idle();
    const uint64_t decodes = e.z.stats().demand_decodes;
    CHECK(e.read(fs, 100, 200) == small.substr(100, 200));  // still cached: no decode
    CHECK(e.z.stats().demand_decodes == decodes);
    e.z.close(fs);
    e.z.close(fb);
}

TEST(cache_budget_shrinks_at_run_time) {
    ZpackOptions o;
    o.cache_bytes = 8 * BS;
    o.hot_bytes = 2 * BS;
    o.readahead_base = 0;  // demand decodes only
    PEnv e(o);
    const std::string big = zt::synth(8 * BS, 'k', 41);
    e.mem.put_file("sd/game/big.bin", zt::pack(big, 3));
    const IVfs::Fd fb = e.open("sd/game/big.bin");
    for (uint64_t off = 0; off < big.size(); off += BS) CHECK(e.read(fb, off + 1, 100) == big.substr(size_t(off) + 1, 100));
    CHECK(e.z.cache_budget(0) == 8 * BS);
    const uint64_t ev = e.z.stats().evictions;
    e.z.set_cache_budget(2 * BS, 0);  // the memory-budget owner shrinks it: the oldest blocks go at once
    CHECK(e.z.cache_budget(0) == 2 * BS && e.z.cache_budget(1) == 0);
    CHECK(e.z.stats().evictions >= ev + 6);
    const uint64_t decodes = e.z.stats().demand_decodes;
    CHECK(e.read(fb, 7 * BS + 5, 10) == big.substr(7 * BS + 5, 10));  // most recent block kept
    CHECK(e.z.stats().demand_decodes == decodes);
    CHECK(e.read(fb, 5, 10) == big.substr(5, 10));  // evicted: decoded again, same bytes
    CHECK(e.z.stats().demand_decodes == decodes + 1);
    e.z.close(fb);
}

TEST(readers_wait_for_a_block_in_flight_instead_of_decoding_twice) {
    // Four host threads stream the same file while the worker reads ahead: every block is decoded once per
    // residency, never twice at the same time, and the bytes match.
    ZpackOptions o;
    o.readahead_base = 4;
    o.readahead_max = 8;
    PEnv e(o);
    const std::string data = zt::synth(24 * BS, 'm', 37);
    e.mem.put_file("sd/game/shared.bin", zt::pack(data, 19));
    std::atomic<int> bad{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t)
        ts.emplace_back([&] {
            IVfs::Fd fd = 0;
            if (e.z.open("sd/game/shared.bin", false, false, false, fd) != VfsError::Ok) { ++bad; return; }
            for (uint64_t off = 0; off < data.size(); off += 64 * 1024) {
                std::string buf(64 * 1024, '\0');
                uint32_t got = 0;
                if (e.z.read(fd, off, &buf[0], 64 * 1024, got) != VfsError::Ok || got != 64 * 1024 ||
                    buf != data.substr(size_t(off), 64 * 1024))
                    ++bad;
            }
            e.z.close(fd);
        });
    for (auto& th : ts) th.join();
    e.worker.wait_idle();
    const ZpackStats s = e.z.stats();
    CHECK(bad.load() == 0);
    CHECK(s.errors == 0);
    CHECK(s.demand_decodes + s.prefetch_decodes <= 24 + s.evictions);  // no duplicate decodes beyond re-residency
}

TEST(destroying_or_stopping_with_read_ahead_queued_is_clean) {
    const std::string data = zt::synth(32 * BS, 'm', 38);
    for (int mode = 0; mode < 2; ++mode) {
        IoWorker* w = nullptr;
        {
            ZpackOptions o;
            o.readahead_base = 16;
            o.readahead_max = 16;
            PEnv e(o);
            w = &e.worker;
            e.mem.put_file("sd/game/q.bin", zt::pack(data, 19));
            const IVfs::Fd fd = e.open("sd/game/q.bin");
            CHECK(e.read(fd, 0, BS) == data.substr(0, BS));  // queues 16 blocks of read-ahead
            if (mode == 0) e.worker.stop();  // stop with work queued (and maybe one decode running)
            CHECK(e.read(fd, 5 * BS + 3, 10) == data.substr(5 * BS + 3, 10));  // reads still work, inline
            CHECK(e.z.stats().errors == 0);
            // mode 1: ZpackVfs is destroyed first (members in reverse order), the worker still busy: it waits.
        }
        (void)w;
    }
}

// ---- through the kernel file layer -------------------------------------------------------------------------------
namespace {
struct KEnv {
    MemVfs mem;
    ZpackVfs z{mem, {"sd/game"}, 8, nullptr};
    SchedStub sched;
    Kernel k;
    uint32_t scratch = 0, used = 0;
    KEnv() : k(kt::small_config(), z, sched) {
        k.diag.sink = [](Sev, const std::string&) {};
        k.diag.on_fatal = [](const std::string&) {};
        scratch = k.mm.alloc_pages(0x40000, MemKind::System, prot::READWRITE, "test scratch");
        mem.read_only_prefixes.push_back("sd/game");
    }
    uint32_t buf(uint32_t n) {
        used = (used + 15) & ~15u;
        const uint32_t va = scratch + used;
        used += n;
        k.mem.fill(va, 0, n);
        return va;
    }
    uint32_t oa(const std::string& s) {
        const uint32_t b = buf(uint32_t(s.size() + 1)), str = buf(8), va = buf(12);
        k.mem.write(b, s.data(), uint32_t(s.size()));
        k.mem.wr16(str, uint16_t(s.size()));
        k.mem.wr16(str + 2, uint16_t(s.size() + 1));
        k.mem.wr32(str + 4, b);
        k.mem.wr32(va, 0);
        k.mem.wr32(va + 4, str);
        k.mem.wr32(va + 8, 0x40);
        return va;
    }
};
}  // namespace

TEST(kernel_reads_containers_transparently) {
    KEnv e;
    const std::string data = zt::synth(2 * BS + 333, 'm', 21);
    e.mem.put_file("sd/game/default.xbe", "XBEH-synthetic");
    e.mem.put_file("sd/game/Media/Stage.dat", zt::pack(data, 3));
    Kernel& k = e.k;
    const uint32_t iosb = e.buf(8), ph = e.buf(4);
    const uint32_t R = fa::GENERIC_READ | fa::SYNCHRONIZE;
    CHECK(k.NtCreateFile(ph, R, e.oa("\\Device\\CdRom0\\media\\stage.dat"), iosb, 0, 0, 0, fa::OPEN, 0) ==
          st::SUCCESS);
    const uint32_t h = k.mem.rd32(ph);
    const uint32_t info = e.buf(24);
    CHECK(k.NtQueryInformationFile(h, iosb, info, 24, 5) == st::SUCCESS);  // FileStandardInformation
    CHECK(k.mem.rd64(info + 8) == data.size());                           // EndOfFile = original size
    const uint32_t n = 70000, b = e.buf(n), off = e.buf(8);
    k.mem.wr64(off, BS - 1000);  // spans blocks 0 and 1
    CHECK(k.NtReadFile(h, 0, 0, 0, iosb, b, n, off) == st::SUCCESS);
    CHECK(k.mem.rd32(iosb + 4) == n);
    std::string got(n, '\0');
    k.mem.read(b, &got[0], n);
    CHECK(got == data.substr(BS - 1000, n));
    k.mem.wr64(off, data.size() - 33);  // tail: short read at EOF
    CHECK(k.NtReadFile(h, 0, 0, 0, iosb, b, n, off) == st::SUCCESS);
    CHECK(k.mem.rd32(iosb + 4) == 33);
    CHECK(k.NtClose(h) == st::SUCCESS);
    CHECK(e.mem.open_count() == 0);
}

// RC13 open-cost counters: every header read is counted; an open while the container is still live is a live hit
// (no header read); a reopen after the last close reads the header again (the cost the keep cache will remove).
TEST(header_reads_and_live_hits_are_counted) {
    CountingVfs inner;
    Diag diag;
    diag.sink = [](Sev, const std::string&) {};
    ZpackVfs z(inner, {"sd/game"}, 8, &diag);
    inner.mem.put_file("sd/game/a.bin", zt::pack(zt::synth(300000, 'a'), 3));
    IVfs::Fd f1 = 0, f2 = 0, f3 = 0;
    CHECK(z.open("sd/game/a.bin", false, false, false, f1) == VfsError::Ok);
    const ZpackStats s1 = z.stats();
    CHECK(s1.header_reads == 1 && s1.live_hits == 0);
    CHECK(z.open("sd/game/a.bin", false, false, false, f2) == VfsError::Ok);  // still live: no header read
    const ZpackStats s2 = z.stats();
    CHECK(s2.header_reads == 1 && s2.live_hits == 1);
    CHECK(z.close(f1) == VfsError::Ok && z.close(f2) == VfsError::Ok);
    const uint64_t reads0 = inner.reads;
    CHECK(z.open("sd/game/a.bin", false, false, false, f3) == VfsError::Ok);  // after the last close: read again
    CHECK(z.stats().header_reads == 2 && inner.reads > reads0);
    CHECK(z.close(f3) == VfsError::Ok);
}

namespace {
std::string read_all(IVfs& v, const std::string& path) {
    IVfs::Fd fd = 0;
    if (v.open(path, false, false, false, fd) != VfsError::Ok) return "<open failed>";
    uint64_t n = 0;
    v.size(fd, n);
    std::string out(static_cast<size_t>(n), '\0');
    uint32_t got = 0;
    if (n) v.read(fd, 0, &out[0], static_cast<uint32_t>(n), got);
    v.close(fd);
    out.resize(got);
    return out;
}
}  // namespace

// RC13 (NGB_IO_HDR_KEEP): a reopen after the last close is a live hit (no header/table read, one backend open instead
// of two); a folder listing's probe seeds the cache; the bytes are those of the cache-off layer; the cap evicts the
// oldest; removing or renaming a path drops it.
TEST(header_keep_makes_reopen_a_live_hit_with_identical_bytes) {
    CountingVfs off_inner, on_inner;
    Diag diag;
    diag.sink = [](Sev, const std::string&) {};
    ZpackOptions on_opt;
    on_opt.readahead_base = on_opt.readahead_max = 0;
    on_opt.pattern_lookahead = 0;
    ZpackOptions off_opt = on_opt;
    on_opt.keep_headers = 3;
    ZpackVfs off(off_inner, {"sd/game"}, off_opt, &diag), on(on_inner, {"sd/game"}, on_opt, &diag);
    std::vector<std::string> data;
    for (int i = 0; i < 4; ++i) {
        data.push_back(zt::synth(200000 + 777 * i, static_cast<char>('a' + i)));
        for (auto* v : {&off_inner, &on_inner}) v->mem.put_file("sd/game/f" + std::to_string(i) + ".bin", zt::pack(data[i], 3));
    }
    for (auto* v : {&off_inner, &on_inner}) v->mem.put_file("sd/game/plain.txt", "plain");
    for (int round = 0; round < 3; ++round)
        for (int i = 0; i < 3; ++i) {
            const std::string p = "sd/game/f" + std::to_string(i) + ".bin";
            CHECK(read_all(on, p) == data[i]);
            CHECK(read_all(off, p) == data[i]);
        }
    CHECK(off.stats().header_reads == 9);  // off: every reopen reads the header again
    CHECK(on.stats().header_reads == 3);   // on: once per container
    CHECK(on.stats().live_hits == 6 && on.stats().kept == 3);
    CHECK(on_inner.opens < off_inner.opens && on_inner.reads < off_inner.reads);
    // The cap: a fourth container evicts the oldest, which then reads its header again.
    CHECK(read_all(on, "sd/game/f3.bin") == data[3]);
    CHECK(on.stats().kept == 3 && on.stats().header_reads == 4);
    CHECK(read_all(on, "sd/game/f0.bin") == data[0]);
    CHECK(on.stats().header_reads == 5);
    // A rename through the layer drops the kept container under the old name.
    CHECK(on.rename("sd/game/f1.bin", "sd/game/g1.bin") == VfsError::Ok);
    CHECK(read_all(on, "sd/game/g1.bin") == data[1]);
    IVfs::Fd fd = 0;
    CHECK(on.open("sd/game/f1.bin", false, false, false, fd) != VfsError::Ok);
    // Listing probes seed the cache: opening what was listed reads no header.
    CountingVfs l_inner;
    ZpackVfs l(l_inner, {"sd/game"}, on_opt, &diag);
    for (int i = 0; i < 3; ++i) l_inner.mem.put_file("sd/game/f" + std::to_string(i) + ".bin", zt::pack(data[i], 3));
    std::vector<VfsEntry> ls;
    CHECK(l.list_dir("sd/game", ls) == VfsError::Ok && ls.size() == 3);
    CHECK(l.stats().header_reads == 3);
    for (int i = 0; i < 3; ++i) CHECK(read_all(l, "sd/game/f" + std::to_string(i) + ".bin") == data[i]);
    CHECK(l.stats().header_reads == 3 && l.stats().live_hits == 3);
}

// RC13 NGB_IO_FAST_LIST: a name-only listing of the game tree probes nothing (the list_dir probe opened and read the
// header of every container: 217 in the console's game/ at boot).
TEST(list_names_probes_no_container) {
    CountingVfs inner;
    Diag diag;
    diag.sink = [](Sev, const std::string&) {};
    ZpackVfs z(inner, {"sd/game"}, 8, &diag);
    for (int i = 0; i < 10; ++i) inner.mem.put_file("sd/game/c" + std::to_string(i) + ".bin", zt::pack(zt::synth(9000, 'c'), 3));
    std::vector<std::string> n;
    CHECK(z.list_names("sd/game", n) == VfsError::Ok && n.size() == 10);
    CHECK(inner.opens == 0 && inner.reads == 0 && z.stats().header_reads == 0);
    std::vector<VfsEntry> e;
    CHECK(z.list_dir("sd/game", e) == VfsError::Ok && e.size() == 10 && z.stats().header_reads == 10);
    for (size_t i = 0; i < e.size(); ++i) CHECK(e[i].name == n[i]);
}

// RC13 open-sequence prefetch (NGB_IO_OPEN_PREFETCH): warm() reads a not-yet-opened container's header and its first
// block on the worker; the guest's open is then a live hit and its first read a cache hit, with the same bytes. No-op
// for plain files, outside the prefix, and without a worker.
TEST(warm_prepares_a_container_without_changing_its_bytes) {
    PEnv e;
    const std::string data = zt::synth(400000, 'w');
    e.mem.put_file("sd/game/w.bin", zt::pack(data, 3));
    e.mem.put_file("sd/game/plain.bin", "plain");
    e.mem.put_file("sd/other/x.bin", zt::pack(data, 3));
    e.z.warm("sd/game/w.bin", 1);
    e.z.warm("sd/game/plain.bin", 1);
    e.z.warm("sd/other/x.bin", 1);  // outside the sniffed prefix: ignored
    e.worker.wait_idle();
    const ZpackStats s0 = e.z.stats();
    CHECK(s0.warm_requests == 2 && s0.header_reads == 2);  // w.bin and plain.bin (read and found plain)
    e.z.warm("sd/game/plain.bin", 1);  // known plain now, and w.bin is kept: neither is read again
    e.z.warm("sd/game/w.bin", 1);
    e.worker.wait_idle();
    CHECK(e.z.stats().warm_requests == 2 && e.z.stats().header_reads == 2);
    const IVfs::Fd fd = e.open("sd/game/w.bin");
    const ZpackStats s1 = e.z.stats();
    CHECK(s1.header_reads == s0.header_reads && s1.live_hits == s0.live_hits + 1);
    CHECK(e.read(fd, 0, 1000) == data.substr(0, 1000));
    CHECK(e.z.stats().cache_hits > s1.cache_hits);  // block 0 was decoded ahead
    CHECK(e.z.close(fd) == VfsError::Ok);
    MemVfs m2;
    ZpackVfs nw(m2, {"sd/game"}, 8, nullptr);  // no worker
    m2.put_file("sd/game/w.bin", zt::pack(data, 3));
    nw.warm("sd/game/w.bin", 1);
    CHECK(nw.stats().warm_requests == 0 && nw.stats().header_reads == 0);
}

namespace {
// A backend that runs out of handles: opens fail with VfsError::Io (EMFILE on the POSIX backend) past `limit` open fds.
struct LimitedVfs final : IVfs {
    MemVfs mem;
    size_t limit = 4, open_now = 0;
    VfsError stat(const std::string& p, VfsStat& o) override { return mem.stat(p, o); }
    VfsError open(const std::string& p, bool w, bool c, bool t, Fd& fd) override {
        if (open_now >= limit) return VfsError::Io;
        const VfsError e = mem.open(p, w, c, t, fd);
        if (e == VfsError::Ok) ++open_now;
        return e;
    }
    VfsError close(Fd fd) override {
        const VfsError e = mem.close(fd);
        if (e == VfsError::Ok) --open_now;
        return e;
    }
    VfsError read(Fd fd, uint64_t off, void* d, uint32_t n, uint32_t& got) override { return mem.read(fd, off, d, n, got); }
    VfsError write(Fd fd, uint64_t off, const void* s, uint32_t n, uint32_t& put) override { return mem.write(fd, off, s, n, put); }
    VfsError size(Fd fd, uint64_t& o) override { return mem.size(fd, o); }
    VfsError truncate(Fd fd, uint64_t n) override { return mem.truncate(fd, n); }
    VfsError flush(Fd fd) override { return mem.flush(fd); }
    VfsError mkdir(const std::string& p) override { return mem.mkdir(p); }
    VfsError remove(const std::string& p) override { return mem.remove(p); }
    VfsError rename(const std::string& a, const std::string& b) override { return mem.rename(a, b); }
    VfsError list_dir(const std::string& p, std::vector<VfsEntry>& o) override { return mem.list_dir(p, o); }
    uint64_t free_bytes(const std::string& p) override { return mem.free_bytes(p); }
    uint64_t total_bytes(const std::string& p) override { return mem.total_bytes(p); }
};
}  // namespace

// RC14 (NGB_IO_HDR_KEEP on by default): when the backend runs out of handles, the keep cache gives its fds back and
// the open is retried, so keeping containers can never make an open fail that would have worked without it.
TEST(header_keep_gives_handles_back_when_the_backend_runs_out) {
    LimitedVfs inner;
    std::vector<std::string> warns;
    Diag diag;
    diag.sink = [&](Sev s, const std::string& m) { if (s == Sev::Warn) warns.push_back(m); };
    ZpackOptions o;
    o.readahead_base = o.readahead_max = 0;
    o.pattern_lookahead = 0;
    o.keep_headers = 8;
    ZpackVfs z(inner, {"sd/game"}, o, &diag);
    std::vector<std::string> data;
    for (int i = 0; i < 6; ++i) {
        data.push_back(zt::synth(150000 + 100 * i, static_cast<char>('k' + i)));
        inner.mem.put_file("sd/game/k" + std::to_string(i) + ".bin", zt::pack(data[i], 3));
    }
    for (int round = 0; round < 2; ++round)
        for (int i = 0; i < 6; ++i) CHECK(read_all(z, "sd/game/k" + std::to_string(i) + ".bin") == data[i]);
    CHECK(z.stats().keep_drops >= 1 && !warns.empty());
    CHECK(inner.open_now <= inner.limit);
}
