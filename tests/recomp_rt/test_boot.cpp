// SPDX-License-Identifier: GPL-3.0-or-later
// Host test of the boot sequence (src/recomp_rt/rt_boot.cpp, ADR 0023) on a synthetic XBE written here and the
// synthetic lift fixture: guest space, XBE load (headers + preload sections), thunk binding, the entry point started
// as a guest thread on the real scheduler, a kernel call through the thunk table, and the run stopping at the first
// unimplemented kernel service with our export name. Also the POSIX file backend and the XBE parser's error paths.
// Every byte is authored here (same layout as tools/tests/synthetic_xbe.py); no game data.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <sys/stat.h>
#include <vector>

#include "../platform/check.hpp"
#include "exports.hpp"
#include "guest_space.hpp"
#include "posix_vfs.hpp"
#include "rt_boot.hpp"
#include "xbe_image.hpp"

extern "C" {
#include "fixture_types.h"
}

using namespace ngb;

namespace {
constexpr uint32_t kBase = 0x00010000, kText = 0x00011000;

void put32(std::vector<uint8_t>& b, size_t off, uint32_t v) { std::memcpy(b.data() + off, &v, 4); }

// Headers (0x400) + .text (0x200 raw, zeros: the fixture's C functions stand in for it) + .rdata (thunks) +
// a non-preload section left for XeLoadSection.
std::vector<uint8_t> synthetic_xbe(uint32_t ord0, uint32_t ord1) {
    std::vector<uint8_t> b(0x800, 0);
    std::memcpy(b.data(), "XBEH", 4);
    put32(b, 0x104, kBase);
    put32(b, 0x108, 0x400);
    put32(b, 0x10C, 0x4000);  // image size
    put32(b, 0x110, 0x178);
    put32(b, 0x118, kBase + 0x178);  // certificate
    put32(b, 0x11C, 3);              // sections
    put32(b, 0x120, kBase + 0x348);
    put32(b, 0x128, FX_VA_BOOT ^ 0xA8FC57ABu);    // retail entry key
    put32(b, 0x158, FX_VA_THUNKS ^ 0x5B6D40B6u);  // retail thunk key
    put32(b, 0x178, 0x1D0);
    put32(b, 0x178 + 8, 0x4E470002);  // invented title id
    auto sect = [&](int i, uint32_t flags, uint32_t va, uint32_t vsize, uint32_t raw, uint32_t rsize) {
        const size_t o = 0x348 + size_t(i) * 56;
        put32(b, o, flags);
        put32(b, o + 4, va);
        put32(b, o + 8, vsize);
        put32(b, o + 0xC, raw);
        put32(b, o + 0x10, rsize);
    };
    sect(0, 0x2 | 0x4, kText, 0x1000, 0x400, 0x200);  // preload | executable
    sect(1, 0x2, FX_VA_THUNKS, 0x100, 0x600, 0x10);   // preload
    sect(2, 0x0, 0x00013000, 0x800, 0x700, 0x100);   // not preloaded
    put32(b, 0x600, 0x80000000u | ord0);
    put32(b, 0x604, 0x80000000u | ord1);
    b[0x700] = 0xAB;
    return b;
}

std::string temp_dir() {
    char t[] = "/tmp/ngb-boot-test-XXXXXX";
    const char* d = mkdtemp(t);
    return d ? d : "";
}

void write_file(const std::string& p, const std::vector<uint8_t>& b) {
    FILE* f = std::fopen(p.c_str(), "wb");
    if (!f) return;
    std::fwrite(b.data(), 1, b.size(), f);
    std::fclose(f);
}
}  // namespace

TEST(xbe_parse) {
    kshim::XbeInfo info;
    std::string err;
    CHECK(kshim::parse_xbe(synthetic_xbe(126, 25), info, err));
    CHECK(info.base == kBase && info.entry == FX_VA_BOOT && info.thunk == FX_VA_THUNKS && !info.debug_keys);
    CHECK(info.sections.size() == 3 && info.code_lo == kText && info.code_hi == kText + 0x1000);
    CHECK(info.title_id == 0x4E470002);
    std::vector<uint8_t> bad = synthetic_xbe(126, 25);
    bad[0] = 'Y';
    CHECK(!kshim::parse_xbe(bad, info, err) && !err.empty());
    bad = synthetic_xbe(126, 25);
    put32(bad, 0x128, 0x12345678);  // entry decodes outside the image with both keys
    CHECK(!kshim::parse_xbe(bad, info, err));
    bad = synthetic_xbe(126, 25);
    put32(bad, 0x348 + 0xC, 0x10000);  // raw data past the end of the file
    CHECK(!kshim::parse_xbe(bad, info, err));
    bad = synthetic_xbe(126, 25);
    put32(bad, 0x348 + 8, 0xFFFFFFF0u);  // section vsize runs past the image (and would wrap 32 bits)
    CHECK(!kshim::parse_xbe(bad, info, err));
    bad = synthetic_xbe(126, 25);
    put32(bad, 0x348 + 4, 0x80000000u);  // section placed outside the image span
    CHECK(!kshim::parse_xbe(bad, info, err));
    bad = synthetic_xbe(126, 25);
    put32(bad, 0x10C, 0x200);  // image smaller than the headers
    CHECK(!kshim::parse_xbe(bad, info, err));
}

TEST(guest_space_alias) {
    if (!mem::GuestSpace::supported()) return;
    mem::GuestSpace s;
    CHECK(s.reserve(16u << 20, 8u << 20));
    s.base()[0x100000] = 0x5A;
    CHECK(s.base()[0x80000000ull + 0x100000] == 0x5A);  // same physical page through the kernel alias
    s.base()[0x80000000ull + 0x110000] = 0x77;
    CHECK(s.base()[0x110000] == 0x77);
    // Low physical memory stays reachable through the alias while the VA NULL guard is unmapped; the kernel image
    // range is separate memory (ADR 0023).
    s.base()[0x80000000ull + 0x100] = 0x11;
    CHECK(s.base()[0x80000000ull + 0x100] == 0x11);
    s.base()[0x80000000ull + 0x20000] = 0x22;
    CHECK(s.base()[0x20000] != 0x22);
}

TEST(xbe_read_matches_and_game_has_no_time_limit) {
    const std::string d = temp_dir();
    CHECK(!d.empty());
    std::vector<uint8_t> src(300000);
    for (size_t i = 0; i < src.size(); i++) src[i] = uint8_t(i * 131u + (i >> 8));
    const std::string p = d + "/x.bin";
    FILE* f = std::fopen(p.c_str(), "wb");
    CHECK(f != nullptr);
    std::fwrite(src.data(), 1, src.size(), f);
    std::fclose(f);
    std::vector<uint8_t> got = {1, 2, 3};
    CHECK(ngb::boot::read_file_bytes(p, got));
    CHECK(got == src);
    CHECK(!ngb::boot::read_file_bytes(d + "/missing.bin", got));
    CHECK(ngb::boot::game_time_limit_ns(nullptr) == -1);
    CHECK(ngb::boot::game_time_limit_ns("") == -1);
    CHECK(ngb::boot::game_time_limit_ns("junk") == -1);
    CHECK(ngb::boot::game_time_limit_ns("0") == -1);
    CHECK(ngb::boot::game_time_limit_ns("2500") == 2'500'000'000ll);
}

TEST(posix_vfs) {
    const std::string d = temp_dir();
    CHECK(!d.empty());
    kshim::PosixVfs v;
    v.read_only_prefixes.push_back(d + "/game");
    CHECK(v.mkdir(d + "/game") == kshim::VfsError::ReadOnly);
    ::mkdir((d + "/game").c_str(), 0755);
    write_file(d + "/game/a.bin", {1, 2, 3, 4});
    kshim::IVfs::Fd fd = 0;
    CHECK(v.open(d + "/game/a.bin", false, false, false, fd) == kshim::VfsError::Ok);
    uint8_t buf[8] = {};
    uint32_t got = 0;
    CHECK(v.read(fd, 1, buf, 8, got) == kshim::VfsError::Ok && got == 3 && buf[0] == 2);
    uint64_t sz = 0;
    CHECK(v.size(fd, sz) == kshim::VfsError::Ok && sz == 4);
    CHECK(v.write(fd, 0, buf, 1, got) == kshim::VfsError::ReadOnly);
    CHECK(v.close(fd) == kshim::VfsError::Ok && v.close(fd) == kshim::VfsError::BadHandle);
    CHECK(v.open(d + "/game/a.bin", true, false, false, fd) == kshim::VfsError::ReadOnly);
    CHECK(v.open(d + "/game/missing", false, false, false, fd) == kshim::VfsError::NotFound);
    CHECK(v.open(d + "/nodir/x", false, false, false, fd) == kshim::VfsError::ParentNotFound);
    CHECK(v.mkdir(d + "/saves") == kshim::VfsError::Ok);
    CHECK(v.open(d + "/saves/s.dat", true, true, true, fd) == kshim::VfsError::Ok);
    CHECK(v.write(fd, 0, "xyz", 3, got) == kshim::VfsError::Ok && got == 3);
    CHECK(v.truncate(fd, 2) == kshim::VfsError::Ok && v.size(fd, sz) == kshim::VfsError::Ok && sz == 2);
    CHECK(v.close(fd) == kshim::VfsError::Ok);
    std::vector<kshim::VfsEntry> es;
    CHECK(v.list_dir(d + "/saves", es) == kshim::VfsError::Ok && es.size() == 1 && es[0].name == "s.dat");
    CHECK(v.rename(d + "/saves/s.dat", d + "/saves/t.dat") == kshim::VfsError::Ok);
    CHECK(v.remove(d + "/saves") == kshim::VfsError::NotEmpty);
    CHECK(v.remove(d + "/saves/t.dat") == kshim::VfsError::Ok && v.remove(d + "/saves") == kshim::VfsError::Ok);
    CHECK(v.opens() == 2 && v.open_count() == 0);
    CHECK(v.total_bytes(d) > 0);
    ::unlink((d + "/game/a.bin").c_str());
    ::rmdir((d + "/game").c_str());
    ::rmdir(d.c_str());
}

// Last: rt_boot leaves its runtime in place (the entry thread is parked at the unimplemented service).
TEST(z_boot_to_first_unimplemented) {
    const std::string d = temp_dir();
    ::mkdir((d + "/game").c_str(), 0755);
    write_file(d + "/game/default.xbe", synthetic_xbe(126, 25));  // KeQueryPerformanceCounter, then a TRACE export
    boot::BootOptions o;
    o.xbe_path = d + "/game/default.xbe";
    o.root = d;
    o.time_limit_ns = 1'000'000'000;
    o.window = 16u << 20;
    o.fault_handler = false;  // the MMIO fault path has its own tests (tests/platform/mem)
    std::vector<std::string> log;
    o.log = [&](const std::string& m) { log.push_back(m); };
    boot::BootReport r;
    CHECK(boot::run(o, r) == 0);
    std::printf("  %s\n", boot::format_report(r).c_str());
    CHECK(r.stage == "stopped");
    CHECK(r.end == "unimplemented");
    CHECK(r.first_unimplemented == kshim::export_name(25));
    CHECK(r.bound_slots == 2);
    CHECK(r.distinct_exports == 1 && r.exports_reached.size() == 1 &&
          r.exports_reached[0] == kshim::export_name(126));
    CHECK(r.threads_created == 1);
    CHECK(r.guest_space == mem::GuestSpace::supported());
    CHECK(r.icall_misses == 0);
#if defined(NGB_PERF) && NGB_PERF > 0
    CHECK(r.perf.rfind("perf: level=", 0) == 0);           // gate G1 counters (make perf-test)
    CHECK(r.perf.find(" kernel_calls=2 ") != std::string::npos);
    CHECK(r.perf.find(" enters=1 ") != std::string::npos);  // the entry thread
#else
    CHECK(r.perf.empty());  // counters off by default
#endif
}

TEST(z_entry_gaps_is_a_diagnostic_off_by_default) {
    // RC12 NGB_ENTRY_GAPS=1: logs one ENTRY_GAPS line and reports it to the console diag; off (unset or not "1") it
    // logs nothing and the run reports the same as before.
    auto boot_once = [](const char* env, std::vector<std::string>& log, std::string& gaps) {
        if (env) ::setenv("NGB_ENTRY_GAPS", env, 1);
        else ::unsetenv("NGB_ENTRY_GAPS");
        const std::string d = temp_dir();
        ::mkdir((d + "/game").c_str(), 0755);
        write_file(d + "/game/default.xbe", synthetic_xbe(126, 25));
        boot::BootOptions o;
        o.xbe_path = d + "/game/default.xbe";
        o.root = d;
        o.time_limit_ns = 1'000'000'000;
        o.window = 16u << 20;
        o.fault_handler = false;
        o.log = [&](const std::string& m) { log.push_back(m); };
        boot::BootReport r;
        CHECK(boot::run(o, r) == 0);
        gaps = boot::entry_gaps_summary();
        ::unsetenv("NGB_ENTRY_GAPS");
        return r.end + " " + std::to_string(r.kernel_calls) + " " + r.first_unimplemented;
    };
    auto has = [](const std::vector<std::string>& log, const char* what) {
        for (const auto& l : log)
            if (l.find(what) != std::string::npos) return true;
        return false;
    };
    std::vector<std::string> off_log, odd_log, on_log;
    std::string off_gaps, odd_gaps, on_gaps;
    const std::string off = boot_once(nullptr, off_log, off_gaps);
    const std::string odd = boot_once("yes", odd_log, odd_gaps);
    const std::string on = boot_once("1", on_log, on_gaps);
    std::vector<std::string> after_log;
    std::string after_gaps;
    boot_once(nullptr, after_log, after_gaps);   // a later boot without it is off again
    CHECK(!has(after_log, "ENTRY_GAPS") && after_gaps.empty());
    CHECK(!has(off_log, "ENTRY_GAPS") && off_gaps.empty());
    CHECK(!has(odd_log, "ENTRY_GAPS") && odd_gaps.empty());
    CHECK(has(on_log, "NGB_ENTRY_GAPS=1") && has(on_log, "ENTRY_GAPS pure="));
    CHECK(on_gaps.rfind("ENTRY_GAPS pure=", 0) == 0);
    CHECK(off == on && off == odd);
}
