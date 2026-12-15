// SPDX-License-Identifier: GPL-3.0-or-later
// Object manager and handle table: NtClose, NtDuplicateObject, reference counting (ObfReferenceObject /
// ObfDereferenceObject / ObReferenceObjectByHandle / ByName / ByPointer), ObOpenObjectByName / ByPointer,
// symbolic links (IoCreateSymbolicLink, IoDeleteSymbolicLink, NtOpenSymbolicLinkObject, NtQuerySymbolicLinkObject),
// handle-table overflow and leak reports.
#include "kshim_test.hpp"

using namespace kt;

namespace {
uint32_t make_event(Env& e, const std::string& name = "") {
    const uint32_t ph = e.buf(4);
    CHECK(e.k.NtCreateEvent(ph, name.empty() ? 0 : e.oa(name), 0, 0) == st::SUCCESS);
    return e.k.mem.rd32(ph);
}
}  // namespace

TEST(handles_are_multiples_of_four_and_reused) {
    Env e;
    const uint32_t h1 = make_event(e), h2 = make_event(e);
    CHECK(h1 && h2 && h1 != h2);
    CHECK(h1 % 4 == 0 && h2 % 4 == 0);
    CHECK(e.k.NtClose(h1) == st::SUCCESS);
    CHECK(make_event(e) == h1);  // lowest free slot first
}

TEST(NtClose_invalid_and_double_close) {
    Env e;
    const uint32_t h = make_event(e);
    CHECK(e.k.NtClose(h) == st::SUCCESS);
    CHECK(e.k.NtClose(h) == st::INVALID_HANDLE);
    CHECK(e.saw("double close"));
    CHECK(e.k.NtClose(0) == st::INVALID_HANDLE);
    CHECK(e.k.NtClose(3) == st::INVALID_HANDLE);
}

TEST(object_lifetime_follows_references) {
    Env e;
    Kernel& k = e.k;
    const size_t objects = k.ob.object_count();
    const uint32_t h = make_event(e);
    const uint32_t pobj = e.buf(4);
    CHECK(k.ObReferenceObjectByHandle(h, 0, pobj) == st::SUCCESS);
    const uint32_t body = k.mem.rd32(pobj);
    CHECK(k.ob.get(body)->pointers == 2);
    k.ObfReferenceObject(body);
    CHECK(k.ob.get(body)->pointers == 3);
    CHECK(k.NtClose(h) == st::SUCCESS);  // object survives: still referenced
    CHECK(k.ob.get(body) != nullptr);
    k.ObfDereferenceObject(body);
    k.ObfDereferenceObject(body);       // last reference: object and its pool body go away
    CHECK(k.ob.get(body) == nullptr);
    CHECK(k.ob.object_count() == objects);
    k.ObfDereferenceObject(body);
    CHECK(e.saw("reference count underflow"));
    k.ObfReferenceObject(body);
    CHECK(e.saw("ObfReferenceObject"));
}

TEST(ObReferenceObjectByHandle_type_checks) {
    Env e;
    Kernel& k = e.k;
    const uint32_t h = make_event(e), pobj = e.buf(4);
    CHECK(k.ObReferenceObjectByHandle(h, k.data_address(16), pobj) == st::SUCCESS);  // ExEventObjectType
    k.ObfDereferenceObject(k.mem.rd32(pobj));
    CHECK(k.ObReferenceObjectByHandle(h, k.data_address(30), pobj) == st::OBJECT_TYPE_MISMATCH);  // semaphore type
    CHECK(k.ObReferenceObjectByHandle(h, e.buf(4), pobj) == st::OBJECT_TYPE_MISMATCH);  // not a type object
    CHECK(k.ObReferenceObjectByHandle(0x400, 0, pobj) == st::INVALID_HANDLE);
}

TEST(NtCurrentThread_pseudo_handle) {
    Env e;
    Kernel& k = e.k;
    const uint32_t ph = e.buf(4), pobj = e.buf(4);
    CHECK(k.PsCreateSystemThreadEx(ph, 0, 0x4000, 0, 0, 0, 0, 0, 0, 0x00011000) == st::SUCCESS);
    const uint32_t thread = k.ob.from_handle(k.mem.rd32(ph))->body;
    e.sched.thread_object = thread;
    CHECK(k.ObReferenceObjectByHandle(0xFFFFFFFE, k.data_address(259), pobj) == st::SUCCESS);
    CHECK(k.mem.rd32(pobj) == thread);
    CHECK(k.ObReferenceObjectByHandle(0xFFFFFFFE, k.data_address(16), pobj) == st::OBJECT_TYPE_MISMATCH);
    e.sched.thread_object = 0;
    CHECK(k.ObReferenceObjectByHandle(0xFFFFFFFE, 0, pobj) == st::INVALID_HANDLE);
}

TEST(NtDuplicateObject_and_close_source) {
    Env e;
    Kernel& k = e.k;
    const uint32_t h = make_event(e), pdst = e.buf(4);
    CHECK(k.NtDuplicateObject(h, pdst, 0) == st::SUCCESS);
    const uint32_t d = k.mem.rd32(pdst);
    CHECK(d != h);
    CHECK(k.ob.from_handle(d) == k.ob.from_handle(h));
    CHECK(k.NtDuplicateObject(d, pdst, 1) == st::SUCCESS);  // DUPLICATE_CLOSE_SOURCE
    CHECK(k.ob.from_handle(d) == nullptr || k.mem.rd32(pdst) == d);
    CHECK(k.NtDuplicateObject(0x999C, pdst, 0) == st::INVALID_HANDLE);
}

TEST(named_objects_and_lookup) {
    Env e;
    Kernel& k = e.k;
    const uint32_t h = make_event(e, "\\Win32NamedObjects\\Ready");
    const uint32_t ph = e.buf(4);
    // Creating the same name again opens the existing object.
    CHECK(k.NtCreateEvent(ph, e.oa("\\WIN32NAMEDOBJECTS\\ready"), 0, 0) == st::OBJECT_NAME_EXISTS);
    CHECK(k.ob.from_handle(k.mem.rd32(ph)) == k.ob.from_handle(h));
    CHECK(k.NtCreateSemaphore(ph, e.oa("\\Win32NamedObjects\\Ready"), 0, 1) == st::OBJECT_TYPE_MISMATCH);
    const uint32_t pobj = e.buf(4);
    CHECK(k.ObReferenceObjectByName(e.ansi("\\win32namedobjects\\READY"), 0, k.data_address(16), 0, pobj) == st::SUCCESS);
    CHECK(k.mem.rd32(pobj) == k.ob.from_handle(h)->body);
    k.ObfDereferenceObject(k.mem.rd32(pobj));
    CHECK(k.ObReferenceObjectByName(e.ansi("\\nothing"), 0, 0, 0, pobj) == st::OBJECT_NAME_NOT_FOUND);
    // ObReferenceObjectByPointer
    const uint32_t body = k.ob.from_handle(h)->body;
    CHECK(k.ObReferenceObjectByPointer(body, k.data_address(16)) == st::SUCCESS);
    CHECK(k.ob.get(body)->pointers == 3);  // two handles + this reference
    k.ObfDereferenceObject(body);
    CHECK(k.ObReferenceObjectByPointer(body, k.data_address(22)) == st::OBJECT_TYPE_MISMATCH);
    CHECK(k.ObReferenceObjectByPointer(0x00123450, 0) == st::INVALID_PARAMETER);
}

TEST(ObOpenObjectByName_and_ByPointer) {
    Env e;
    Kernel& k = e.k;
    const uint32_t h = make_event(e, "\\Evt");
    const uint32_t ph = e.buf(4);
    CHECK(k.ObOpenObjectByName(e.oa("\\evt"), k.data_address(16), 0, ph) == st::SUCCESS);
    const uint32_t h2 = k.mem.rd32(ph);
    CHECK(h2 != h && k.ob.from_handle(h2) == k.ob.from_handle(h));
    CHECK(k.ObOpenObjectByName(e.oa("\\missing"), 0, 0, ph) == st::OBJECT_NAME_NOT_FOUND);
    CHECK(k.ObOpenObjectByName(e.oa("\\evt"), k.data_address(30), 0, ph) == st::OBJECT_TYPE_MISMATCH);
    const uint32_t body = k.ob.from_handle(h)->body;
    CHECK(k.ObOpenObjectByPointer(body, 0, ph) == st::SUCCESS);
    CHECK(k.ob.from_handle(k.mem.rd32(ph))->body == body);
    CHECK(k.ObOpenObjectByPointer(0x00123450, 0, ph) == st::INVALID_PARAMETER);
    CHECK(k.ObOpenObjectByPointer(body, k.data_address(22), ph) == st::OBJECT_TYPE_MISMATCH);
    // Relative open through a root directory handle (a device object).
    CHECK(k.ObOpenObjectByName(e.oa("\\Device\\CdRom0"), k.data_address(70), 0, ph) == st::SUCCESS);
}

TEST(symbolic_links_create_query_delete) {
    Env e;
    Kernel& k = e.k;
    CHECK(k.IoCreateSymbolicLink(e.ansi("\\??\\T:"), e.ansi("\\Device\\Harddisk0\\Partition1\\TDATA\\4E470001")) == st::SUCCESS);
    CHECK(k.IoCreateSymbolicLink(e.ansi("\\??\\t:"), e.ansi("\\Device\\CdRom0")) == st::OBJECT_NAME_COLLISION);
    CHECK(k.IoCreateSymbolicLink(e.ansi("NoBackslash"), e.ansi("\\x")) == st::OBJECT_NAME_INVALID);
    CHECK(k.ob.resolve_links("\\??\\T:\\save\\a.dat") == "\\Device\\Harddisk0\\Partition1\\TDATA\\4E470001\\save\\a.dat");
    CHECK(k.ob.resolve_links("\\??\\TX:\\a") == "\\??\\TX:\\a");  // component boundary respected

    const uint32_t ph = e.buf(4);
    CHECK(k.NtOpenSymbolicLinkObject(ph, e.oa("\\??\\T:")) == st::SUCCESS);
    const uint32_t h = k.mem.rd32(ph);
    const uint32_t target = e.empty_string(128), plen = e.buf(4);
    CHECK(k.NtQuerySymbolicLinkObject(h, target, plen) == st::SUCCESS);
    CHECK(e.ansi_text(target) == "\\Device\\Harddisk0\\Partition1\\TDATA\\4E470001");
    CHECK(k.mem.rd32(plen) == std::string("\\Device\\Harddisk0\\Partition1\\TDATA\\4E470001").size());
    const uint32_t small = e.empty_string(8);
    CHECK(k.NtQuerySymbolicLinkObject(h, small, plen) == st::BUFFER_TOO_SMALL);
    CHECK(k.NtQuerySymbolicLinkObject(0x8888, small, plen) == st::INVALID_HANDLE);
    CHECK(k.NtClose(h) == st::SUCCESS);

    CHECK(k.IoDeleteSymbolicLink(e.ansi("\\??\\T:")) == st::SUCCESS);
    CHECK(k.ob.resolve_links("\\??\\T:\\a") == "\\??\\T:\\a");
    CHECK(k.IoDeleteSymbolicLink(e.ansi("\\??\\T:")) == st::OBJECT_NAME_NOT_FOUND);
    CHECK(k.NtOpenSymbolicLinkObject(ph, e.oa("\\??\\T:")) == st::OBJECT_NAME_NOT_FOUND);
    CHECK(k.IoDeleteSymbolicLink(e.ansi("\\Device\\CdRom0")) == st::OBJECT_TYPE_MISMATCH);
}

TEST(symbolic_link_chains_and_loops) {
    Env e;
    Kernel& k = e.k;
    k.ob.create_symlink("\\??\\A:", "\\??\\B:\\sub");
    k.ob.create_symlink("\\??\\B:", "\\Device\\CdRom0");
    CHECK(k.ob.resolve_links("\\??\\A:\\f") == "\\Device\\CdRom0\\sub\\f");
    k.ob.create_symlink("\\??\\L:", "\\??\\L:\\x");
    k.ob.resolve_links("\\??\\L:");
    CHECK(e.saw("symbolic link loop"));
}

TEST(handle_table_overflow_is_loud) {
    KernelConfig c = small_config();
    c.max_handles = 8;
    Env e(c);
    Kernel& k = e.k;
    const uint32_t ph = e.buf(4);
    int ok = 0;
    for (int i = 0; i < 12; ++i) ok += k.NtCreateEvent(ph, 0, 0, 0) == st::SUCCESS;
    CHECK(ok == 8);
    CHECK(e.saw("handle table full"));
    CHECK(k.NtCreateEvent(ph, 0, 0, 0) == st::INSUFFICIENT_RESOURCES);
    CHECK(k.ob.report_leaks() == 8);
    CHECK(e.saw("leak: open handle"));
}

TEST(kernel_report_leaks_totals) {
    Env e;
    Kernel& k = e.k;
    const size_t base = k.report_leaks(Sev::Debug);
    make_event(e);
    k.ExAllocatePool(10);
    // event: 1 handle + 1 pool body; pool block: 1
    CHECK(k.report_leaks(Sev::Debug) == base + 3);
}
