// SPDX-License-Identifier: GPL-3.0-or-later
// ArchiveVfs (NGBA v1 multi-part archive): index lookup, case-insensitivity, listing, reads across part boundaries,
// zpack containers inside the archive read through ZpackVfs, the kernel file layer on top, and each first-boot failure
// message. The archive is built here with a tiny writer (part size 4096 so entries span parts). Synthetic data only.
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <fstream>

#include "archive_vfs.hpp"
#include "kshim_test.hpp"
#include "posix_vfs.hpp"
#include "zpack_vfs.hpp"
#include "zpack_writer.hpp"

using namespace ngb::kshim;

namespace {

struct Item {
    std::string path, bytes;
    bool zpack = false;
};

void le(std::string& s, uint64_t v, int n) {
    for (int i = 0; i < n; ++i) s += char(v >> (8 * i));
}

// The logical stream per the spec: header, 4096-aligned entries, index.
std::string build_stream(const std::vector<Item>& items, uint64_t part_size) {
    std::string data(64, '\0');
    std::string index;
    for (const Item& it : items) {
        while (data.size() % 4096) data += '\0';
        le(index, data.size(), 8);
        le(index, it.bytes.size(), 8);
        le(index, it.path.size(), 2);
        le(index, it.zpack ? 1 : 0, 2);
        le(index, 0, 4);
        index += it.path;
        data += it.bytes;
    }
    const uint64_t index_off = data.size();
    data += index;
    std::string h = "NGBA";
    le(h, 1, 2);
    le(h, 64, 2);
    le(h, items.size(), 4);
    le(h, data.size(), 8);
    le(h, index_off, 8);
    le(h, index.size(), 4);
    le(h, ngba::crc32(index.data(), index.size()), 4);
    le(h, part_size, 8);
    h.append(16, '\0');
    le(h, ngba::crc32(h.data(), 60), 4);
    std::memcpy(&data[0], h.data(), 64);
    return data;
}

struct Dir {
    std::string path;
    Dir() {
        char t[] = "/tmp/ngb-archive-XXXXXX";
        path = mkdtemp(t);
    }
    ~Dir() {
        if (DIR* d = opendir(path.c_str())) {
            while (dirent* e = readdir(d))
                if (e->d_name[0] != '.') unlink((path + "/" + e->d_name).c_str());
            closedir(d);
        }
        rmdir(path.c_str());
    }
    void put(const std::string& name, const std::string& bytes) {
        std::ofstream(path + "/" + name, std::ios::binary) << bytes;
    }
    // Writes the stream as parts of part_size.
    void put_parts(const std::string& stream, uint64_t part_size) {
        unsigned n = 1;
        for (uint64_t o = 0; o < stream.size(); o += part_size, ++n) put(ngba::part_name(n), stream.substr(o, part_size));
    }
};

std::vector<Item> sample() {
    std::vector<Item> v;
    v.push_back({"default.xbe", zt::synth(9000, 'r', 1), false});
    v.push_back({"Media/Stage.dat", zt::synth(5000, 'm', 2), false});
    v.push_back({"Media/Sub/Deep.bin", zt::synth(100, 'r', 3), false});
    return v;
}

std::string read_all(IVfs& v, const std::string& path, uint64_t off, uint32_t len, VfsError* err = nullptr) {
    IVfs::Fd fd = 0;
    VfsError e = v.open(path, false, false, false, fd);
    std::string out;
    if (e == VfsError::Ok) {
        out.assign(len, '\0');
        uint32_t got = 0;
        e = v.read(fd, off, &out[0], len, got);
        out.resize(got);
        v.close(fd);
    }
    if (err) *err = e;
    return out;
}

}  // namespace

TEST(crc32_check_value) {
    CHECK(ngba::crc32("123456789", 9) == 0xCBF43926u);
    CHECK(ngba::with_commas(2147483648ull) == "2,147,483,648");
    CHECK(ngba::part_name(7) == "game.zpk.007");
}

TEST(layout_detection) {
    Dir d;
    CHECK(ngba::detect_layout(d.path) == ngba::Layout::None);
    d.put("game.zpk.001", "x");
    CHECK(ngba::detect_layout(d.path) == ngba::Layout::Archive);
    mkdir((d.path + "/game").c_str(), 0777);
    CHECK(ngba::detect_layout(d.path) == ngba::Layout::Tree);  // game/ wins
    rmdir((d.path + "/game").c_str());
}

TEST(lookup_case_listing_and_cross_part_reads) {
    Dir d;
    const auto items = sample();
    d.put_parts(build_stream(items, 4096), 4096);
    PosixVfs posix;
    ArchiveVfs a(posix, d.path + "/game");
    CHECK(a.open_archive(d.path).empty());
    CHECK(a.entry_count() == 3);
    const std::string g = d.path + "/game/";
    VfsStat st;
    CHECK(a.stat(g + "DEFAULT.XBE", st) == VfsError::Ok && !st.is_dir && st.size == 9000 && st.read_only);
    CHECK(a.stat(g + "media/SUB", st) == VfsError::Ok && st.is_dir);
    CHECK(a.stat(g + "nothing", st) == VfsError::NotFound);
    CHECK(a.stat(d.path + "/saves", st) == VfsError::NotFound);  // passes to the inner backend
    // Whole file and a read spanning several 4096-byte parts.
    CHECK(read_all(a, g + "default.xbe", 0, 9000) == items[0].bytes);
    CHECK(read_all(a, g + "MEDIA/stage.dat", 4000, 900) == items[1].bytes.substr(4000, 900));
    for (uint64_t off : {0ull, 4095ull, 4096ull, 8191ull})
        CHECK(read_all(a, g + "default.xbe", off, 5000) == items[0].bytes.substr(off, 5000));
    CHECK(read_all(a, g + "default.xbe", 8990, 100) == items[0].bytes.substr(8990));  // short read at the end
    CHECK(read_all(a, g + "default.xbe", 9000, 10).empty());
    std::vector<VfsEntry> l;
    CHECK(a.list_dir(g + "media", l) == VfsError::Ok && l.size() == 2);
    CHECK(a.list_dir(d.path + "/game", l) == VfsError::Ok && l.size() == 2);  // default.xbe, Media
    CHECK(a.list_dir(g + "default.xbe", l) == VfsError::NotDir);
    // Read-only.
    IVfs::Fd fd = 0;
    CHECK(a.open(g + "default.xbe", true, false, false, fd) == VfsError::ReadOnly);
    CHECK(a.open(g + "new.bin", true, true, false, fd) == VfsError::ReadOnly);
    CHECK(a.mkdir(g + "x") == VfsError::ReadOnly);
    CHECK(a.remove(g + "default.xbe") == VfsError::ReadOnly);
    CHECK(a.rename(g + "default.xbe", g + "y") == VfsError::ReadOnly);
    // Writes outside the game folder reach the backend.
    CHECK(a.mkdir(d.path + "/saves") == VfsError::Ok);
    rmdir((d.path + "/saves").c_str());
}

TEST(zpack_container_inside_archive) {
    Dir d;
    const std::string data = zt::synth(300000, 'm', 5);
    std::vector<Item> items = {{"default.xbe", "XBEH-synthetic", false}, {"Media/Big.dat", zt::pack(data, 3), true}};
    d.put_parts(build_stream(items, 4096), 4096);
    PosixVfs posix;
    ArchiveVfs a(posix, d.path + "/game");
    CHECK(a.open_archive(d.path).empty());
    Diag diag;
    diag.sink = [](Sev, const std::string&) {};
    ZpackVfs z(a, {d.path + "/game"}, 8, &diag);
    const std::string p = d.path + "/game/media/big.dat";
    VfsStat st;
    CHECK(z.stat(p, st) == VfsError::Ok && st.size == data.size());
    CHECK(read_all(z, p, 0, uint32_t(data.size())) == data);
    CHECK(read_all(z, p, 131000, 3000) == data.substr(131000, 3000));
}

// ADR 0034 3.7: a v2 variant and its base stored as two NGBA entries; the base path in the variant's base table is
// resolved through the archive index (case-insensitively), PosixVfs -> ArchiveVfs -> ZpackVfs.
TEST(archive_vfs_serves_v2_with_base_in_archive) {
    Dir d;
    std::string base, var;
    for (uint32_t k = 0; k < 4 * 64; ++k) {  // a "movie" and its variant: every 4th 2 KiB pack differs
        const std::string v = zt::synth(2048, 'r', 1000 + k);
        base += k % 4 == 3 ? zt::synth(2048, 'r', 5000 + k) : v;
        var += k % 4 == 3 ? zt::synth(2048, 'r', 9000 + k) : v;
    }
    const auto c = zt::pack_v2({{"movie/a.sfd", base}, {"movie/b.sfd", var}});
    std::vector<Item> items = {{"default.xbe", "XBEH-synthetic", false},
                               {"Movie/A.SFD", c.at("movie/a.sfd"), true},
                               {"Movie/b.sfd", c.at("movie/b.sfd"), true}};
    d.put_parts(build_stream(items, 4096), 4096);
    PosixVfs posix;
    ArchiveVfs a(posix, d.path + "/game");
    CHECK(a.open_archive(d.path).empty());
    Diag diag;
    diag.sink = [](Sev, const std::string&) {};
    ZpackVfs z(a, {d.path + "/game"}, 8, &diag);
    const std::string g = d.path + "/game/";
    VfsStat st;
    CHECK(z.stat(g + "movie/b.sfd", st) == VfsError::Ok && st.size == var.size());
    CHECK(read_all(z, g + "movie/b.sfd", 0, uint32_t(var.size())) == var);
    CHECK(read_all(z, g + "movie/a.sfd", 0, uint32_t(base.size())) == base);
    CHECK(z.stats().ref_decodes > 0);
    CHECK(z.stats().errors == 0);
}

TEST(kernel_file_layer_reads_archive) {
    Dir d;
    const auto items = sample();
    d.put_parts(build_stream(items, 4096), 4096);
    PosixVfs posix;
    ArchiveVfs a(posix, d.path + "/game");
    CHECK(a.open_archive(d.path).empty());
    KernelConfig c = kt::small_config();
    c.roots.root = d.path;
    SchedStub sched;
    Kernel k(c, a, sched);
    k.diag.sink = [](Sev, const std::string&) {};
    const uint32_t scratch = k.mm.alloc_pages(0x20000, MemKind::System, prot::READWRITE, "t");
    uint32_t used = 0;
    auto buf = [&](uint32_t n) { used = (used + 15) & ~15u; uint32_t v = scratch + used; used += n; return v; };
    const std::string nm = "\\Device\\CdRom0\\media\\STAGE.dat";
    const uint32_t b = buf(uint32_t(nm.size() + 1)), str = buf(8), oa = buf(12), iosb = buf(8), ph = buf(4);
    k.mem.write(b, nm.data(), uint32_t(nm.size()));
    k.mem.wr16(str, uint16_t(nm.size()));
    k.mem.wr16(str + 2, uint16_t(nm.size() + 1));
    k.mem.wr32(str + 4, b);
    k.mem.wr32(oa + 4, str);
    k.mem.wr32(oa + 8, 0x40);
    CHECK(k.NtCreateFile(ph, fa::GENERIC_READ | fa::SYNCHRONIZE, oa, iosb, 0, 0, 0, fa::OPEN, 0) == st::SUCCESS);
    const uint32_t h = k.mem.rd32(ph), dst = buf(5000), off = buf(8);
    k.mem.wr64(off, 0);
    CHECK(k.NtReadFile(h, 0, 0, 0, iosb, dst, 5000, off) == st::SUCCESS);
    CHECK(k.mem.rd32(iosb + 4) == 5000);
    std::string got(5000, '\0');
    k.mem.read(dst, &got[0], 5000);
    CHECK(got == items[1].bytes);
    CHECK(k.NtClose(h) == st::SUCCESS);
}

TEST(first_boot_failures_name_the_file) {
    const auto items = sample();
    const std::string stream = build_stream(items, 4096);
    PosixVfs posix;
    auto open = [&](Dir& d) { ArchiveVfs a(posix, d.path + "/game"); return a.open_archive(d.path); };
    {   // no parts at all
        Dir d;
        CHECK(open(d) == "game.zpk.001 is missing: upload it again");
    }
    {   // missing middle part
        Dir d;
        d.put_parts(stream, 4096);
        unlink((d.path + "/game.zpk.002").c_str());
        CHECK(open(d) == "game.zpk.002 is missing (expected 4,096 bytes): upload it again");
    }
    {   // truncated middle part
        Dir d;
        d.put_parts(stream, 4096);
        d.put("game.zpk.002", std::string(1000, 'x'));
        CHECK(open(d) == "game.zpk.002 is 1,000 bytes, expected 4,096: upload it again");
    }
    {   // truncated last part
        Dir d;
        d.put_parts(stream, 4096);
        const unsigned last = unsigned((stream.size() + 4095) / 4096);
        const uint64_t want = stream.size() - uint64_t(last - 1) * 4096;
        d.put(ngba::part_name(last), std::string(want - 1, 'x'));
        CHECK(open(d) == ngba::part_name(last) + " is " + ngba::with_commas(want - 1) + " bytes, expected " +
                             ngba::with_commas(want) + ": upload it again");
    }
    {   // bad header magic / header CRC / tiny first part
        Dir d;
        std::string s = stream;
        s[0] = 'X';
        d.put_parts(s, 4096);
        CHECK(open(d).find("game.zpk.001 has a bad header") == 0);
        Dir d2;
        s = stream;
        s[10] ^= 1;  // entry_count: header CRC no longer matches
        d2.put_parts(s, 4096);
        CHECK(open(d2).find("game.zpk.001 has a bad header (checksum mismatch)") == 0);
        Dir d3;
        d3.put("game.zpk.001", "short");
        CHECK(open(d3) == "game.zpk.001 is 5 bytes, too small for the 64-byte archive header: upload it again");
    }
    {   // bad index CRC: flip a byte in the index (same size, so only the CRC catches it)
        Dir d;
        std::string s = stream;
        s[s.size() - 3] ^= 0x55;
        d.put_parts(s, 4096);
        const std::string r = open(d);
        CHECK(r.find(" holds a bad index (checksum mismatch): upload it again") != std::string::npos);
        CHECK(r.find("game.zpk.") == 0);
    }
}

// RC13 NGB_IO_FAST_LIST: list_names returns list_dir's names in list_dir's order, on the POSIX backend (readdir
// only), through the archive (its own folders and pass-through) and through ZpackVfs (no container probe).
TEST(list_names_matches_list_dir_names) {
    Dir d;
    const auto items = sample();
    d.put_parts(build_stream(items, 4096), 4096);
    for (int i = 0; i < 12; ++i) d.put("loose" + std::to_string(i) + ".bin", "x");
    PosixVfs posix;
    auto names_of = [](const std::vector<VfsEntry>& e) {
        std::vector<std::string> n;
        for (const auto& x : e) n.push_back(x.name);
        return n;
    };
    std::vector<VfsEntry> e;
    std::vector<std::string> n;
    CHECK(posix.list_dir(d.path, e) == VfsError::Ok && posix.list_names(d.path, n) == VfsError::Ok);
    CHECK(n == names_of(e) && n.size() >= 12);
    CHECK(posix.list_names(d.path + "/nothing", n) == posix.list_dir(d.path + "/nothing", e));
    ArchiveVfs a(posix, d.path + "/game");
    CHECK(a.open_archive(d.path).empty());
    for (const std::string& p : {d.path, d.path + "/game", d.path + "/game/media"}) {
        CHECK(a.list_dir(p, e) == VfsError::Ok && a.list_names(p, n) == VfsError::Ok);
        CHECK(n == names_of(e));
    }
    ZpackVfs z(a, {d.path + "/game"}, 8, nullptr);
    for (const std::string& p : {d.path, d.path + "/game", d.path + "/game/media"}) {
        CHECK(z.list_names(p, n) == VfsError::Ok);
        CHECK(z.list_dir(p, e) == VfsError::Ok && n == names_of(e));
    }
    rmdir((d.path + "/game").c_str());
}

// RC15 NGB_IO_OPEN_HINT: PosixVfs::open_known gives open()'s results: a known file opens without a stat and reads the
// same; a read-only path refuses a write; a directory takes open()'s path; a file that vanished after its stat gets
// open()'s answer, not the raw host error.
TEST(posix_open_known_matches_open) {
    Dir d;
    d.put("a.bin", "hello");
    PosixVfs posix;
    const std::string p = d.path + "/a.bin";
    VfsStat st;
    CHECK(posix.stat(p, st) == VfsError::Ok && !st.is_dir);
    IVfs::Fd f1 = 0, f2 = 0;
    CHECK(posix.open(p, false, false, false, f1) == VfsError::Ok);
    CHECK(posix.open_known(p, false, false, false, st, f2) == VfsError::Ok);
    char a[8] = {}, b[8] = {};
    uint32_t ga = 0, gb = 0;
    CHECK(posix.read(f1, 0, a, 5, ga) == VfsError::Ok && posix.read(f2, 0, b, 5, gb) == VfsError::Ok);
    CHECK(ga == 5 && gb == 5 && std::memcmp(a, b, 5) == 0);
    posix.close(f1);
    posix.close(f2);
    posix.read_only_prefixes.push_back(d.path);
    CHECK(posix.open_known(p, true, false, false, st, f2) == posix.open(p, true, false, false, f1));
    posix.read_only_prefixes.clear();
    VfsStat dst;
    CHECK(posix.stat(d.path, dst) == VfsError::Ok && dst.is_dir);
    CHECK(posix.open_known(d.path, false, false, false, dst, f2) == VfsError::Ok);
    CHECK(posix.read(f2, 0, a, 1, ga) == VfsError::IsDir);  // a directory handle, as open() makes
    posix.close(f2);
    unlink(p.c_str());  // gone after the stat: the hint is stale
    CHECK(posix.open_known(p, false, false, false, st, f2) == posix.open(p, false, false, false, f1));
    CHECK(posix.open(p, false, false, false, f1) == VfsError::NotFound);
}
