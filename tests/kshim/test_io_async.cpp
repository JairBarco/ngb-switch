// SPDX-License-Identifier: GPL-3.0-or-later
// Overlapped NtReadFile (ADR 0030 (m), file_io.cpp): a read with an event or APC on a handle opened without
// FILE_SYNCHRONOUS_IO_* returns STATUS_PENDING, runs on the I/O worker, and completes at a deferred scheduler point
// (the stub's run_deferred) in issue order: IOSB, event, APC. Also: synchronous handles stay synchronous, a handle
// closed before completion, a stopped worker cancels, and destruction with reads outstanding. Synthetic files only.
#include <cstring>

#include "kshim_test.hpp"

using namespace kt;

namespace {

constexpr uint32_t R = fa::GENERIC_READ | fa::SYNCHRONIZE;

struct AsyncEnv : Env {
    explicit AsyncEnv(bool async = true) : Env(small_config(), async) {
        std::string big(300000, '\0');
        for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>(i * 7 + 3);
        vfs.put_file("sd/game/Media/big.dat", big);
        vfs.put_file("sd/game/Media/small.dat", "0123456789");
        vfs.read_only_prefixes.push_back("sd/game");
        data = big;
    }
    std::string data;
    uint32_t open(const std::string& path, uint32_t options) {
        const uint32_t ph = buf(4), iosb = buf(8);
        if (k.NtCreateFile(ph, R, oa(path), iosb, 0, 0, 0, fa::OPEN, options) != st::SUCCESS) return 0;
        return k.mem.rd32(ph);
    }
    uint32_t event() {
        const uint32_t ph = buf(4);
        CHECK(k.NtCreateEvent(ph, 0, 0, 0) == st::SUCCESS);  // notification event, not signalled
        return k.mem.rd32(ph);
    }
    uint32_t event_state(uint32_t h) { return k.mem.rd32(k.ob.from_handle(h)->body + 4); }
    struct Read {
        uint32_t iosb, buf, len;
        uint64_t off;
    };
    Read issue(uint32_t h, uint32_t ev, uint32_t apc, uint32_t ctx, uint64_t off, uint32_t len, NTSTATUS* s) {
        Read r{buf(8), buf(len), len, off};
        const uint32_t ov = buf(8);
        k.mem.wr64(ov, off);
        *s = k.NtReadFile(h, ev, apc, ctx, r.iosb, r.buf, len, ov);
        return r;
    }
    std::string bytes(const Read& r) {
        std::string s(k.mem.rd32(r.iosb + 4), '\0');
        if (!s.empty()) k.mem.read(r.buf, &s[0], static_cast<uint32_t>(s.size()));
        return s;
    }
};

}  // namespace

TEST(overlapped_read_pends_then_completes_with_event_and_iosb) {
    AsyncEnv e;
    CHECK(e.k.io_stats().async_enabled);
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), ev = e.event();
    CHECK(h != 0);
    e.k.NtSetEvent(ev, 0);  // NT resets the event when the request is queued
    NTSTATUS s;
    const auto r = e.issue(h, ev, 0, 0, 1000, 70000, &s);
    CHECK(s == st::PENDING);
    CHECK(e.k.mem.rd32(r.iosb) == st::PENDING);
    CHECK(e.event_state(ev) == 0);
    CHECK(e.sched.deferred.size() == 1);
    CHECK(e.sched.run_deferred() == 1);  // completion point: waits for the worker if needed
    CHECK(e.k.mem.rd32(r.iosb) == st::SUCCESS);
    CHECK(e.bytes(r) == e.data.substr(1000, 70000));
    CHECK(e.event_state(ev) == 1);
    CHECK(e.k.io_stats().async_completed == 1);
    // A read that starts at or past the end completes at once (STATUS_END_OF_FILE), never pending.
    const auto r2 = e.issue(h, ev, 0, 0, e.data.size(), 16, &s);
    CHECK(s == st::END_OF_FILE && e.sched.deferred.empty());
    (void)r2;
    // A read crossing the end returns the bytes up to it.
    const auto r3 = e.issue(h, ev, 0, 0, e.data.size() - 5, 64, &s);
    CHECK(s == st::PENDING);
    e.sched.run_deferred();
    CHECK(e.k.mem.rd32(r3.iosb + 4) == 5 && e.bytes(r3) == e.data.substr(e.data.size() - 5));
    e.k.NtClose(h);
    CHECK(e.fatals.empty());
}

TEST(overlapped_reads_complete_in_issue_order_with_apcs) {
    AsyncEnv e;
    std::vector<uint32_t> apc_calls;  // the ApcContext of each APC, in delivery order
    e.k.guest_call = [&](uint32_t routine, const uint32_t* args, uint32_t n) {
        CHECK(routine == 0x00401000 && n == 3);
        apc_calls.push_back(args[0]);
        return 0u;
    };
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), hs = e.open("D:\\Media\\small.dat", 0);
    NTSTATUS s1, s2, s3;
    // A big read first, then two small ones: the small ones finish on the worker... but never complete first.
    const auto a = e.issue(h, 0, 0x00401000, 0xA, 0, 250000, &s1);
    const auto b = e.issue(hs, 0, 0x00401000, 0xB, 2, 4, &s2);
    const auto c = e.issue(h, 0, 0x00401000, 0xC, 10, 10, &s3);
    CHECK(s1 == st::PENDING && s2 == st::PENDING && s3 == st::PENDING);
    CHECK(e.sched.run_next_deferred());
    CHECK(e.k.mem.rd32(a.iosb) == st::SUCCESS);
    CHECK(e.k.mem.rd32(b.iosb) == st::PENDING && e.k.mem.rd32(c.iosb) == st::PENDING);
    e.sched.run_deferred();
    CHECK(e.bytes(b) == "2345" && e.bytes(c) == e.data.substr(10, 10) && e.bytes(a) == e.data.substr(0, 250000));
    CHECK(e.sched.apcs.size() == 3);
    CHECK(e.sched.run_apcs(e.sched.tid) == 3);  // the issuing thread's next alertable wait
    CHECK((apc_calls == std::vector<uint32_t>{0xA, 0xB, 0xC}));
    e.k.NtClose(h);
    e.k.NtClose(hs);
}

TEST(synchronous_handles_and_plain_reads_stay_synchronous) {
    AsyncEnv e;
    const uint32_t h = e.open("D:\\Media\\small.dat", fa::SYNCHRONOUS_IO_NONALERT), ev = e.event();
    NTSTATUS s;
    const auto r = e.issue(h, ev, 0, 0, 0, 10, &s);
    CHECK(s == st::SUCCESS && e.bytes(r) == "0123456789" && e.event_state(ev) == 1);
    CHECK(e.sched.deferred.empty());
    const uint32_t h2 = e.open("D:\\Media\\small.dat", 0);
    const auto r2 = e.issue(h2, 0, 0, 0, 3, 3, &s);  // no event, no APC: synchronous too
    CHECK(s == st::SUCCESS && e.bytes(r2) == "345");
    // A writable drive (saves) keeps the synchronous path even for an overlapped read.
    const uint32_t ph = e.buf(4), io = e.buf(8), wb = e.buf(8);
    CHECK(e.k.NtCreateFile(ph, R, e.oa("\\Device\\Harddisk0\\Partition1\\TDATA"), io, 0, 0, 0, fa::OPEN_IF,
                           fa::DIRECTORY_FILE) == st::SUCCESS);
    e.k.NtClose(e.k.mem.rd32(ph));
    CHECK(e.k.NtCreateFile(ph, fa::GENERIC_READ | fa::GENERIC_WRITE | fa::SYNCHRONIZE,
                           e.oa("\\Device\\Harddisk0\\Partition1\\TDATA\\save.dat"), io, 0, 0, 0, fa::CREATE,
                           0) == st::SUCCESS);
    const uint32_t hw = e.k.mem.rd32(ph);
    e.k.mem.write(wb, "SAVEDATA", 8);
    CHECK(e.k.NtWriteFile(hw, 0, 0, 0, io, wb, 8, 0) == st::SUCCESS);
    const auto rw = e.issue(hw, ev, 0, 0, 0, 8, &s);
    CHECK(s == st::SUCCESS && e.bytes(rw) == "SAVEDATA" && e.sched.deferred.empty());
    e.k.NtClose(hw);
        AsyncEnv off(false);  // a scheduler without deferred work: everything synchronous, as before
    CHECK(!off.k.io_stats().async_enabled);
    const uint32_t h3 = off.open("D:\\Media\\small.dat", 0), ev3 = off.event();
    const auto r3 = off.issue(h3, ev3, 0, 0, 0, 4, &s);
    CHECK(s == st::SUCCESS && off.bytes(r3) == "0123" && off.event_state(ev3) == 1);
}

TEST(handle_closed_before_completion_still_completes) {
    AsyncEnv e;
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), ev = e.event();
    NTSTATUS s;
    const auto r = e.issue(h, ev, 0, 0, 4096, 8192, &s);
    CHECK(s == st::PENDING);
    CHECK(e.k.NtClose(h) == st::SUCCESS);
    CHECK(e.k.NtClose(ev) == st::SUCCESS);  // the request holds its own references
    const size_t open_before = e.vfs.open_count();
    CHECK(open_before >= 1);  // the file stays open until the read completes
    e.sched.run_deferred();
    CHECK(e.k.mem.rd32(r.iosb) == st::SUCCESS && e.bytes(r) == e.data.substr(4096, 8192));
    CHECK(e.vfs.open_count() == open_before - 1);
}

TEST(stopped_worker_cancels_and_teardown_with_reads_outstanding_is_clean) {
    AsyncEnv e;
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), ev = e.event();
    e.k.io_worker->stop();  // shutting down: new requests cannot run
    NTSTATUS s;
    const auto r = e.issue(h, ev, 0, 0, 0, 100, &s);
    CHECK(s == st::PENDING);
    e.sched.run_deferred();
    CHECK(e.k.mem.rd32(r.iosb) == st::CANCELLED && e.k.mem.rd32(r.iosb + 4) == 0);
    CHECK(e.event_state(ev) == 1);
    CHECK(e.k.io_stats().async_cancelled == 1);
    {
        AsyncEnv t;  // destroyed with three reads issued and never completed: no hang, no leak report crash
        const uint32_t th = t.open("D:\\Media\\big.dat", 0), tev = t.event();
        for (int i = 0; i < 3; ++i) t.issue(th, tev, 0, 0, uint64_t(i) * 1000, 50000, &s);
        CHECK(s == st::PENDING);
    }
}

TEST(io_trace_refuses_relative_and_checkout_paths) {
    KernelConfig c = small_config();
    c.io_trace = "relative.trace";
    Env e(c);
    CHECK(e.saw("trace path must be absolute"));
    std::string here = __FILE__;  // tests/kshim/... inside this checkout
    c.io_trace = here.substr(0, here.rfind('/')) + "/never-written.trace";
    if (c.io_trace[0] == '/') {
        Env e2(c);
        CHECK(e2.saw("inside a git checkout"));
    }
}
