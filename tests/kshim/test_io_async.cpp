// SPDX-License-Identifier: GPL-3.0-or-later
// Overlapped NtReadFile (ADR 0030 (m), file_io.cpp): a read with an event or APC on a handle opened without
// FILE_SYNCHRONOUS_IO_* returns STATUS_PENDING, runs on the I/O worker, and completes at a deferred scheduler point
// (the stub's run_deferred) in issue order: IOSB, event, APC. Also: synchronous handles stay synchronous, a handle
// closed before completion, a stopped worker cancels, and destruction with reads outstanding. Synthetic files only.
#include <cstring>
#include <chrono>
#include <future>
#include <thread>

#include "kshim_test.hpp"

using namespace kt;

namespace {

constexpr uint32_t R = fa::GENERIC_READ | fa::SYNCHRONIZE;

struct AsyncEnv : Env {
    explicit AsyncEnv(bool async = true, const KernelConfig& c = small_config()) : Env(c, async) {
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
    const uint64_t opens0 = e.k.io_stats().opens;
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), ev = e.event();
    CHECK(h != 0);
    // rc12: every open is counted with its host time (open_ms in the IO line)
    CHECK(e.k.io_stats().opens == opens0 + 1);
    CHECK(e.k.io_stats().max_open_ns <= e.k.io_stats().open_ns && e.k.io_summary().find(" open_ms=") != std::string::npos);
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

TEST(file_closes_are_counted_even_after_the_io_state_is_gone) {
    // RC12 5.1: host closes of file objects with their host time; a handle still open at kernel teardown closes after
    // the I/O state is gone (the object manager outlives it) and must not touch freed memory.
    AsyncEnv e;
    const uint64_t c0 = e.k.io_stats().closes;
    const uint32_t h = e.open("D:\\Media\\small.dat", 0);
    CHECK(h != 0);
    CHECK(e.k.io_stats().closes == c0);
    CHECK(e.k.NtClose(h) == st::SUCCESS);
    const auto s = e.k.io_stats();
    CHECK(s.closes == c0 + 1 && s.max_close_ns <= s.close_ns);
    CHECK(e.k.io_summary().find(" max_close_ms=") != std::string::npos);
    {
        AsyncEnv t;
        CHECK(t.open("D:\\Media\\small.dat", 0) != 0);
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

namespace {

KernelConfig nonblock_config(uint32_t max_us = 500000) {
    KernelConfig c = small_config();
    c.io_nonblock = true;
    c.io_nonblock_slice_us = 100;
    c.io_nonblock_max_us = max_us;
    return c;
}

// Holds the I/O worker on a task of its own until release(): overlapped reads queue behind it, unfinished.
struct WorkerGate {
    std::promise<void> p;
    explicit WorkerGate(IoWorker& w) {
        std::shared_future<void> f = p.get_future().share();
        w.post([f](bool) { f.wait(); }, true);
    }
    void release() { p.set_value(); }
};

}  // namespace

// NGB_IO_NONBLOCK (rc11 R10): an unfinished read moves its completion point on by a guest-time slice instead of the
// completion point reading it or waiting for the worker; issue order, IOSB, event and APC stay as with the flag off.
TEST(nonblock_moves_unfinished_completion_on_and_keeps_issue_order) {
    AsyncEnv e(true, nonblock_config());
    CHECK(e.k.io_stats().nonblock_enabled);
    std::vector<uint32_t> apc_calls;
    e.k.guest_call = [&](uint32_t, const uint32_t* args, uint32_t) {
        apc_calls.push_back(args[0]);
        return 0u;
    };
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), hs = e.open("D:\\Media\\small.dat", 0), ev = e.event();
    WorkerGate gate(*e.k.io_worker);
    NTSTATUS s1, s2, s3;
    const auto a = e.issue(h, ev, 0x00401000, 0xA, 0, 250000, &s1);
    const auto b = e.issue(hs, 0, 0x00401000, 0xB, 2, 4, &s2);
    const auto c = e.issue(h, 0, 0x00401000, 0xC, 10, 10, &s3);
    CHECK(s1 == st::PENDING && s2 == st::PENDING && s3 == st::PENDING);
    const uint64_t t0 = e.sched.now;
    // The worker is held: every completion point moves on, nothing completes, nothing is read inline.
    for (int i = 0; i < 9; ++i) CHECK(e.sched.run_next_deferred());
    CHECK(e.sched.deferred.size() == 3);
    CHECK(e.k.mem.rd32(a.iosb) == st::PENDING && e.k.mem.rd32(b.iosb) == st::PENDING &&
          e.k.mem.rd32(c.iosb) == st::PENDING);
    CHECK(e.event_state(ev) == 0 && e.sched.apcs.empty());
    CHECK(e.k.io_stats().nonblock_defers == 9 && e.k.io_stats().async_stolen == 0);
    CHECK(e.k.io_stats().worker_waits == 0 && e.k.io_stats().nonblock_fallbacks == 0);
    CHECK(e.sched.now > t0 && e.sched.now - t0 <= 3 * 1000);  // a few 100 us slices of guest time
    gate.release();
    e.k.io_worker->wait_idle();
    CHECK(e.sched.run_deferred() == 3);
    CHECK(e.k.mem.rd32(a.iosb) == st::SUCCESS && e.k.mem.rd32(b.iosb) == st::SUCCESS &&
          e.k.mem.rd32(c.iosb) == st::SUCCESS);
    CHECK(e.bytes(a) == e.data.substr(0, 250000) && e.bytes(b) == "2345" && e.bytes(c) == e.data.substr(10, 10));
    CHECK(e.event_state(ev) == 1);
    CHECK(e.sched.run_apcs(e.sched.tid) == 3);
    CHECK((apc_calls == std::vector<uint32_t>{0xA, 0xB, 0xC}));
    CHECK(e.k.io_stats().async_completed == 3);
    e.k.NtClose(h);
    e.k.NtClose(hs);
    CHECK(e.fatals.empty());
}

TEST(nonblock_completes_in_order_when_a_later_read_finishes_first) {
    // Only the oldest read decides: a later callback that fires while the oldest is unfinished moves on too, so a
    // short read can never complete before an earlier long one.
    AsyncEnv e(true, nonblock_config());
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), hs = e.open("D:\\Media\\small.dat", 0);
    const uint32_t ea = e.event(), eb = e.event();
    WorkerGate gate(*e.k.io_worker);
    NTSTATUS s;
    const auto a = e.issue(h, ea, 0, 0, 0, 1000, &s);
    const auto b = e.issue(hs, eb, 0, 0, 0, 10, &s);
    CHECK(e.sched.run_next_deferred() && e.sched.run_next_deferred());
    CHECK(e.k.mem.rd32(a.iosb) == st::PENDING && e.k.mem.rd32(b.iosb) == st::PENDING);
    gate.release();
    e.k.io_worker->wait_idle();
    CHECK(e.sched.run_next_deferred());  // the first callback to fire completes the oldest read
    CHECK(e.k.mem.rd32(a.iosb) == st::SUCCESS && e.event_state(ea) == 1);
    CHECK(e.k.mem.rd32(b.iosb) == st::PENDING && e.event_state(eb) == 0);
    CHECK(e.sched.run_next_deferred());
    CHECK(e.k.mem.rd32(b.iosb) == st::SUCCESS && e.bytes(b) == "0123456789" && e.event_state(eb) == 1);
    CHECK(e.sched.deferred.empty());
    e.k.NtClose(h);
    e.k.NtClose(hs);
}

TEST(nonblock_falls_back_to_the_blocking_point_after_its_bound) {
    AsyncEnv e(true, nonblock_config(300));  // three 100 us slices, then complete as before
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), ev = e.event();
    WorkerGate gate(*e.k.io_worker);
    NTSTATUS s;
    const auto r = e.issue(h, ev, 0, 0, 4096, 8192, &s);
    CHECK(s == st::PENDING);
    for (int i = 0; i < 3; ++i) {
        CHECK(e.sched.run_next_deferred());
        CHECK(e.k.mem.rd32(r.iosb) == st::PENDING);
    }
    CHECK(e.sched.run_next_deferred());  // 300 us past the first point: reads it here (the worker is still held)
    CHECK(e.k.mem.rd32(r.iosb) == st::SUCCESS && e.bytes(r) == e.data.substr(4096, 8192) && e.event_state(ev) == 1);
    const auto io = e.k.io_stats();
    CHECK(io.nonblock_defers == 3 && io.nonblock_fallbacks == 1 && io.async_stolen == 1);
    CHECK(e.sched.deferred.empty());
    gate.release();
    e.k.io_worker->wait_idle();
    e.k.NtClose(h);
}

TEST(nonblock_flag_leaves_synchronous_reads_and_a_ready_read_alone) {
    AsyncEnv e(true, nonblock_config());
    const uint32_t hs = e.open("D:\\Media\\small.dat", fa::SYNCHRONOUS_IO_NONALERT), ev = e.event();
    NTSTATUS s;
    const auto r = e.issue(hs, ev, 0, 0, 0, 10, &s);
    CHECK(s == st::SUCCESS && e.bytes(r) == "0123456789" && e.sched.deferred.empty());
    const uint32_t h = e.open("D:\\Media\\big.dat", 0);
    const auto r2 = e.issue(h, ev, 0, 0, 0, 64, &s);
    e.k.io_worker->wait_idle();
    CHECK(e.sched.run_deferred() == 1);  // finished before its point: completes there, no slice
    CHECK(e.k.mem.rd32(r2.iosb) == st::SUCCESS && e.bytes(r2) == e.data.substr(0, 64));
    CHECK(e.k.io_stats().nonblock_defers == 0);
    // Off by default.
    AsyncEnv off;
    CHECK(!off.k.io_stats().nonblock_enabled);
    e.k.NtClose(h);
    e.k.NtClose(hs);
}

// Pacing (rc11 R10 follow-up): with no runnable guest thread the simulated clock jumps from point to point, so the
// points would run through the whole bound of guest time while the worker has had no host time. Each such point
// waits for the worker for up to one slice of host time first: guest time moves on no faster than the host's.
TEST(nonblock_points_do_not_outrun_the_host_clock_when_the_guest_is_idle) {
    KernelConfig c = nonblock_config(500000);
    c.io_nonblock_slice_us = 1000;  // 1 ms slices
    AsyncEnv e(true, c);
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), ev = e.event();
    WorkerGate gate(*e.k.io_worker);
    NTSTATUS s;
    const auto r = e.issue(h, ev, 0, 0, 0, 4096, &s);
    CHECK(s == st::PENDING);
    const uint64_t g0 = e.sched.now;
    const auto w0 = std::chrono::steady_clock::now();
    std::thread rel([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));  // the "SD card" takes 40 ms of host time
        gate.release();
    });
    // The idle guest: nothing runs but the completion points.
    int points = 0;
    while (e.k.mem.rd32(r.iosb) == st::PENDING && points < 100000 && e.sched.run_next_deferred()) ++points;
    rel.join();
    const double host_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count();
    const double guest_ms = static_cast<double>(e.sched.now - g0) / 10000.0;
    CHECK(e.k.mem.rd32(r.iosb) == st::SUCCESS && e.bytes(r) == e.data.substr(0, 4096) && e.event_state(ev) == 1);
    const auto io = e.k.io_stats();
    CHECK(io.nonblock_fallbacks == 0 && io.async_stolen == 0);  // never reached the 500 ms bound, never read inline
    CHECK(io.nonblock_paced > 0 && io.nonblock_defers >= 10);
    CHECK(guest_ms <= host_ms + 5.0);  // not 500 ms of guest time in no host time
    CHECK(guest_ms >= 10.0);
    e.k.NtClose(h);
    CHECK(e.fatals.empty());
}

TEST(nonblock_read_survives_its_handle_being_closed_while_the_point_moves_on) {
    AsyncEnv e(true, nonblock_config());
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), ev = e.event();
    WorkerGate gate(*e.k.io_worker);
    NTSTATUS s;
    const auto r = e.issue(h, ev, 0, 0, 100, 5000, &s);
    CHECK(s == st::PENDING);
    for (int i = 0; i < 3; ++i) CHECK(e.sched.run_next_deferred());
    CHECK(e.k.NtClose(h) == st::SUCCESS);  // the request keeps the file object (and its fd) alive
    for (int i = 0; i < 3; ++i) CHECK(e.sched.run_next_deferred());
    CHECK(e.k.mem.rd32(r.iosb) == st::PENDING && e.sched.deferred.size() == 1);
    gate.release();
    e.k.io_worker->wait_idle();
    CHECK(e.sched.run_deferred() == 1);
    CHECK(e.k.mem.rd32(r.iosb) == st::SUCCESS && e.bytes(r) == e.data.substr(100, 5000) && e.event_state(ev) == 1);
    CHECK(e.k.io_stats().async_completed == 1 && e.k.io_stats().async_cancelled == 0);
    CHECK(e.fatals.empty());
}

TEST(nonblock_point_completes_a_read_the_stopped_worker_cancelled) {
    // Shutdown with reads outstanding: the worker's stop() marks the queued reads cancelled; the next point completes
    // each with STATUS_CANCELLED at once instead of moving on until the bound.
    AsyncEnv e(true, nonblock_config());
    const uint32_t h = e.open("D:\\Media\\big.dat", 0), ea = e.event(), eb = e.event();
    WorkerGate gate(*e.k.io_worker);
    NTSTATUS s;
    const auto a = e.issue(h, ea, 0, 0, 0, 1000, &s);
    const auto b = e.issue(h, eb, 0, 0, 2000, 1000, &s);
    CHECK(e.sched.run_next_deferred() && e.sched.run_next_deferred());
    CHECK(e.k.mem.rd32(a.iosb) == st::PENDING && e.k.mem.rd32(b.iosb) == st::PENDING);
    std::thread stopper([&] { e.k.io_worker->stop(); });   // waits for the task in flight (the gate)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    gate.release();
    stopper.join();
    const uint64_t defers = e.k.io_stats().nonblock_defers;
    CHECK(e.sched.run_deferred() == 2);
    CHECK(e.k.mem.rd32(a.iosb) == st::CANCELLED && e.k.mem.rd32(b.iosb) == st::CANCELLED);
    CHECK(e.event_state(ea) == 1 && e.event_state(eb) == 1);
    CHECK(e.k.io_stats().nonblock_defers == defers && e.k.io_stats().async_cancelled == 2);
    CHECK(e.sched.deferred.empty());
    e.k.NtClose(h);
    CHECK(e.fatals.empty());
}

TEST(io_stats_split_blocked_time_by_cause) {
    KernelConfig c = small_config();
    c.io_slow_us = 3000;  // every read takes 3 ms of host time
    AsyncEnv e(true, c);
    const uint32_t hs = e.open("D:\\Media\\small.dat", fa::SYNCHRONOUS_IO_NONALERT);
    NTSTATUS s;
    e.issue(hs, 0, 0, 0, 0, 10, &s);
    CHECK(s == st::SUCCESS);
    auto io = e.k.io_stats();
    CHECK(io.sync_blocked_ns >= 2500000 && io.stolen_blocked_ns == 0 && io.worker_wait_ns == 0);
    const uint32_t h = e.open("D:\\Media\\big.dat", 0);
    const uint32_t ev = e.event();
    WorkerGate gate(*e.k.io_worker);
    e.issue(h, ev, 0, 0, 0, 64, &s);
    CHECK(s == st::PENDING && e.sched.run_deferred() == 1);  // the worker is held: the point reads it itself
    io = e.k.io_stats();
    CHECK(io.async_stolen == 1 && io.stolen_blocked_ns >= 2500000);
    CHECK(e.k.io_summary().find("sync_blocked_ms=") != std::string::npos);
    gate.release();
    e.k.io_worker->wait_idle();
    e.k.NtClose(h);
    e.k.NtClose(hs);
}

// RC13 open-cost split (diagnostic): phases add up to at most the open total, listings are counted only when they reach
// the VFS (the game tree's folder cache serves repeats), failed opens are counted, and the query calls are timed.
TEST(io_stats_split_open_cost_by_phase_listing_and_result) {
    AsyncEnv e;
    const Kernel::IoStats s0 = e.k.io_stats();
    const uint32_t h = e.open("D:\\Media\\big.dat", 0);
    CHECK(h != 0);
    const Kernel::IoStats s1 = e.k.io_stats();
    CHECK(s1.opens == s0.opens + 1 && s1.open_fails == s0.open_fails && s1.open_writable == s0.open_writable);
    CHECK(s1.open_lists >= s0.open_lists + 1);  // the first open in a folder lists it
    CHECK(s1.open_resolve_ns + s1.open_stat_ns + s1.open_vfs_ns <= s1.open_ns);
    CHECK(s1.open_list_ns <= s1.open_resolve_ns);
    const uint32_t h2 = e.open("D:\\Media\\small.dat", 0);
    CHECK(h2 != 0);
    const Kernel::IoStats s2 = e.k.io_stats();
    CHECK(s2.opens == s1.opens + 1 && s2.open_lists == s1.open_lists);  // same folder: served by the cache
    CHECK(s1.be_opens > s0.be_opens && s1.be_stats > s0.be_stats && s1.be_lists > s0.be_lists);  // backend calls
    CHECK(s2.be_lists == s1.be_lists);
    CHECK(e.open("D:\\Media\\missing.dat", 0) == 0);
    const Kernel::IoStats s3 = e.k.io_stats();
    CHECK(s3.opens == s2.opens + 1 && s3.open_fails == s2.open_fails + 1 && s3.open_fail_ns > 0);
    const uint32_t iosb = e.buf(8), info = e.buf(24);
    CHECK(e.k.NtQueryInformationFile(h, iosb, info, 24, 5) == st::SUCCESS);  // FileStandardInformation
    CHECK(e.k.io_stats().query_infos == s3.query_infos + 1);
    const std::string line = e.k.io_summary();
    for (const char* f : {" open_resolve_ms=", " open_stat_ms=", " open_vfs_ms=", " open_lists=", " open_list_ms=",
                          " open_fails=", " open_wr=", " query_dir_ms=", " query_info_ms=", " query_attr_ms=", " write_ms=", " be_stats=", " be_list_entries="})
        CHECK(line.find(f) != std::string::npos);
    e.k.NtClose(h);
    e.k.NtClose(h2);
}
