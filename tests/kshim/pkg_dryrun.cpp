// SPDX-License-Identifier: GPL-3.0-or-later
// Host dry run of the loader over a console package (`ngb package --verify --dry-run`, docs/FINAL_BUILD.md).
//
//     pkg_dryrun <app root> <path below D:\> ...      app root = <package>/switch-sd/switch/ngb-switch
//
// Opens each file the way the guest does: NtCreateFile on "\Device\CdRom0\<path>" in the kernel shim, which maps the
// drive with platform::map_xbox_path to <root>/game, resolves the case against the real directory, and reads through
// ZpackVfs (zpack containers decoded block by block, every block CRC-checked) over the POSIX backend, then reads each
// file to the end (or head, middle and tail of a very large one). Prints one line per file:
//     OK <path> size=<original size> read=<bytes read> crc32=<hex of everything read, or -> when only parts were read>
//     FAIL <path> <reason>
// Exit 0 when every file opened and read, 1 otherwise, 2 on usage. Reads only the files named; no game data is
// printed (sizes and a CRC). Not the Switch backend (libnx file calls), but the same shim code above it.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "kernel.hpp"
#include "posix_vfs.hpp"
#include "sched_stub.hpp"
#include "zpack_vfs.hpp"

using namespace ngb::kshim;

namespace {

constexpr uint32_t kChunk = 1u << 20;
constexpr uint64_t kWholeMax = 256ull << 20;  // larger files: first, middle and last 4 MiB only
constexpr uint64_t kPart = 4ull << 20;

struct Guest {
    PosixVfs posix;
    ZpackVfs z;
    SchedStub sched;
    Kernel k;
    uint32_t scratch = 0, used = 0;
    static KernelConfig config(const std::string& root) {
        KernelConfig c;
        c.window = 16u << 20;
        c.ram = 8u << 20;
        c.roots.root = root;
        c.roots.title_id = "00000000";
        return c;
    }
    explicit Guest(const std::string& root)
        : z(posix, {root + "/game"}, 8, nullptr), k(config(root), z, sched) {
        posix.read_only_prefixes.push_back(root + "/game");
        k.diag.sink = [](Sev, const std::string&) {};
        k.diag.on_fatal = [](const std::string&) {};
        scratch = k.mm.alloc_pages(2 * kChunk + 0x10000, MemKind::System, prot::READWRITE, "dry run scratch");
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
        k.mem.wr32(va + 8, 0x40);  // OBJ_CASE_INSENSITIVE
        return va;
    }
};

bool read_at(Guest& g, uint32_t h, uint64_t off, uint32_t len, uint32_t iosb, uint32_t b, uint32_t offp,
             std::string& chunk, std::string& why) {
    g.k.mem.wr64(offp, off);
    const NTSTATUS s = g.k.NtReadFile(h, 0, 0, 0, iosb, b, len, offp);
    if (s != st::SUCCESS) {
        char m[96];
        std::snprintf(m, sizeof m, "read at offset %llu failed (status 0x%08X)", (unsigned long long)off, (unsigned)s);
        why = m;
        return false;
    }
    const uint32_t got = g.k.mem.rd32(iosb + 4);
    chunk.assign(got, '\0');
    if (got) g.k.mem.read(b, &chunk[0], got);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: pkg_dryrun <app root> <path below D:\\> ...\n");
        return 2;
    }
    std::string root = argv[1];
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    Guest g(root);
    int bad = 0;
    for (int i = 2; i < argc; ++i) {
        std::string rel = argv[i];
        for (char& c : rel)
            if (c == '/') c = '\\';
        const std::string name = "\\Device\\CdRom0\\" + rel;
        g.used = 0;
        const uint32_t iosb = g.buf(8), ph = g.buf(4), info = g.buf(24), offp = g.buf(8), b = g.buf(kChunk);
        std::string why;
        NTSTATUS s = g.k.NtCreateFile(ph, fa::GENERIC_READ | fa::SYNCHRONIZE, g.oa(name), iosb, 0, 0, 0, fa::OPEN, 0);
        if (s != st::SUCCESS) {
            std::printf("FAIL %s open failed (status 0x%08X)\n", rel.c_str(), (unsigned)s);
            ++bad;
            continue;
        }
        const uint32_t h = g.k.mem.rd32(ph);
        uint64_t size = 0;
        if (g.k.NtQueryInformationFile(h, iosb, info, 24, 5) == st::SUCCESS) size = g.k.mem.rd64(info + 8);
        std::vector<std::pair<uint64_t, uint64_t>> spans;  // offset, length
        const bool whole = size <= kWholeMax;
        if (whole) {
            spans.push_back({0, size});
        } else {
            spans = {{0, kPart}, {size / 2, kPart}, {size - kPart, kPart}};
        }
        uint32_t crc = 0;
        uint64_t total = 0;
        std::string chunk;
        bool ok = true;
        for (auto& sp : spans) {
            for (uint64_t o = sp.first; o < sp.first + sp.second && ok; o += kChunk) {
                const uint32_t want = uint32_t(std::min<uint64_t>(kChunk, sp.first + sp.second - o));
                if (!read_at(g, h, o, want, iosb, b, offp, chunk, why)) {
                    ok = false;
                } else if (chunk.size() != want) {
                    why = "short read at offset " + std::to_string(o);
                    ok = false;
                } else {
                    crc = zpack::crc32(chunk.data(), chunk.size(), crc);
                    total += chunk.size();
                }
            }
        }
        g.k.NtClose(h);
        if (!ok) {
            std::printf("FAIL %s %s\n", rel.c_str(), why.c_str());
            ++bad;
        } else if (whole) {
            std::printf("OK %s size=%llu read=%llu crc32=%08x\n", rel.c_str(), (unsigned long long)size,
                        (unsigned long long)total, (unsigned)crc);
        } else {
            std::printf("OK %s size=%llu read=%llu crc32=-\n", rel.c_str(), (unsigned long long)size,
                        (unsigned long long)total);
        }
    }
    return bad ? 1 : 0;
}
