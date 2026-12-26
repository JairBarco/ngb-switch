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
#include <sys/wait.h>
#include <vector>

#include "../platform/check.hpp"
#include "../platform/prof_hooks.hpp"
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
    // logs nothing and the run reports the same as before. Each boot runs in a child process (several boots in one
    // process leave the runtime's per-boot allocations to LeakSanitizer; a child that _exit()s reports nothing).
    struct Out {
        std::string result;            // end, kernel calls, first unimplemented export
        bool log_on = false, log_line = false, summary = false, summary_prefix = false;
    };
    auto boot_once = [](const char* env, bool second_boot_off) {
        int fds[2];
        Out out;
        if (::pipe(fds) != 0) return out;
        const pid_t pid = ::fork();
        if (pid == 0) {
            ::close(fds[0]);
            auto one = [](const char* e, Out& o) {
                if (e) ::setenv("NGB_ENTRY_GAPS", e, 1);
                else ::unsetenv("NGB_ENTRY_GAPS");
                const std::string d = temp_dir();
                ::mkdir((d + "/game").c_str(), 0755);
                write_file(d + "/game/default.xbe", synthetic_xbe(126, 25));
                boot::BootOptions bo;
                bo.xbe_path = d + "/game/default.xbe";
                bo.root = d;
                bo.time_limit_ns = 1'000'000'000;
                bo.window = 16u << 20;
                bo.fault_handler = false;
                std::vector<std::string> log;
                bo.log = [&](const std::string& m) { log.push_back(m); };
                boot::BootReport r;
                const int rc = boot::run(bo, r);
                o = Out();
                for (const auto& l : log) {
                    o.log_on |= l.find("NGB_ENTRY_GAPS=1") != std::string::npos;
                    o.log_line |= l.find("ENTRY_GAPS pure=") != std::string::npos;
                }
                const std::string g = boot::entry_gaps_summary();
                o.summary = !g.empty();
                o.summary_prefix = g.rfind("ENTRY_GAPS pure=", 0) == 0;
                o.result = std::to_string(rc) + " " + r.end + " " + std::to_string(r.kernel_calls) + " " + r.first_unimplemented;
                ::unsetenv("NGB_ENTRY_GAPS");
            };
            Out o;
            one(env, o);
            if (second_boot_off) one(nullptr, o);   // a later boot in the same process without the switch
            const std::string msg = std::string(o.log_on ? "1" : "0") + (o.log_line ? "1" : "0") + (o.summary ? "1" : "0") +
                                    (o.summary_prefix ? "1" : "0") + o.result;
            if (::write(fds[1], msg.data(), msg.size()) < 0) ::_exit(2);
            ::_exit(0);
        }
        ::close(fds[1]);
        std::string msg;
        char buf[256];
        for (ssize_t n; (n = ::read(fds[0], buf, sizeof buf)) > 0;) msg.append(buf, static_cast<size_t>(n));
        ::close(fds[0]);
        int status = 0;
        ::waitpid(pid, &status, 0);
        if (msg.size() >= 4 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            out.log_on = msg[0] == '1';
            out.log_line = msg[1] == '1';
            out.summary = msg[2] == '1';
            out.summary_prefix = msg[3] == '1';
            out.result = msg.substr(4);
        }
        return out;
    };
    const Out off = boot_once(nullptr, false), odd = boot_once("yes", false), on = boot_once("1", false);
    const Out after = boot_once("1", true);   // on, then a second boot without it: off again
    CHECK(!off.result.empty() && off.result.rfind("0 ", 0) == 0);
    CHECK(!off.log_on && !off.log_line && !off.summary);
    CHECK(!odd.log_on && !odd.log_line && !odd.summary);
    CHECK(on.log_on && on.log_line && on.summary && on.summary_prefix);
    CHECK(!after.log_on && !after.log_line && !after.summary);
    CHECK(off.result == on.result && off.result == odd.result);
}

TEST(device_wait_kind_split) {
    // RC13 C2 (counters only): a device wait is "decode" unless the pusher waits for the renderer to take a flip; that
    // flip wait is "uber" when a draw waits for its pipeline, "submit" while the renderer submits (either the render
    // thread or the split's record thread), else "flip".
    using namespace ngb::prof;
    CHECK(boot::device_wait_kind_of(false, kPipeWait, kSubmit) == boot::kDevWaitDecode);
    CHECK(boot::device_wait_kind_of(true, kRenderIdle, kRenderIdle) == boot::kDevWaitFlip);
    CHECK(boot::device_wait_kind_of(true, kRecord, kTexture) == boot::kDevWaitFlip);
    CHECK(boot::device_wait_kind_of(true, kPipeWait, kRenderIdle) == boot::kDevWaitUber);
    CHECK(boot::device_wait_kind_of(true, kRenderIdle, kPipeWait) == boot::kDevWaitUber);
    CHECK(boot::device_wait_kind_of(true, kPipeWait, kSubmit) == boot::kDevWaitUber);
    CHECK(boot::device_wait_kind_of(true, kSubmit, kRenderIdle) == boot::kDevWaitSubmit);
    CHECK(boot::device_wait_kind_of(true, kRenderIdle, kSubmit) == boot::kDevWaitSubmit);
    CHECK(std::strcmp(boot::device_wait_kind_name(boot::kDevWaitDecode), "decode") == 0);
    CHECK(std::strcmp(boot::device_wait_kind_name(boot::kDevWaitSubmit), "submit") == 0);
    // Not in a flip wait, the pusher's phase splits the rest: Run = decode; lock wait, tap reserve and idle (between
    // chunks) are the time the pusher was not decoding. In a flip wait the phase does not matter.
    using D = ngb::dev::Nv2a;
    CHECK(boot::device_wait_kind_of(false, kRenderIdle, kRenderIdle, D::kPhaseRun) == boot::kDevWaitDecode);
    CHECK(boot::device_wait_kind_of(false, kRenderIdle, kRenderIdle, D::kPhaseLockWait) == boot::kDevWaitLock);
    CHECK(boot::device_wait_kind_of(false, kRenderIdle, kRenderIdle, D::kPhaseReserve) == boot::kDevWaitReserve);
    CHECK(boot::device_wait_kind_of(false, kPipeWait, kSubmit, D::kPhaseOther) == boot::kDevWaitIdle);
    CHECK(boot::device_wait_kind_of(true, kRenderIdle, kRenderIdle, D::kPhaseLockWait) == boot::kDevWaitFlip);
    CHECK(std::strcmp(boot::device_wait_kind_name(boot::kDevWaitLock), "lock") == 0);
    CHECK(std::strcmp(boot::device_wait_kind_name(boot::kDevWaitReserve), "reserve") == 0);
    CHECK(std::strcmp(boot::device_wait_kind_name(boot::kDevWaitIdle), "idle") == 0);
    CHECK(boot::kDevWaitKinds == 7);
    CHECK(std::strcmp(boot::device_wait_kind_name(boot::kDevWaitKinds), "?") == 0);
}

TEST(device_hold_default_and_kill_switch) {
    // RC12: 5 ms by default; -1 or off is the old behaviour (no cap); 0..1000 ms as given; anything else warns and keeps
    // the default.
    std::string why;
    CHECK(boot::kDeviceHoldDefaultMs == 5);
    CHECK(boot::device_hold_ns_from_env(nullptr, &why) == 5'000'000 && why.empty());
    CHECK(boot::device_hold_ns_from_env("", &why) == 5'000'000 && why.empty());
    CHECK(boot::device_hold_ns_from_env("-1", &why) == -1 && why.empty());
    CHECK(boot::device_hold_ns_from_env("off", &why) == -1 && why.empty());
    CHECK(boot::device_hold_ns_from_env("0", &why) == 0 && why.empty());
    CHECK(boot::device_hold_ns_from_env("2", &why) == 2'000'000 && why.empty());
    CHECK(boot::device_hold_ns_from_env("1000", &why) == 1'000'000'000 && why.empty());
    CHECK(boot::device_hold_ns_from_env("1001", &why) == 5'000'000 && !why.empty());
    why.clear();
    CHECK(boot::device_hold_ns_from_env("-2", &why) == 5'000'000 && !why.empty());
    why.clear();
    CHECK(boot::device_hold_ns_from_env("5ms", &why) == 5'000'000 && !why.empty());
}
