// SPDX-License-Identifier: GPL-3.0-or-later
// The thunk ABI (Kernel::call): stdcall/fastcall/cdecl argument passing and stack cleanup, 64-bit returns,
// by-value LARGE_INTEGER arguments, the stub policy, and the "fail loudly with name + ordinal" policy for every
// unimplemented export.
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>

#include "kshim_test.hpp"

using namespace kt;

// Allocation counter for the stub-path test: every global operator new in this binary goes through here.
namespace {
std::atomic<uint64_t> g_allocs{0};
}  // namespace
void* operator new(std::size_t n) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

TEST(stdcall_pops_arguments_and_returns_in_eax) {
    Env e;
    CpuRegs r = e.stack({100});
    const uint32_t esp = r.esp;
    e.k.call(14, r);  // ExAllocatePool
    CHECK(r.eax != 0 && e.k.ExQueryPoolBlockSize(r.eax) == 100);
    CHECK(r.esp == esp + 8);
    CpuRegs f = e.stack({r.eax});
    e.k.call(17, f);  // ExFreePool
    CHECK(e.k.ExQueryPoolBlockSize(r.eax) == 0);
}

TEST(fastcall_uses_ecx_edx_then_stack) {
    Env e;
    const uint32_t v = e.buf(4);
    e.k.mem.wr32(v, 41);
    CpuRegs r = e.stack({}, v);
    const uint32_t esp = r.esp;
    e.k.call(53, r);  // InterlockedIncrement(ecx)
    CHECK(r.eax == 42 && r.esp == esp + 4);
    CpuRegs c = e.stack({42}, v, 7);  // InterlockedCompareExchange(ecx=dest, edx=exchange, [esp+4]=comparand)
    const uint32_t esp2 = c.esp;
    e.k.call(51, c);
    CHECK(c.eax == 42 && e.k.mem.rd32(v) == 7);
    CHECK(c.esp == esp2 + 8);
    CpuRegs s = e.stack({}, 0x11223344);
    e.k.call(307, s);  // RtlUlongByteSwap (fastcall)
    CHECK(s.eax == 0x44332211);
}

TEST(sixty_four_bit_results_in_edx_eax) {
    Env e;
    e.sched.now = 50000000ull * 1000;  // 5000 s: counter exceeds 32 bits
    CpuRegs r = e.stack({});
    e.k.call(126, r);  // KeQueryPerformanceCounter
    const uint64_t v = uint64_t(r.eax) | (uint64_t(r.edx) << 32);
    CHECK(v == 5000ull * 3375000);
    CpuRegs q = e.stack({});
    e.k.call(125, q);  // KeQueryInterruptTime
    CHECK((uint64_t(q.eax) | (uint64_t(q.edx) << 32)) == e.sched.now);
}

TEST(large_integer_by_value_arguments) {
    Env e;
    // RtlExtendedIntegerMultiply(LARGE_INTEGER Multiplicand, LONG Multiplier): 3 slots.
    CpuRegs r = e.stack({0x00000001, 0x00000002, 3});
    const uint32_t esp = r.esp;
    e.k.call(281, r);
    CHECK(r.eax == 3 && r.edx == 6);
    CHECK(r.esp == esp + 16);
    // KeSetTimer(PKTIMER, LARGE_INTEGER DueTime, PKDPC): 4 slots.
    const uint32_t t = e.buf(0x28);
    e.k.KeInitializeTimerEx(t, 0);
    CpuRegs s = e.stack({t, static_cast<uint32_t>(-20000), 0xFFFFFFFF, 0});
    e.k.call(149, s);
    CHECK(e.sched.timers.at(t) == 20000);
    CHECK(e.k.mem.rd64(t + 0x10) == static_cast<uint64_t>(-20000));
}

TEST(many_argument_calls_keep_their_order) {
    Env e;
    Kernel& k = e.k;
    const uint32_t ph = e.buf(4), ptid = e.buf(4);
    // PsCreateSystemThreadEx(Handle, Extra, KernelStack, Tls, ThreadId, Ctx1, Ctx2, Suspended, Debug, Start)
    CpuRegs r = e.stack({ph, 0, 0x8000, 0x10, ptid, 0xC1, 0xC2, 0, 0, 0x00014000});
    const uint32_t esp = r.esp;
    k.call(255, r);
    CHECK(r.eax == st::SUCCESS && r.esp == esp + 44);
    const ThreadStart& s = e.sched.created.back();
    CHECK(s.start_routine == 0x00014000 && s.context1 == 0xC1 && s.context2 == 0xC2 && s.stack_size == 0x8000);
    CHECK(k.mem.rd32(ptid) >= 0x100);  // the scheduler's thread id
    // NtCreateEvent(Handle, ObjectAttributes, EventType, InitialState)
    CpuRegs ev = e.stack({ph, 0, 1, 1});
    k.call(189, ev);
    CHECK(ev.eax == st::SUCCESS);
    CHECK(k.mem.rd8(k.ob.from_handle(k.mem.rd32(ph))->body) == dobj::EventSynchronization);
}

TEST(cdecl_printf_family_caller_pops) {
    Env e;
    Kernel& k = e.k;
    CpuRegs r = e.stack({e.cstr("lives=%d"), 3});
    const uint32_t esp = r.esp;
    k.call(8, r);  // DbgPrint
    CHECK(r.esp == esp + 4);
    CHECK(e.saw("DbgPrint: lives=3"));
    const uint32_t out = e.buf(32);
    CpuRegs s = e.stack({out, e.cstr("%s-%u"), e.cstr("ng"), 7});
    k.call(362, s);  // RtlSprintf(buf, fmt, ...)
    CHECK(s.eax == 4 && k.mem.read_cstr(out) == "ng-7");
    CpuRegs n = e.stack({out, 3, e.cstr("%x"), 0xABCDE});
    k.call(361, n);  // RtlSnprintf(buf, count, fmt, ...)
    CHECK(static_cast<int32_t>(n.eax) == -1);
    const uint32_t va = e.buf(8);
    k.mem.wr32(va, 12);
    CpuRegs v = e.stack({out, e.cstr("v%d"), va});
    k.call(364, v);  // RtlVsprintf(buf, fmt, va_list)
    CHECK(k.mem.read_cstr(out) == "v12");
    CpuRegs vn = e.stack({out, 8, e.cstr("w%d"), va});
    k.call(363, vn);  // RtlVsnprintf(buf, count, fmt, va_list)
    CHECK(k.mem.read_cstr(out) == "w12");
}

TEST(every_stub_returns_without_failing) {
    Env e;
    uint32_t n = 0;
    for (const ExportInfo* x = exports_begin(); x != exports_end(); ++x) {
        if (x->status != ExpStatus::STUB) continue;
        CpuRegs r = e.stack(std::vector<uint32_t>(12, 0));
        const uint32_t esp = r.esp;
        e.k.call(x->ordinal, r);
        CHECK(r.esp == esp + 4 + (x->cc == ExpCc::CDECL ? 0 : x->argbytes));
        ++n;
    }
    CHECK(e.fatals.empty());
    CHECK(n == 28);
    CHECK(e.saw("stub: xboxkrnl!AvSetDisplayMode"));
    CHECK(e.saw("DbgBreakPoint: guest breakpoint ignored"));
}

TEST(every_unimplemented_export_fails_loudly_with_name_and_ordinal) {
    Env e;
    uint32_t n = 0;
    for (const ExportInfo* x = exports_begin(); x != exports_end(); ++x) {
        if (x->status != ExpStatus::TRACE) continue;
        CpuRegs r = e.stack(std::vector<uint32_t>(12, 0));
        const uint32_t esp = r.esp;
        const size_t before = e.fatals.size();
        e.k.call(x->ordinal, r);
        CHECK(e.fatals.size() == before + 1);
        const std::string& m = e.fatals.back();
        CHECK(m.find(std::string("xboxkrnl!") + x->name + " (ordinal " + std::to_string(x->ordinal) + ",") != std::string::npos);
        CHECK(m.find("not implemented") != std::string::npos);
        CHECK(m.find("0x00012345") != std::string::npos);  // the caller's return address
        CHECK(r.eax == st::NOT_IMPLEMENTED);              // never a silent 0
        CHECK(r.esp == esp + 4 + x->argbytes);            // stack stays balanced if the handler returns
        ++n;
    }
    CHECK(n == 85);  // TRACE rows in exports.def
}

TEST(data_exports_and_unknown_ordinals_are_not_callable) {
    Env e;
    CpuRegs r = e.stack({});
    e.k.call(156, r);  // KeTickCount
    CHECK(e.fatals.size() == 1 && e.fatals[0].find("KeTickCount (ordinal 156) is a data export") != std::string::npos);
    CpuRegs u = e.stack({});
    e.k.call(400, u);
    CHECK(e.fatals.size() == 2 && e.fatals[1].find("unknown xboxkrnl ordinal 400") != std::string::npos);
    CHECK(u.eax == st::NOT_IMPLEMENTED);
    CHECK(!e.k.has_bridge(0) && !e.k.has_bridge(9999));
}

TEST(default_fatal_policy_aborts) {
    // Without a test hook the Diag default is std::abort(); here we only check the hook is consulted and that
    // fatal messages always reach the sink even when below min_sev filtering.
    Diag d;
    int sunk = 0;
    std::string fatal;
    d.sink = [&](Sev, const std::string&) { ++sunk; };
    d.on_fatal = [&](const std::string& m) { fatal = m; };
    d.min_sev = Sev::Fatal;
    d.warn("hidden");
    d.fatal("shown");
    CHECK(sunk == 1 && fatal == "shown");
    CHECK(d.count(Sev::Warn) == 1 && d.count(Sev::Fatal) == 1);
    CHECK(!d.saw("hidden"));  // below min_sev: counted only, never formatted into the kept log (ADR 0021 F1)
    d.clear();
    CHECK(d.count(Sev::Warn) == 0 && d.recent().empty());
    CHECK(std::string(to_string(Sev::Error)) == "error");
}

TEST(bridge_only_stubs_have_documented_results) {
    Env e;
    auto call = [&](const char* name, std::vector<uint32_t> args) {
        CpuRegs r = e.stack(args);
        r.eax = 0xDEADBEEF;
        e.k.call(find_export(name)->ordinal, r);
        return r.eax;
    };
    CHECK(call("DbgPrompt", {e.cstr("?"), e.buf(8), 8}) == 0);  // no debugger: empty response
    CHECK(call("KeSaveFloatingPointState", {e.buf(0x200)}) == st::SUCCESS);
    CHECK(call("KeRestoreFloatingPointState", {e.buf(0x200)}) == st::SUCCESS);
    CHECK(call("RtlWalkFrameChain", {e.buf(16), 4, 0}) == 0);   // no frames
    const uint32_t a = e.buf(4), b = e.buf(4);
    e.k.mem.wr32(a, 1);
    e.k.mem.wr32(b, 1);
    call("RtlGetCallersAddress", {a, b});
    CHECK(e.k.mem.rd32(a) == 0 && e.k.mem.rd32(b) == 0);
    call("DbgBreakPointWithStatus", {3});
    CHECK(e.saw("stub: xboxkrnl!DbgBreakPointWithStatus: guest breakpoint ignored"));
    CHECK(e.k.diag.count(Sev::Warn) == 1);
    call("DbgBreakPointWithStatus", {4});  // warned once per export, then counted
    CHECK(e.k.diag.count(Sev::Warn) == 1 && e.k.stub_calls(6) == 2);
    // No observable effect by design (documented no-ops): they must simply not fail.
    for (const char* n : {"DbgLoadImageSymbols", "DbgUnLoadImageSymbols", "FscInvalidateIdleBlocks",
                          "HalClearSoftwareInterrupt", "HalDisableSystemInterrupt", "HalEnableSystemInterrupt",
                          "HalRequestSoftwareInterrupt", "KeEnterCriticalRegion", "KeLeaveCriticalRegion"})
        call(n, {0, 0, 0});
    CHECK(e.fatals.empty() && e.k.diag.count(Sev::Error) == 0);
}

// ADR 0021 F1: a STUB export is logged once per export and then only counted, so the hot path neither formats nor
// allocates, whatever the diagnostic level. Below min_sev nothing is formatted at all.
TEST(stub_path_logs_once_and_makes_no_allocation) {
    Env e;  // min_sev Debug, keep 4096: the most expensive diagnostic setting
    CpuRegs r = e.stack({});
    e.k.call(1, r);  // AvGetSavedDataAddress: first call logs
    CHECK(e.saw("stub: xboxkrnl!AvGetSavedDataAddress"));
    const uint32_t logged = e.k.diag.count(Sev::Debug);
    const CpuRegs frame = e.stack({});  // one guest frame, reused (the call only reads the return address)
    const uint64_t before = g_allocs.load();
    for (int i = 0; i < 1000; ++i) {
        r = frame;
        e.k.call(1, r);
    }
    CHECK(g_allocs.load() == before);
    CHECK(e.k.diag.count(Sev::Debug) == logged);  // not logged again
    CHECK(e.k.stub_calls(1) == 1001);
    size_t lines = 0;
    for (const auto& d : e.k.diag.recent()) lines += d.msg.find("AvGetSavedDataAddress") != std::string::npos;
    CHECK(lines == 1);

    // Every STUB export, at the default level (Info): after one warm-up call, further calls allocate nothing.
    Env q;
    q.k.diag.min_sev = Sev::Info;
    std::vector<CpuRegs> regs;
    std::vector<uint32_t> stubs;
    for (const ExportInfo* x = exports_begin(); x != exports_end(); ++x)
        if (x->status == ExpStatus::STUB) stubs.push_back(x->ordinal);
    for (uint32_t o : stubs) {
        CpuRegs w = q.stack(std::vector<uint32_t>(12, 0));
        q.k.call(o, w);
    }
    const uint32_t warns = q.k.diag.count(Sev::Warn);
    CHECK(warns == 3);  // DbgBreakPoint, DbgBreakPointWithStatus and the PCI read, once each
    CpuRegs base = q.stack(std::vector<uint32_t>(12, 0));
    const uint64_t b2 = g_allocs.load();
    for (int rep = 0; rep < 10; ++rep)
        for (uint32_t o : stubs) {
            CpuRegs w = base;
            q.k.call(o, w);
        }
    CHECK(g_allocs.load() == b2);
    CHECK(q.k.diag.count(Sev::Warn) == warns);
    CHECK(q.fatals.empty());
}

// Kernel::fast_call (uncontended critical sections) against Kernel::call: two identical kernels run the same
// sequence; after every step the section, the clock exports and the registers must be equal, and the fast path must
// decline (changing nothing) exactly in the cases that need the full path: held by another thread, a leave by a
// thread that does not own it, and a leave that has a waiter to wake.
TEST(fast_call_matches_call_for_critical_sections) {
    Env a, b;
    const uint32_t cs = a.buf(0x1C);
    CHECK(b.buf(0x1C) == cs);
    a.k.RtlInitializeCriticalSection(cs);
    b.k.RtlInitializeCriticalSection(cs);
    struct Step {
        uint32_t ord, thread;
        bool fast;  // expected: taken by the fast path
    };
    const Step steps[] = {
        {277, 0x100, true},   // enter, free
        {277, 0x100, true},   // recursive enter
        {294, 0x100, true},   // leave, still held
        {294, 0x100, true},   // last leave, nobody waiting
        {294, 0x100, false},  // leave without owning it: the full path reports it
        {277, 0x200, true},   // another thread takes it
        {277, 0x300, false},  // contended: the full path waits
    };
    uint64_t now = 0;
    for (const Step& s : steps) {
        now += 7000;  // crosses the 1 ms tick now and then: the clock exports must move the same way
        a.sched.now = b.sched.now = now;
        a.sched.thread_object = b.sched.thread_object = s.thread;
        CpuRegs ra = a.stack({cs}, 0x11, 0x22), rb = b.stack({cs}, 0x11, 0x22);
        ra.eax = rb.eax = 0x33;
        const CpuRegs before = ra;
        uint8_t snap[0x1C];
        a.k.mem.read(cs, snap, sizeof snap);
        const bool fast = a.k.fast_call(s.ord, ra);
        CHECK(fast == s.fast);
        if (!fast) {
            uint8_t now_bytes[0x1C];
            a.k.mem.read(cs, now_bytes, sizeof now_bytes);
            CHECK(std::memcmp(snap, now_bytes, sizeof snap) == 0);
            CHECK(ra.esp == before.esp && ra.eax == before.eax);
            if (s.ord == 277 && s.thread == 0x300) break;  // the full enter would block the stub scheduler
            a.k.call(s.ord, ra);
        }
        b.k.call(s.ord, rb);
        CHECK(ra.eax == rb.eax && ra.ecx == rb.ecx && ra.edx == rb.edx && ra.esp == rb.esp);
        uint8_t xa[0x1C], xb[0x1C];
        a.k.mem.read(cs, xa, sizeof xa);
        b.k.mem.read(cs, xb, sizeof xb);
        CHECK(std::memcmp(xa, xb, sizeof xa) == 0);
        CHECK(a.k.mem.rd32(a.k.data_address(156)) == b.k.mem.rd32(b.k.data_address(156)) && a.k.data_address(156) != 0);
    }
    // A leave with a waiter (LockCount stays >= 0 after the last release) declines too.
    a.sched.thread_object = 0x200;
    a.k.mem.wr32(cs + 0x10, 1);  // owner plus one waiter
    CpuRegs r = a.stack({cs});
    CHECK(!a.k.fast_call(294, r));
    CHECK(!a.k.fast_call(14, r));  // other exports: never
}
